/**
 * DamageTracker: tracks localized framebuffer damage rectangles correlated with recent
 * keyboard input so a zoomed mobile viewport can smoothly follow the active typing caret
 * while ignoring video playback, scrolling, clocks, and respecting manual user pans.
 *
 * Pure TypeScript (no DOM, no timers). Conforms 100% to
 * `protocol-conformance/vectors/damage_tracker.json`.
 */

export interface DamageRect {
  readonly x: number;
  readonly y: number;
  readonly w: number;
  readonly h: number;
}

export type DamageDecisionReason =
  | 'NO_DAMAGE'
  | 'USER_PAN_COOLDOWN'
  | 'NO_RECENT_KEY'
  | 'DAMAGE_TOO_LARGE'
  | 'DAMAGE_SCATTERED'
  | 'LOCALIZED_KEY_DAMAGE';

export interface DamageFollowResult {
  readonly shouldFollow: boolean;
  readonly targetX: number | null;
  readonly targetY: number | null;
  readonly reason: DamageDecisionReason;
}

export interface DamageTrackerConfig {
  readonly maxLocalizedWidthPx: number;
  readonly maxLocalizedHeightPx: number;
  readonly maxClusterSpreadPx: number;
  readonly keyCorrelationWindowMs: number;
  readonly userPanCooldownMs: number;
}

export const DEFAULT_DAMAGE_TRACKER_CONFIG: DamageTrackerConfig = {
  maxLocalizedWidthPx: 200,
  maxLocalizedHeightPx: 200,
  maxClusterSpreadPx: 200,
  keyCorrelationWindowMs: 350,
  userPanCooldownMs: 3000,
};

function reject(reason: Exclude<DamageDecisionReason, 'LOCALIZED_KEY_DAMAGE'>): DamageFollowResult {
  return { shouldFollow: false, targetX: null, targetY: null, reason };
}

export class DamageTracker {
  private readonly cfg: DamageTrackerConfig;
  private lastKeyTimeMs: number | null = null;
  private lastUserPanTimeMs: number | null = null;

  constructor(config: Partial<DamageTrackerConfig> = {}) {
    this.cfg = { ...DEFAULT_DAMAGE_TRACKER_CONFIG, ...config };
  }

  /** Record that the user typed or pressed a key at `timeMs`. */
  onKeyInput(timeMs: number): void {
    this.lastKeyTimeMs = timeMs;
  }

  /** Record a manual viewport pan/zoom so Smart Viewport Follow yields during cooldown. */
  onUserPan(timeMs: number): void {
    this.lastUserPanTimeMs = timeMs;
  }

  /** Evaluate the damage rectangles from a flushed remote frame. */
  onFrameDamage(timeMs: number, rects: readonly DamageRect[]): DamageFollowResult {
    const positive = rects.filter((r) => r.w > 0 && r.h > 0);
    if (positive.length === 0) return reject('NO_DAMAGE');

    if (
      this.lastUserPanTimeMs !== null &&
      timeMs - this.lastUserPanTimeMs < this.cfg.userPanCooldownMs
    ) {
      return reject('USER_PAN_COOLDOWN');
    }

    if (
      this.lastKeyTimeMs === null ||
      timeMs < this.lastKeyTimeMs ||
      timeMs - this.lastKeyTimeMs > this.cfg.keyCorrelationWindowMs
    ) {
      return reject('NO_RECENT_KEY');
    }

    let minX = Infinity;
    let minY = Infinity;
    let maxX = -Infinity;
    let maxY = -Infinity;

    for (const r of positive) {
      if (r.w >= this.cfg.maxLocalizedWidthPx || r.h >= this.cfg.maxLocalizedHeightPx) {
        return reject('DAMAGE_TOO_LARGE');
      }
      if (r.x < minX) minX = r.x;
      if (r.y < minY) minY = r.y;
      if (r.x + r.w > maxX) maxX = r.x + r.w;
      if (r.y + r.h > maxY) maxY = r.y + r.h;
    }

    if (maxX - minX >= this.cfg.maxClusterSpreadPx || maxY - minY >= this.cfg.maxClusterSpreadPx) {
      return reject('DAMAGE_SCATTERED');
    }

    return {
      shouldFollow: true,
      targetX: (minX + maxX) / 2,
      targetY: (minY + maxY) / 2,
      reason: 'LOCALIZED_KEY_DAMAGE',
    };
  }

  reset(): void {
    this.lastKeyTimeMs = null;
    this.lastUserPanTimeMs = null;
  }
}
