/**
 * Opaque primary display layer helper (v2.1 Opt-8).
 *
 * Vendored `Guacamole.Display` (`Display.js:58-62`) constructs `default_layer` first and
 * `cursor` second, calling `canvas.getContext('2d')` with default `{ alpha: true }` on both.
 * For an opaque remote desktop framebuffer (1920x1080+), `{ alpha: true }` forces Metal/Skia
 * to alpha-blend the entire screen on every 120 Hz repaint.
 *
 * Without touching vendored code, `withOpaquePrimaryCanvas` intercepts ONLY the very first
 * `HTMLCanvasElement.prototype.getContext('2d', ...)` call synchronously during
 * `new Guacamole.Client(tunnel)` construction (`default_layer`), passing `{ alpha: false }`,
 * and immediately restores the original prototype method in `finally` so `cursor` and every
 * subsequent offscreen/overlay canvas retain full alpha transparency.
 */

import { getV2Flags } from '../../core/v2Flags.ts';

export function withOpaquePrimaryCanvas<T>(factory: () => T, enabled?: boolean): T {
  const active = enabled ?? getV2Flags().opaquePrimaryLayer;
  if (!active || typeof HTMLCanvasElement === 'undefined') {
    return factory();
  }
  const proto = HTMLCanvasElement.prototype;
  const origGetContext = proto.getContext;
  if (typeof origGetContext !== 'function') {
    return factory();
  }

  let applied = false;
  proto.getContext = function patchedGetContext(
    this: HTMLCanvasElement,
    contextId: string,
    options?: unknown,
  ) {
    if (!applied && contextId === '2d') {
      applied = true;
      const base =
        options && typeof options === 'object' ? (options as Record<string, unknown>) : {};
      return (origGetContext as (id: string, opts?: unknown) => unknown).call(this, contextId, {
        ...base,
        alpha: false,
      });
    }
    return (origGetContext as (id: string, opts?: unknown) => unknown).call(
      this,
      contextId,
      options,
    );
  } as typeof proto.getContext;

  try {
    return factory();
  } finally {
    proto.getContext = origGetContext;
  }
}
