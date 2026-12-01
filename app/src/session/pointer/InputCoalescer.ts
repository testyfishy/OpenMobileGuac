/**
 * InputCoalescer: pure-TS VSync-aligned mouse-move coalescer with immediate edge/key flushing.
 *
 * Reduces high-frequency (120/240 Hz) pointer moves to at most one wire packet per animation
 * frame tick while preserving exact button/wheel/key ordering so clicks and drags never miss
 * targets. Conforms 100% to `protocol-conformance/vectors/input_coalescer.json`.
 */

export interface CoalescedMouseState {
  readonly x: number;
  readonly y: number;
  readonly buttonMask: number;
}

export type CoalescedInstruction =
  | {
      readonly opcode: 'mouse';
      readonly x: number;
      readonly y: number;
      readonly buttonMask: number;
    }
  | { readonly opcode: 'key'; readonly keysym: number; readonly pressed: boolean };

/** Standard Guacamole mouse button mask bits. */
export const GUAC_MOUSE_MASK = {
  LEFT: 1,
  MIDDLE: 2,
  RIGHT: 4,
  WHEEL_UP: 8,
  WHEEL_DOWN: 16,
} as const;

export function mouseButtonsToMask(buttons: {
  readonly left: boolean;
  readonly middle: boolean;
  readonly right: boolean;
  readonly up: boolean;
  readonly down: boolean;
}): number {
  let mask = 0;
  if (buttons.left) mask |= GUAC_MOUSE_MASK.LEFT;
  if (buttons.middle) mask |= GUAC_MOUSE_MASK.MIDDLE;
  if (buttons.right) mask |= GUAC_MOUSE_MASK.RIGHT;
  if (buttons.up) mask |= GUAC_MOUSE_MASK.WHEEL_UP;
  if (buttons.down) mask |= GUAC_MOUSE_MASK.WHEEL_DOWN;
  return mask;
}

function sameMouse(a: CoalescedMouseState | null, b: CoalescedMouseState): boolean {
  return a !== null && a.x === b.x && a.y === b.y && a.buttonMask === b.buttonMask;
}

export class InputCoalescer {
  private lastSentMouse: CoalescedMouseState | null = null;
  private pendingMove: CoalescedMouseState | null = null;

  /** Whether a pure pointer move is queued waiting for the next frame tick. */
  hasPendingMove(): boolean {
    return this.pendingMove !== null;
  }

  /** Last mouse state actually emitted to the wire, or null after construction / reset. */
  getLastSentMouse(): CoalescedMouseState | null {
    return this.lastSentMouse;
  }

  /**
   * Queue a mouse update. Pure moves (`buttonMask` unchanged from the last sent state)
   * coalesce into `pendingMove`; any button/wheel edge flushes `pendingMove` first and
   * emits the transition immediately.
   */
  enqueueMouse(x: number, y: number, buttonMask: number): CoalescedInstruction[] {
    const rx = Math.round(x);
    const ry = Math.round(y);
    const currentMask = this.lastSentMouse ? this.lastSentMouse.buttonMask : 0;

    if (buttonMask === currentMask) {
      const next: CoalescedMouseState = { x: rx, y: ry, buttonMask };
      if (this.pendingMove === null && sameMouse(this.lastSentMouse, next)) {
        return [];
      }
      this.pendingMove = next;
      return [];
    }

    const out = this.flushPendingMove();
    const edge: CoalescedMouseState = { x: rx, y: ry, buttonMask };
    this.lastSentMouse = edge;
    out.push({ opcode: 'mouse', x: rx, y: ry, buttonMask });
    return out;
  }

  /**
   * Queue a key event. Flushes any pending pointer move first so hover/focus targets match
   * keyboard input, then emits immediately (never deduplicating key repeats).
   */
  enqueueKey(keysym: number, pressed: boolean): CoalescedInstruction[] {
    const out = this.flushPendingMove();
    out.push({ opcode: 'key', keysym, pressed });
    return out;
  }

  /** Called once per VSync / animation frame tick to flush any coalesced move. */
  flushTick(): CoalescedInstruction[] {
    return this.flushPendingMove();
  }

  /** Clears deduplication and pending move state (e.g. on reconnect or mode change). */
  reset(): void {
    this.lastSentMouse = null;
    this.pendingMove = null;
  }

  private flushPendingMove(): CoalescedInstruction[] {
    const move = this.pendingMove;
    if (move === null) return [];
    this.pendingMove = null;
    if (sameMouse(this.lastSentMouse, move)) return [];
    this.lastSentMouse = move;
    return [{ opcode: 'mouse', x: move.x, y: move.y, buttonMask: move.buttonMask }];
  }
}
