/**
 * SyncGovernor & LinkQualityEstimator: closed-loop `sync` ACK pacing, Jacobson/Karels EWMA
 * RTT/jitter estimation, and proactive `<3s` zombie-tunnel liveness detection.
 *
 * Pure TypeScript (no DOM, no timers). Conforms 100% to
 * `protocol-conformance/vectors/sync_governor.json`.
 */

export type LinkHealth = 'unknown' | 'good' | 'fair' | 'poor';
export type LivenessState = 'alive' | 'probing' | 'zombie';

export interface SyncGovernorConfig {
  readonly ewmaAlpha: number;
  readonly jitterBeta: number;
  readonly minGestureAckDelayMs: number;
  readonly maxGestureAckDelayMs: number;
  readonly defaultGestureAckDelayMs: number;
  readonly probeIdleThresholdMs: number;
  readonly probeResponseTimeoutMs: number;
}

export const DEFAULT_SYNC_GOVERNOR_CONFIG: SyncGovernorConfig = {
  ewmaAlpha: 0.25,
  jitterBeta: 0.25,
  minGestureAckDelayMs: 80,
  maxGestureAckDelayMs: 200,
  defaultGestureAckDelayMs: 100,
  probeIdleThresholdMs: 2500,
  probeResponseTimeoutMs: 2500,
};

export interface LinkQualitySnapshot {
  readonly srttMs: number | null;
  readonly jitterMs: number | null;
  readonly health: LinkHealth;
  readonly sampleCount: number;
  readonly liveness: LivenessState;
}

export type SyncAckDecision =
  | { readonly action: 'ack_now'; readonly timestamp: number; readonly delayMs: 0 }
  | {
      readonly action: 'defer';
      readonly timestamp: number;
      readonly delayMs: number;
      readonly scheduledAtMs: number;
    };

export type GestureChangeDecision =
  | { readonly action: 'none' }
  | { readonly action: 'ack_now'; readonly timestamp: number; readonly delayMs: 0 };

export interface GovernorPollResult {
  readonly ackTimestamp: number | null;
  readonly liveness: LivenessState;
  readonly shouldProbe: boolean;
}

function clamp(v: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, v));
}

export class SyncGovernor {
  private readonly cfg: SyncGovernorConfig;

  private sampleCount = 0;
  private srttMs = 0;
  private jitterMs = 0;

  private gestureActive = false;
  private pendingSyncTs: number | null = null;
  private firstDeferredAtMs: number | null = null;
  private scheduledAtMs: number | null = null;

  private lastInboundMs: number | null = null;
  private probeSentAtMs: number | null = null;
  private liveness: LivenessState = 'alive';

  constructor(config: Partial<SyncGovernorConfig> = {}) {
    this.cfg = { ...DEFAULT_SYNC_GOVERNOR_CONFIG, ...config };
  }

  /** Current smoothed RTT, jitter, health tier, and liveness state. */
  getQuality(): LinkQualitySnapshot {
    return {
      srttMs: this.sampleCount > 0 ? this.srttMs : null,
      jitterMs: this.sampleCount > 0 ? this.jitterMs : null,
      health: this.computeHealth(),
      sampleCount: this.sampleCount,
      liveness: this.liveness,
    };
  }

  /** Record a measured RTT sample using Jacobson/Karels EWMA update order. */
  onRttSample(rttMs: number): {
    readonly srttMs: number;
    readonly jitterMs: number;
    readonly health: LinkHealth;
  } {
    const sample = Math.max(0, Number.isFinite(rttMs) ? rttMs : 0);
    if (this.sampleCount === 0) {
      this.srttMs = sample;
      this.jitterMs = 0;
    } else {
      const delta = Math.abs(sample - this.srttMs);
      this.jitterMs = (1 - this.cfg.jitterBeta) * this.jitterMs + this.cfg.jitterBeta * delta;
      this.srttMs = (1 - this.cfg.ewmaAlpha) * this.srttMs + this.cfg.ewmaAlpha * sample;
    }
    this.sampleCount += 1;
    return {
      srttMs: this.srttMs,
      jitterMs: this.jitterMs,
      health: this.computeHealth(),
    };
  }

  /** Mark any inbound wire traffic from the server (resets idle & probe timers). */
  onInboundActivity(nowMs: number): { readonly liveness: LivenessState } {
    this.markInboundActivity(nowMs);
    return { liveness: this.liveness };
  }

  /**
   * Zero-allocation variant of `onInboundActivity` for the per-instruction hot path (Opt-4).
   * Identical state transition without allocating a `{ liveness }` object on every `blob`.
   */
  markInboundActivity(nowMs: number): void {
    this.lastInboundMs = nowMs;
    this.probeSentAtMs = null;
    this.liveness = 'alive';
  }

  /**
   * Called after a remote frame for `timestamp` has been presented locally.
   * Outside gestures returns `ack_now` (0 ms delay); during gestures paces ACKs with a
   * strict `<= maxGestureAckDelayMs` (200 ms) hard ceiling anchored to the first deferred sync.
   */
  onSyncPresented(timestamp: number, nowMs: number): SyncAckDecision {
    this.onInboundActivity(nowMs);

    if (!this.gestureActive) {
      this.clearDeferred();
      return { action: 'ack_now', timestamp, delayMs: 0 };
    }

    const delay = this.computeGestureDelay();
    const anchor = this.firstDeferredAtMs ?? nowMs;
    const ceilingAt = anchor + this.cfg.maxGestureAckDelayMs;

    if (nowMs >= ceilingAt) {
      this.clearDeferred();
      return { action: 'ack_now', timestamp, delayMs: 0 };
    }

    const scheduledAtMs = Math.min(nowMs + delay, ceilingAt);
    this.firstDeferredAtMs = anchor;
    this.pendingSyncTs = timestamp;
    this.scheduledAtMs = scheduledAtMs;

    return {
      action: 'defer',
      timestamp,
      delayMs: scheduledAtMs - nowMs,
      scheduledAtMs,
    };
  }

  /** Toggle active viewport pinch/pan/fling gesture state. Settling flushes immediately. */
  setGestureActive(active: boolean, nowMs: number): GestureChangeDecision {
    void nowMs;
    this.gestureActive = active;
    if (!active && this.pendingSyncTs !== null) {
      const ts = this.pendingSyncTs;
      this.clearDeferred();
      return { action: 'ack_now', timestamp: ts, delayMs: 0 };
    }
    return { action: 'none' };
  }

  /**
   * Periodic poll (e.g. every 50–250 ms or on deadline): emits any due deferred `sync` ACK
   * and evaluates proactive `<3s` zombie-tunnel liveness probing.
   */
  poll(nowMs: number): GovernorPollResult {
    let ackTimestamp: number | null = null;
    if (this.pendingSyncTs !== null && this.scheduledAtMs !== null && nowMs >= this.scheduledAtMs) {
      ackTimestamp = this.pendingSyncTs;
      this.clearDeferred();
    }

    let shouldProbe = false;
    if (this.probeSentAtMs !== null) {
      if (nowMs - this.probeSentAtMs >= this.cfg.probeResponseTimeoutMs) {
        this.liveness = 'zombie';
      } else {
        this.liveness = 'probing';
      }
    } else if (
      this.lastInboundMs !== null &&
      nowMs - this.lastInboundMs >= this.cfg.probeIdleThresholdMs
    ) {
      this.probeSentAtMs = nowMs;
      this.liveness = 'probing';
      shouldProbe = true;
    } else {
      this.liveness = 'alive';
    }

    return { ackTimestamp, liveness: this.liveness, shouldProbe };
  }

  /**
   * Check and consume only a due deferred `sync` ACK without mutating liveness probe state.
   * Use this from dedicated deadline timers so `shouldProbe` is never swallowed.
   */
  pollDeferredAck(nowMs: number): number | null {
    if (this.pendingSyncTs !== null && this.scheduledAtMs !== null && nowMs >= this.scheduledAtMs) {
      const ts = this.pendingSyncTs;
      this.clearDeferred();
      return ts;
    }
    return null;
  }

  /** Next timestamp (ms) at which a deferred ACK is due, or null if none pending. */
  nextAckDeadlineMs(): number | null {
    return this.scheduledAtMs;
  }

  reset(): void {
    this.sampleCount = 0;
    this.srttMs = 0;
    this.jitterMs = 0;
    this.gestureActive = false;
    this.clearDeferred();
    this.lastInboundMs = null;
    this.probeSentAtMs = null;
    this.liveness = 'alive';
  }

  private clearDeferred(): void {
    this.pendingSyncTs = null;
    this.firstDeferredAtMs = null;
    this.scheduledAtMs = null;
  }

  private computeGestureDelay(): number {
    if (this.sampleCount === 0) {
      return clamp(
        this.cfg.defaultGestureAckDelayMs,
        this.cfg.minGestureAckDelayMs,
        this.cfg.maxGestureAckDelayMs,
      );
    }
    const raw = Math.floor(this.srttMs + 2 * this.jitterMs + 0.5);
    return clamp(raw, this.cfg.minGestureAckDelayMs, this.cfg.maxGestureAckDelayMs);
  }

  private computeHealth(): LinkHealth {
    if (this.sampleCount === 0) return 'unknown';
    if (this.srttMs < 60 && this.jitterMs < 20) return 'good';
    if (this.srttMs < 150 && this.jitterMs < 50) return 'fair';
    return 'poor';
  }
}
