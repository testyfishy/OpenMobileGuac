/**
 * Adaptive mid-session TightJPEG quality & Seamless Lossless Text Settle controller for Direct VNC (v2.3–v2.5).
 *
 * Dynamically steps TightJPEG quality during rapid screen motion or elevated network RTT to keep
 * frame latency low while keeping motion frames visually clean (Q=7..8 so there is no muddy block
 * "pop"), then — 160 ms after motion/JPEG damage settles (inside human saccadic suppression) —
 * switches the RFB encoding list to lossless-only Tight/ZRLE and triggers a single targeted
 * non-incremental refresh of ONLY the union bounding box of lossy TightJPEG rectangles.
 */

export type AdaptiveQualityPreset = 'fast' | 'auto' | 'best' | 'low';

export interface AdaptiveQualityBounds {
  readonly idle: number;
  readonly motion: number;
  readonly highRtt: number;
}

export interface AdaptiveDirtyRect {
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

export interface AdaptiveVncQualityOptions {
  readonly basePreset: AdaptiveQualityPreset;
  readonly onQualityChange: (q: number) => void;
  /** Minimum interval between emitted quality changes in ms (default `350`). */
  readonly cooldownMs?: number;
  /** Idle settle delay after motion/JPEG stops before settling crisp/lossless (default `160`). */
  readonly settleDelayMs?: number;
  /**
   * Enable seamless Lossless Text Settle after TightJPEG damage settles.
   * Defaults to `true` for `'fast'`, `'auto'`, `'best'` and `false` for `'low'`.
   */
  readonly enableLosslessSettle?: boolean;
  /**
   * Fired once motion/JPEG settles with the clamped union bounding box of ONLY TightJPEG rects
   * received since the previous settle. Never fired if frames were already 100% lossless.
   */
  readonly onLosslessSettle?: (dirtyRect: AdaptiveDirtyRect) => void;
  /**
   * Fired when lossless-only encoding mode toggles (`true` on settle, `false` when sustained
   * rapid motion resumes and requires fast TightJPEG again).
   */
  readonly onLosslessModeChange?: (losslessOnly: boolean) => void;
}

const PRESET_BOUNDS: Readonly<Record<AdaptiveQualityPreset, AdaptiveQualityBounds>> = {
  low: { idle: 6, motion: 4, highRtt: 3 },
  fast: { idle: 9, motion: 7, highRtt: 5 },
  auto: { idle: 9, motion: 7, highRtt: 5 },
  best: { idle: 9, motion: 8, highRtt: 6 },
};

const DEFAULT_COOLDOWN_MS = 350;
const DEFAULT_SETTLE_DELAY_MS = 160;

const RTT_EWMA_ALPHA = 0.25;
const HIGH_RTT_MS = 70;
const SEVERE_RTT_MS = 140;

const RAPID_DAMAGE_RATIO = 0.18;
const MEDIUM_DAMAGE_RATIO = 0.05;
const MOTION_WINDOW_MS = 250;
const MEDIUM_BURST_THRESHOLD = 3;

const MIN_JPEG_QUALITY = 0;
const MAX_JPEG_QUALITY = 9;
const MAX_LOSSLESS_SETTLE_ATTEMPTS = 2;

function monotonicNow(): number {
  return typeof performance !== 'undefined' && typeof performance.now === 'function'
    ? performance.now()
    : Date.now();
}

/** Returns the initial/idle TightJPEG quality level (0..9) for a user quality preset. */
export function adaptiveIdleQuality(preset: AdaptiveQualityPreset): number {
  return PRESET_BOUNDS[preset].idle;
}

interface MotionSample {
  readonly time: number;
  readonly ratio: number;
}

export class AdaptiveVncQuality {
  private readonly bounds: AdaptiveQualityBounds;
  private readonly onQualityChange: (q: number) => void;
  private readonly cooldownMs: number;
  private readonly settleDelayMs: number;
  private readonly enableLosslessSettle: boolean;
  private readonly onLosslessSettle: ((dirtyRect: AdaptiveDirtyRect) => void) | undefined;
  private readonly onLosslessModeChange: ((losslessOnly: boolean) => void) | undefined;

  private quality: number;
  private ewmaRtt: number | null = null;
  private inMotion = false;
  private inLosslessMode = false;
  private losslessSettleAttempts = 0;
  private losslessUnsupported = false;
  private lastChangeAt: number | null = null;
  private settleTimer: ReturnType<typeof setTimeout> | null = null;
  private losslessSettleTimer: ReturnType<typeof setTimeout> | null = null;
  private recentMotion: MotionSample[] = [];
  private manualOverride: number | null = null;
  private disposed = false;

  // Tight union bounding box of ONLY lossy TightJPEG rectangles since the last settle
  private hasJpegDamage = false;
  private dirtyX0 = 0;
  private dirtyY0 = 0;
  private dirtyX1 = 0;
  private dirtyY1 = 0;
  private fbWidth = 0;
  private fbHeight = 0;
  private lastJpegClockMs: number | null = null;

  constructor(options: AdaptiveVncQualityOptions) {
    this.bounds = PRESET_BOUNDS[options.basePreset];
    this.onQualityChange = options.onQualityChange;
    this.cooldownMs = Math.max(0, options.cooldownMs ?? DEFAULT_COOLDOWN_MS);
    this.settleDelayMs = Math.max(0, options.settleDelayMs ?? DEFAULT_SETTLE_DELAY_MS);
    this.enableLosslessSettle = options.enableLosslessSettle ?? options.basePreset !== 'low';
    this.onLosslessSettle = options.onLosslessSettle;
    this.onLosslessModeChange = options.onLosslessModeChange;
    this.quality = this.bounds.idle;
  }

  /** Active TightJPEG quality level in `0..9`. */
  get currentQuality(): number {
    return this.quality;
  }

  /** Current exponentially-weighted moving average RTT in ms, or `null` if unsampled. */
  get ewmaRttMs(): number | null {
    return this.ewmaRtt;
  }

  /** True when the controller has settled into lossless-only Tight/ZRLE mode. */
  get isLosslessMode(): boolean {
    return this.inLosslessMode;
  }

  /** True when the remote server ignored lossless SetEncodings and lossless settle was disabled for the session. */
  get isLosslessUnsupported(): boolean {
    return this.losslessUnsupported;
  }

  /** True when one or more TightJPEG rectangles await lossless text settle. */
  get hasPendingJpegDamage(): boolean {
    return this.hasJpegDamage;
  }

  /** Pin quality manually (cancelling pending settle timers so adaptation never overwrites it). */
  setManualQuality(q: number): void {
    if (this.disposed) return;
    const clamped = Math.max(MIN_JPEG_QUALITY, Math.min(MAX_JPEG_QUALITY, Math.round(q)));
    this.manualOverride = clamped;
    this.quality = clamped;
    this.inLosslessMode = false;
    this.losslessSettleAttempts = 0;
    this.clearSettleTimer();
    this.clearLosslessSettleTimer();
    this.clearDirtyRect();
  }

  /**
   * Record a network RTT measurement in milliseconds.
   * Smooths samples with EWMA (`alpha = 0.25`) and biases quality down by 1-2 steps when
   * RTT exceeds 70 ms, clamped to the preset's `highRtt` floor.
   */
  onRttSample(rttMs: number, now?: number): void {
    if (this.disposed) return;
    if (!Number.isFinite(rttMs) || rttMs < 0) return;

    this.ewmaRtt =
      this.ewmaRtt === null ? rttMs : RTT_EWMA_ALPHA * rttMs + (1 - RTT_EWMA_ALPHA) * this.ewmaRtt;

    if (this.manualOverride !== null) return;
    const timestamp = now ?? monotonicNow();
    this.maybeApplyTarget(timestamp);
  }

  /**
   * Record a frame update's damaged-area ratio (`changedArea / totalFramebufferArea` in `[0..1]`).
   * Triggers motion quality on rapid motion (`damageRatio >= 0.18` or `>= 3` medium frames within
   * `250 ms`), exits lossless-only mode so scrolling uses fast TightJPEG, and schedules a settle
   * timer to restore crisp/lossless quality once motion subsides.
   */
  onFrameMotion(damageRatio: number, now?: number): void {
    if (this.disposed || this.manualOverride !== null) return;
    if (!Number.isFinite(damageRatio)) return;

    const clamped = Math.max(0, Math.min(1, damageRatio));
    const hasExplicitNow = now !== undefined;
    const timestamp = now ?? monotonicNow();

    this.pruneMotionWindow(timestamp);

    if (clamped >= MEDIUM_DAMAGE_RATIO) {
      this.recentMotion.push({ time: timestamp, ratio: clamped });
    }

    const isRapid =
      clamped >= RAPID_DAMAGE_RATIO || this.recentMotion.length >= MEDIUM_BURST_THRESHOLD;

    if (isRapid) {
      this.inMotion = true;
      this.clearLosslessSettleTimer();
      const exitedLossless = this.inLosslessMode;
      if (exitedLossless) {
        this.inLosslessMode = false;
      }
      if (!this.hasJpegDamage) {
        this.losslessSettleAttempts = 0;
      }
      this.maybeApplyTarget(timestamp);
      if (exitedLossless) {
        this.onLosslessModeChange?.(false);
      }
      this.scheduleSettle(this.settleDelayMs, timestamp, hasExplicitNow);
    } else if (this.inMotion && clamped >= MEDIUM_DAMAGE_RATIO) {
      this.clearLosslessSettleTimer();
      this.scheduleSettle(this.settleDelayMs, timestamp, hasExplicitNow);
    }
  }

  /**
   * Record lossy TightJPEG rectangles painted in the latest frame.
   * Accumulates a tight clamped union bounding box and schedules a lossless text settle
   * (`settleDelayMs`) once motion and JPEG updates subside. Frames containing ONLY lossless
   * Tight/ZRLE/CopyRect/Fill rects never call this, so zero wasted refreshes are triggered.
   */
  onJpegRects(
    rects: readonly AdaptiveDirtyRect[],
    fbWidth: number,
    fbHeight: number,
    now?: number,
  ): void {
    void now;
    if (this.disposed || this.manualOverride !== null || this.losslessUnsupported) return;
    if (!Number.isFinite(fbWidth) || !Number.isFinite(fbHeight) || fbWidth <= 0 || fbHeight <= 0) {
      return;
    }
    if (rects.length === 0) return;

    const maxW = Math.floor(fbWidth);
    const maxH = Math.floor(fbHeight);
    let addedAny = false;

    for (let i = 0; i < rects.length; i++) {
      const r = rects[i];
      if (!r) continue;
      if (
        !Number.isFinite(r.x) ||
        !Number.isFinite(r.y) ||
        !Number.isFinite(r.width) ||
        !Number.isFinite(r.height) ||
        r.width <= 0 ||
        r.height <= 0
      ) {
        continue;
      }
      const x0 = Math.max(0, Math.min(maxW, Math.floor(r.x)));
      const y0 = Math.max(0, Math.min(maxH, Math.floor(r.y)));
      const x1 = Math.max(0, Math.min(maxW, Math.ceil(r.x + r.width)));
      const y1 = Math.max(0, Math.min(maxH, Math.ceil(r.y + r.height)));
      if (x1 <= x0 || y1 <= y0) continue;

      if (!this.hasJpegDamage) {
        this.dirtyX0 = x0;
        this.dirtyY0 = y0;
        this.dirtyX1 = x1;
        this.dirtyY1 = y1;
        this.hasJpegDamage = true;
      } else {
        if (x0 < this.dirtyX0) this.dirtyX0 = x0;
        if (y0 < this.dirtyY0) this.dirtyY0 = y0;
        if (x1 > this.dirtyX1) this.dirtyX1 = x1;
        if (y1 > this.dirtyY1) this.dirtyY1 = y1;
      }
      addedAny = true;
    }

    if (!addedAny) return;
    this.fbWidth = maxW;
    this.fbHeight = maxH;

    if (!this.enableLosslessSettle) return;

    // Guard against stubborn VNC servers that still send TightJPEG after `-32..-23` is omitted:
    // allow 1 initial settle + 1 retry for a late in-flight frame, then latch unsupported for
    // the session and return cleanly to idle JPEG quality with zero infinite refresh storm.
    if (this.inLosslessMode && this.losslessSettleAttempts >= MAX_LOSSLESS_SETTLE_ATTEMPTS) {
      this.losslessUnsupported = true;
      this.clearLosslessSettleTimer();
      this.clearDirtyRect();
      this.inLosslessMode = false;
      this.onLosslessModeChange?.(false);
      return;
    }

    this.lastJpegClockMs = monotonicNow();
    if (!this.inMotion) {
      this.scheduleLosslessSettle(this.settleDelayMs);
    }
  }

  /** Clear pending timers and prevent any further quality or lossless settle callbacks. */
  dispose(): void {
    this.disposed = true;
    this.clearSettleTimer();
    this.clearLosslessSettleTimer();
    this.clearDirtyRect();
    this.inMotion = false;
    this.inLosslessMode = false;
    this.losslessSettleAttempts = 0;
    this.losslessUnsupported = false;
    this.recentMotion = [];
  }

  private computeRttBias(): number {
    if (this.ewmaRtt === null || this.ewmaRtt <= HIGH_RTT_MS) return 0;
    if (this.ewmaRtt > SEVERE_RTT_MS) return 2;
    return 1;
  }

  private computeTargetQuality(): number {
    const base = this.inMotion ? this.bounds.motion : this.bounds.idle;
    const biased = base - this.computeRttBias();
    const floored = Math.max(this.bounds.highRtt, biased);
    return Math.max(MIN_JPEG_QUALITY, Math.min(MAX_JPEG_QUALITY, floored));
  }

  private maybeApplyTarget(now: number): boolean {
    const target = this.computeTargetQuality();
    if (target === this.quality) return false;
    if (this.lastChangeAt !== null && now - this.lastChangeAt < this.cooldownMs) {
      return false;
    }

    this.quality = target;
    this.lastChangeAt = now;
    if (!this.inLosslessMode) {
      this.onQualityChange(target);
    }
    return true;
  }

  private pruneMotionWindow(now: number): void {
    const cutoff = now - MOTION_WINDOW_MS;
    let firstValid = 0;
    while (firstValid < this.recentMotion.length) {
      const sample = this.recentMotion[firstValid];
      if (sample === undefined || sample.time >= cutoff) break;
      firstValid += 1;
    }
    if (firstValid > 0) {
      this.recentMotion.splice(0, firstValid);
    }
  }

  private scheduleSettle(delayMs: number, scheduledAt: number, hasExplicitNow: boolean): void {
    this.clearSettleTimer();
    this.settleTimer = setTimeout(() => {
      this.settleTimer = null;
      if (this.disposed || this.manualOverride !== null) return;

      const settleNow = hasExplicitNow ? scheduledAt + delayMs : monotonicNow();
      this.inMotion = false;
      this.pruneMotionWindow(settleNow);

      // Fire Lossless Text Settle immediately when motion + JPEG damage have settled
      // (inside the 160 ms saccadic window, never delayed by JPEG quality cooldownMs).
      if (this.enableLosslessSettle && this.hasJpegDamage) {
        const sinceLastJpeg =
          this.lastJpegClockMs !== null
            ? monotonicNow() - this.lastJpegClockMs
            : this.settleDelayMs;
        if (sinceLastJpeg >= 0 && sinceLastJpeg < this.settleDelayMs) {
          this.scheduleLosslessSettle(this.settleDelayMs - sinceLastJpeg);
        } else {
          this.fireLosslessSettleIfEligible();
        }
      }

      const target = this.computeTargetQuality();
      if (target === this.quality) return;

      if (this.lastChangeAt !== null) {
        const elapsed = settleNow - this.lastChangeAt;
        if (elapsed < this.cooldownMs) {
          this.scheduleSettle(this.cooldownMs - elapsed, settleNow, hasExplicitNow);
          return;
        }
      }

      this.quality = target;
      this.lastChangeAt = settleNow;
      if (!this.inLosslessMode) {
        this.onQualityChange(target);
      }
    }, delayMs);
  }

  private scheduleLosslessSettle(delayMs: number): void {
    this.clearLosslessSettleTimer();
    this.losslessSettleTimer = setTimeout(
      () => {
        this.losslessSettleTimer = null;
        this.fireLosslessSettleIfEligible();
      },
      Math.max(0, delayMs),
    );
  }

  private fireLosslessSettleIfEligible(): void {
    if (
      this.disposed ||
      this.manualOverride !== null ||
      !this.enableLosslessSettle ||
      this.losslessUnsupported ||
      !this.hasJpegDamage ||
      this.inMotion
    ) {
      return;
    }

    if (this.losslessSettleAttempts >= MAX_LOSSLESS_SETTLE_ATTEMPTS) {
      this.losslessUnsupported = true;
      this.clearDirtyRect();
      if (this.inLosslessMode) {
        this.inLosslessMode = false;
        this.onLosslessModeChange?.(false);
      }
      return;
    }

    if (this.ewmaRtt !== null && this.ewmaRtt >= SEVERE_RTT_MS) {
      this.clearDirtyRect();
      return;
    }

    const x0 = Math.max(0, Math.min(this.fbWidth, this.dirtyX0));
    const y0 = Math.max(0, Math.min(this.fbHeight, this.dirtyY0));
    const x1 = Math.max(0, Math.min(this.fbWidth, this.dirtyX1));
    const y1 = Math.max(0, Math.min(this.fbHeight, this.dirtyY1));
    this.clearDirtyRect();

    const width = x1 - x0;
    const height = y1 - y0;
    if (width <= 0 || height <= 0) return;

    const enteredLossless = !this.inLosslessMode;
    this.inLosslessMode = true;
    this.losslessSettleAttempts += 1;
    if (enteredLossless) {
      this.onLosslessModeChange?.(true);
    }
    this.onLosslessSettle?.({ x: x0, y: y0, width, height });
  }

  private clearDirtyRect(): void {
    this.hasJpegDamage = false;
    this.dirtyX0 = 0;
    this.dirtyY0 = 0;
    this.dirtyX1 = 0;
    this.dirtyY1 = 0;
    this.lastJpegClockMs = null;
  }

  private clearSettleTimer(): void {
    if (this.settleTimer !== null) {
      clearTimeout(this.settleTimer);
      this.settleTimer = null;
    }
  }

  private clearLosslessSettleTimer(): void {
    if (this.losslessSettleTimer !== null) {
      clearTimeout(this.losslessSettleTimer);
      this.losslessSettleTimer = null;
    }
  }
}
