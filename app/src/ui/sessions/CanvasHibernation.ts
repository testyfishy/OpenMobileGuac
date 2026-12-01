/**
 * CanvasHibernation: multi-session canvas memory governor for hidden backgrounded sessions.
 *
 * Mobile WebViews (especially iOS WKWebView) enforce strict per-process canvas RAM limits.
 * Keeping 3-4 full-resolution hidden remote displays backed by live canvases risks sudden
 * WebContent Jetsam kills. When a hidden session has been inactive beyond `hibernateAfterMs`
 * (and is NOT running an active file transfer, Picture in Picture window, or active audio),
 * its display backing canvases can be snapshot to a lightweight thumbnail and released
 * (`width = 0; height = 0`), then seamlessly restored when the user switches back.
 */

export interface HibernationEligibility {
  /** Session is currently shown full-screen (`active === true`). */
  readonly active: boolean;
  /** Session is connected/live. */
  readonly live: boolean;
  /** Hidden since timestamp (ms), or null if currently visible. */
  readonly hiddenSinceMs: number | null;
  /** Current monotonic/epoch time (ms). */
  readonly nowMs: number;
  /** At least one file upload or download is currently running. */
  readonly hasActiveTransfer: boolean;
  /** Picture in Picture feed is active or window is open. */
  readonly hasActivePip: boolean;
  /** Remote audio is actively playing (not muted/off). */
  readonly hasActiveAudio: boolean;
  /** Total number of open sessions in the app. */
  readonly openSessionCount: number;
}

export type HibernationBlockReason =
  | 'ACTIVE_SESSION'
  | 'NOT_LIVE'
  | 'SINGLE_SESSION'
  | 'ACTIVE_TRANSFER'
  | 'ACTIVE_PIP'
  | 'ACTIVE_AUDIO'
  | 'NOT_HIDDEN_LONG_ENOUGH';

export type HibernationDecision =
  | { readonly hibernate: true; readonly reason: 'ELIGIBLE' }
  | { readonly hibernate: false; readonly reason: HibernationBlockReason };

export const DEFAULT_HIBERNATE_AFTER_MS = 45_000;

/**
 * Pure policy deciding whether a hidden session's backing canvases should be hibernated.
 * Strictly blocks hibernation if the session is active, running a transfer, PiP, or audio.
 */
export function evaluateHibernation(
  input: HibernationEligibility,
  hibernateAfterMs = DEFAULT_HIBERNATE_AFTER_MS,
): HibernationDecision {
  if (input.active) return { hibernate: false, reason: 'ACTIVE_SESSION' };
  if (!input.live) return { hibernate: false, reason: 'NOT_LIVE' };
  if (input.hasActiveTransfer) return { hibernate: false, reason: 'ACTIVE_TRANSFER' };
  if (input.hasActivePip) return { hibernate: false, reason: 'ACTIVE_PIP' };
  if (input.hasActiveAudio) return { hibernate: false, reason: 'ACTIVE_AUDIO' };
  if (input.openSessionCount <= 1) return { hibernate: false, reason: 'SINGLE_SESSION' };
  if (
    input.hiddenSinceMs === null ||
    input.nowMs - input.hiddenSinceMs < Math.max(0, hibernateAfterMs)
  ) {
    return { hibernate: false, reason: 'NOT_HIDDEN_LONG_ENOUGH' };
  }
  return { hibernate: true, reason: 'ELIGIBLE' };
}

export interface HibernatableSession {
  readonly id: string;
  readonly isActive: () => boolean;
  readonly isLive: () => boolean;
  readonly hasActiveTransfer: () => boolean;
  readonly hasActivePip: () => boolean;
  readonly hasActiveAudio: () => boolean;
  /** Snapshot lightweight preview and release backing `<canvas>` memory. */
  readonly hibernate: () => string | null;
  /** Restore live rendering cleanly on focus. */
  readonly restore: () => void;
}

interface TrackedSession {
  readonly handle: HibernatableSession;
  hiddenSinceMs: number | null;
  hibernated: boolean;
  snapshotDataUrl: string | null;
}

/**
 * Coordinates multi-session canvas hibernation across all mounted `SessionHost` instances.
 */
export class CanvasHibernationCoordinator {
  private readonly sessions = new Map<string, TrackedSession>();
  private readonly hibernateAfterMs: number;
  private readonly listeners = new Set<() => void>();

  constructor(hibernateAfterMs = DEFAULT_HIBERNATE_AFTER_MS) {
    this.hibernateAfterMs = hibernateAfterMs;
  }

  subscribe = (listener: () => void): (() => void) => {
    this.listeners.add(listener);
    return () => this.listeners.delete(listener);
  };

  register(handle: HibernatableSession, nowMs = Date.now()): () => void {
    const entry: TrackedSession = {
      handle,
      hiddenSinceMs: handle.isActive() ? null : nowMs,
      hibernated: false,
      snapshotDataUrl: null,
    };
    this.sessions.set(handle.id, entry);
    this.notify();
    return () => {
      this.sessions.delete(handle.id);
      this.notify();
    };
  }

  setSessionActive(id: string, active: boolean, nowMs = Date.now()): void {
    const entry = this.sessions.get(id);
    if (!entry) return;
    if (active) {
      entry.hiddenSinceMs = null;
      if (entry.hibernated) {
        entry.hibernated = false;
        entry.handle.restore();
        this.notify();
      }
    } else if (entry.hiddenSinceMs === null) {
      entry.hiddenSinceMs = nowMs;
    }
  }

  isHibernated(id: string): boolean {
    return this.sessions.get(id)?.hibernated ?? false;
  }

  snapshotOf(id: string): string | null {
    return this.sessions.get(id)?.snapshotDataUrl ?? null;
  }

  /** Inspect all registered sessions and hibernate any that satisfy the policy. */
  sweep(nowMs = Date.now()): string[] {
    const hibernatedIds: string[] = [];
    const total = this.sessions.size;
    for (const [id, entry] of this.sessions) {
      if (entry.hibernated) continue;
      const decision = evaluateHibernation(
        {
          active: entry.handle.isActive(),
          live: entry.handle.isLive(),
          hiddenSinceMs: entry.hiddenSinceMs,
          nowMs,
          hasActiveTransfer: entry.handle.hasActiveTransfer(),
          hasActivePip: entry.handle.hasActivePip(),
          hasActiveAudio: entry.handle.hasActiveAudio(),
          openSessionCount: total,
        },
        this.hibernateAfterMs,
      );
      if (decision.hibernate) {
        entry.snapshotDataUrl = entry.handle.hibernate();
        entry.hibernated = true;
        hibernatedIds.push(id);
      }
    }
    if (hibernatedIds.length > 0) this.notify();
    return hibernatedIds;
  }

  private notify(): void {
    for (const l of this.listeners) l();
  }
}

/**
 * Releases pixel memory of all `<canvas>` elements inside `host` by zeroing dimensions,
 * returning the number of canvas surfaces released.
 */
export function releaseCanvasElements(host: ParentNode): number {
  const canvases = host.querySelectorAll('canvas');
  let released = 0;
  for (const canvas of canvases) {
    if (canvas.width > 0 || canvas.height > 0) {
      canvas.width = 0;
      canvas.height = 0;
      released++;
    }
  }
  return released;
}
