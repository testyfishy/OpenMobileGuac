/**
 * PredictiveEcho: Mosh-inspired high-RTT speculative local typing echo with strict
 * password-mode zero-leakage and control/focus-change suppression.
 *
 * Pure TypeScript (no DOM, no timers). Conforms 100% to
 * `protocol-conformance/vectors/predictive_echo.json`.
 */

export interface PredictiveEchoConfig {
  /** Strictly `rttMs > activationRttMs` activates echo (default 60 ms). */
  readonly activationRttMs: number;
  /** Unconfirmed entries expire once `(nowMs - sentAtMs) >= retireTimeoutMs` (default 1500 ms). */
  readonly retireTimeoutMs: number;
  /** Maximum buffered predicted characters (default 64). */
  readonly maxBufferLength: number;
}

export const DEFAULT_PREDICTIVE_ECHO_CONFIG: PredictiveEchoConfig = {
  activationRttMs: 60,
  retireTimeoutMs: 1500,
  maxBufferLength: 64,
};

export interface EchoKeyModifiers {
  readonly ctrl?: boolean;
  readonly alt?: boolean;
  readonly meta?: boolean;
}

interface EchoEntry {
  readonly ch: string;
  readonly sentAtMs: number;
}

const SUPPRESSING_KEY_NAMES = new Set([
  'Control',
  'Alt',
  'Meta',
  'Escape',
  'Tab',
  'Enter',
  'Return',
]);

function isSinglePrintableCodePoint(key: string): boolean {
  if (key.length === 0) return false;
  const first = key.codePointAt(0);
  if (first === undefined) return false;
  const expectedUnits = first > 0xffff ? 2 : 1;
  if (key.length !== expectedUnits) return false;
  return first >= 0x20 && first !== 0x7f;
}

export class PredictiveEcho {
  private readonly cfg: PredictiveEchoConfig;
  private rttMs = 0;
  private passwordMode = false;
  private suppressedUntilSync = false;
  private lastSuppressMs = -Infinity;
  private entries: EchoEntry[] = [];

  constructor(config: Partial<PredictiveEchoConfig> = {}) {
    this.cfg = { ...DEFAULT_PREDICTIVE_ECHO_CONFIG, ...config };
  }

  /** Currently predicted (unconfirmed) text to display in the echo pill. */
  get text(): string {
    if (this.entries.length === 0) return '';
    let out = '';
    for (const e of this.entries) out += e.ch;
    return out;
  }

  /** Whether echo is currently suppressed (password mode OR awaiting post-control/click sync). */
  get suppressed(): boolean {
    return this.passwordMode || this.suppressedUntilSync;
  }

  /** Update the current smoothed RTT estimate (ms). */
  setRtt(rttMs: number): void {
    this.rttMs = Number.isFinite(rttMs) ? Math.max(0, rttMs) : 0;
  }

  /**
   * Hard password-mode suppression: enabling immediately wipes the buffer and drops all
   * subsequent input; disabling never reveals any previously dropped characters.
   */
  setPasswordMode(enabled: boolean): void {
    this.passwordMode = enabled;
    if (enabled) {
      this.entries = [];
    }
  }

  /** Handle a local keypress. */
  onKey(timeMs: number, key: string, modifiers: EchoKeyModifiers = {}): void {
    this.expire(timeMs);

    if (this.passwordMode) {
      this.entries = [];
      return;
    }

    if (
      modifiers.ctrl === true ||
      modifiers.alt === true ||
      modifiers.meta === true ||
      SUPPRESSING_KEY_NAMES.has(key)
    ) {
      this.suppress(timeMs);
      return;
    }

    if (this.suppressedUntilSync) return;

    if (key === 'Backspace' || key === 'BackSpace') {
      if (this.entries.length > 0) this.entries.pop();
      return;
    }

    if (this.rttMs <= this.cfg.activationRttMs) return;
    if (!isSinglePrintableCodePoint(key)) return;
    if (this.entries.length >= this.cfg.maxBufferLength) return;

    this.entries.push({ ch: key, sentAtMs: timeMs });
  }

  /** Any pointer click clears predicted text and suppresses echo until remote sync confirms focus. */
  onClick(timeMs: number): void {
    this.suppress(timeMs);
  }

  /** Called when a remote `sync` frame arrives. */
  onSync(timeMs: number, hasLocalizedDamage: boolean): void {
    this.expire(timeMs);

    if (this.suppressedUntilSync && timeMs >= this.lastSuppressMs) {
      this.suppressedUntilSync = false;
    }

    if (this.passwordMode) {
      this.entries = [];
      return;
    }

    if (!hasLocalizedDamage || this.entries.length === 0) return;

    const cutoff = timeMs - this.rttMs * 0.5;
    const before = this.entries.length;
    this.entries = this.entries.filter((e) => e.sentAtMs > cutoff);
    if (this.entries.length === before && this.entries.length > 0) {
      // Sudden RTT drop fallback: retire oldest 1 entry (FIFO).
      this.entries.shift();
    }
  }

  /** Periodic expiration tick. */
  tick(timeMs: number): void {
    this.expire(timeMs);
  }

  reset(): void {
    this.entries = [];
    this.suppressedUntilSync = false;
    this.lastSuppressMs = -Infinity;
    this.passwordMode = false;
  }

  private suppress(timeMs: number): void {
    this.entries = [];
    this.suppressedUntilSync = true;
    this.lastSuppressMs = timeMs;
  }

  private expire(nowMs: number): void {
    if (this.entries.length === 0) return;
    const ttl = this.cfg.retireTimeoutMs;
    this.entries = this.entries.filter((e) => nowMs - e.sentAtMs < ttl);
  }
}
