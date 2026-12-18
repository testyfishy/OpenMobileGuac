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

export interface InputCoalescerOptions {
  /**
   * When true, emit the first pure pointer move after a frame tick immediately (0 ms latency)
   * and coalesce only subsequent moves arriving within the same VSync interval. Default `false`
   * preserves strict trailing-edge VSync coalescing for protocol-conformance vectors.
   */
  readonly leadingEdge?: boolean;
}

export class InputCoalescer {
  private readonly leadingEdge: boolean;
  private lastSentMouse: CoalescedMouseState | null = null;
  private pendingMove: CoalescedMouseState | null = null;
  private sentMoveThisTick = false;

  constructor(options: InputCoalescerOptions = {}) {
    this.leadingEdge = options.leadingEdge === true;
  }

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
   * coalesce into `pendingMove` (with optional leading-edge immediate emit on the first move
   * of a frame tick); any button/wheel edge flushes `pendingMove` first and emits immediately.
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
      if (this.leadingEdge && !this.sentMoveThisTick && this.pendingMove === null) {
        this.lastSentMouse = next;
        this.sentMoveThisTick = true;
        return [{ opcode: 'mouse', x: rx, y: ry, buttonMask }];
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
    const out = this.flushPendingMove();
    // If this tick emitted a coalesced move, keep `sentMoveThisTick = true` so continuous
    // high-rate motion stays capped at 1 packet per VSync instead of 2x; an idle tick
    // clears the flag so the next move from rest fires at 0 ms on the leading edge.
    this.sentMoveThisTick = out.length > 0;
    return out;
  }

  /** Clears deduplication and pending move state (e.g. on reconnect or mode change). */
  reset(): void {
    this.lastSentMouse = null;
    this.pendingMove = null;
    this.sentMoveThisTick = false;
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
