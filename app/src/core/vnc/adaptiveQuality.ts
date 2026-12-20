/**
 * Adaptive mid-session TightJPEG quality controller for Direct VNC (v2.3).
 *
 * Dynamically drops TightJPEG quality (`0..9`) during rapid screen motion or elevated network RTT
 * to keep frame latency low, then restores crisp idle quality once motion settles. Enforces a
 * cooldown window between transitions so `SetEncodings` never chatters on the wire.
 */

export type AdaptiveQualityPreset = 'fast' | 'auto' | 'best' | 'low';

export interface AdaptiveQualityBounds {
  readonly idle: number;
  readonly motion: number;
  readonly highRtt: number;
}

export interface AdaptiveVncQualityOptions {
  readonly basePreset: AdaptiveQualityPreset;
  readonly onQualityChange: (q: number) => void;
  /** Minimum interval between emitted quality changes in ms (default `350`). */
  readonly cooldownMs?: number;
  /** Idle settle delay after rapid motion stops before restoring crisp quality (default `450`). */
  readonly settleDelayMs?: number;
}

const PRESET_BOUNDS: Readonly<Record<AdaptiveQualityPreset, AdaptiveQualityBounds>> = {
  low: { idle: 5, motion: 3, highRtt: 2 },
  fast: { idle: 7, motion: 4, highRtt: 3 },
  auto: { idle: 8, motion: 5, highRtt: 4 },
  best: { idle: 9, motion: 7, highRtt: 6 },
};

const DEFAULT_COOLDOWN_MS = 350;
const DEFAULT_SETTLE_DELAY_MS = 450;

const RTT_EWMA_ALPHA = 0.25;
const HIGH_RTT_MS = 70;
const SEVERE_RTT_MS = 140;

const RAPID_DAMAGE_RATIO = 0.18;
const MEDIUM_DAMAGE_RATIO = 0.05;
const MOTION_WINDOW_MS = 250;
const MEDIUM_BURST_THRESHOLD = 3;

const MIN_JPEG_QUALITY = 0;
const MAX_JPEG_QUALITY = 9;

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

  private quality: number;
  private ewmaRtt: number | null = null;
  private inMotion = false;
  private lastChangeAt: number | null = null;
  private settleTimer: ReturnType<typeof setTimeout> | null = null;
  private recentMotion: MotionSample[] = [];
  private manualOverride: number | null = null;
  private disposed = false;

  constructor(options: AdaptiveVncQualityOptions) {
    this.bounds = PRESET_BOUNDS[options.basePreset];
    this.onQualityChange = options.onQualityChange;
    this.cooldownMs = Math.max(0, options.cooldownMs ?? DEFAULT_COOLDOWN_MS);
    this.settleDelayMs = Math.max(0, options.settleDelayMs ?? DEFAULT_SETTLE_DELAY_MS);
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

  /** Pin quality manually (cancelling pending settle timers so adaptation never overwrites it). */
  setManualQuality(q: number): void {
    if (this.disposed) return;
    const clamped = Math.max(MIN_JPEG_QUALITY, Math.min(MAX_JPEG_QUALITY, Math.round(q)));
    this.manualOverride = clamped;
    this.quality = clamped;
    this.clearSettleTimer();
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
   * `250 ms`) and schedules a settle timer to restore crisp idle quality once motion subsides.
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
      this.maybeApplyTarget(timestamp);
      this.scheduleSettle(this.settleDelayMs, timestamp, hasExplicitNow);
    } else if (this.inMotion && clamped >= MEDIUM_DAMAGE_RATIO) {
      this.scheduleSettle(this.settleDelayMs, timestamp, hasExplicitNow);
    }
  }

  /** Clear pending timers and prevent any further quality callbacks. */
  dispose(): void {
    this.disposed = true;
    this.clearSettleTimer();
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
    this.onQualityChange(target);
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
      this.onQualityChange(target);
    }, delayMs);
  }

  private clearSettleTimer(): void {
    if (this.settleTimer !== null) {
      clearTimeout(this.settleTimer);
      this.settleTimer = null;
    }
  }
}
