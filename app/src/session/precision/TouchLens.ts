/**
 * TouchLens: zero-bandwidth local-framebuffer 3x optical magnifier geometry model.
 *
 * Pure TypeScript (no DOM). Given the focal point in screen & remote coordinates, computes
 * the circular lens position (offset clear of thumb occlusion with automatic top/edge/safe-area
 * flip clamping so it is never clipped by a notch or screen border) and the exact source crop
 * rectangle in remote framebuffer pixels.
 */

import type { Insets, Point, Rect, Size } from '../viewport/Viewport.ts';

export interface TouchLensConfig {
  /** Lens diameter in CSS px (default 132). */
  readonly diameterPx: number;
  /** Magnification relative to screen scale (default 3x). */
  readonly zoomFactor: number;
  /** Preferred vertical distance from the finger center to the lens center (CSS px). */
  readonly verticalOffsetPx: number;
  /** Minimum margin from safe-area bounds (CSS px). */
  readonly edgeMarginPx: number;
}

export const DEFAULT_TOUCH_LENS_CONFIG: TouchLensConfig = {
  diameterPx: 132,
  zoomFactor: 3,
  verticalOffsetPx: 92,
  edgeMarginPx: 10,
};

export interface TouchLensInput {
  /** Finger / cursor position in stage CSS px. */
  readonly screenPoint: Point;
  /** Corresponding position in remote framebuffer px. */
  readonly remotePoint: Point;
  /** Current viewport scale (remote px -> CSS px). */
  readonly viewportScale: number;
  /** Remote framebuffer size in pixels. */
  readonly remoteSize: Size;
  /** Stage size in CSS px. */
  readonly screenSize: Size;
  /** Safe-area + docked toolbar insets in CSS px. */
  readonly insets: Insets;
  /** Optional height covered by the soft keyboard from the bottom edge. */
  readonly keyboardInset?: number;
}

export interface TouchLensPlacement {
  /** Lens center in stage CSS px. */
  readonly centerX: number;
  readonly centerY: number;
  /** Lens top-left in stage CSS px. */
  readonly left: number;
  readonly top: number;
  readonly diameterPx: number;
  /** Whether the lens flipped below (or beside) the finger to avoid top-edge / notch clipping. */
  readonly flippedBelow: boolean;
  /** Source rectangle in remote framebuffer px to blit into the lens canvas. */
  readonly sourceRect: Rect;
  /** Normalized crosshair position inside the lens (`0..1`, `0.5` when unclamped). */
  readonly crosshairX: number;
  readonly crosshairY: number;
}

function clamp(v: number, min: number, max: number): number {
  if (max < min) return (min + max) / 2;
  return Math.min(max, Math.max(min, v));
}

/** Compute lens placement and remote framebuffer crop; returns null when display is empty. */
export function computeTouchLens(
  input: TouchLensInput,
  config: Partial<TouchLensConfig> = {},
): TouchLensPlacement | null {
  const { remoteSize, screenSize, insets } = input;
  if (
    remoteSize.width <= 0 ||
    remoteSize.height <= 0 ||
    screenSize.width <= 0 ||
    screenSize.height <= 0
  ) {
    return null;
  }

  const cfg = { ...DEFAULT_TOUCH_LENS_CONFIG, ...config };
  const radius = cfg.diameterPx / 2;
  const bottomInset = Math.max(insets.bottom, input.keyboardInset ?? 0);

  const minCenterX = insets.left + cfg.edgeMarginPx + radius;
  const maxCenterX = screenSize.width - insets.right - cfg.edgeMarginPx - radius;
  const minCenterY = insets.top + cfg.edgeMarginPx + radius;
  const maxCenterY = screenSize.height - bottomInset - cfg.edgeMarginPx - radius;

  // Prefer placing the lens above the finger; auto-flip below when top safe-area would clip it.
  const preferredAboveY = input.screenPoint.y - cfg.verticalOffsetPx;
  const flippedBelow = preferredAboveY < minCenterY;
  const desiredY = flippedBelow ? input.screenPoint.y + cfg.verticalOffsetPx : preferredAboveY;

  const centerX = clamp(input.screenPoint.x, minCenterX, maxCenterX);
  const centerY = clamp(desiredY, minCenterY, maxCenterY);

  // Source span in remote pixels: `diameterPx / (viewportScale * zoomFactor)`, capped to remote size.
  const effectiveScale = Math.max(0.05, input.viewportScale) * Math.max(1, cfg.zoomFactor);
  const rawSpan = cfg.diameterPx / effectiveScale;
  const cropW = Math.min(remoteSize.width, Math.max(16, Math.round(rawSpan)));
  const cropH = Math.min(remoteSize.height, Math.max(16, Math.round(rawSpan)));

  const rx = clamp(input.remotePoint.x, 0, remoteSize.width);
  const ry = clamp(input.remotePoint.y, 0, remoteSize.height);

  const srcX = clamp(rx - cropW / 2, 0, Math.max(0, remoteSize.width - cropW));
  const srcY = clamp(ry - cropH / 2, 0, Math.max(0, remoteSize.height - cropH));

  const crosshairX = cropW > 0 ? clamp((rx - srcX) / cropW, 0, 1) : 0.5;
  const crosshairY = cropH > 0 ? clamp((ry - srcY) / cropH, 0, 1) : 0.5;

  return {
    centerX,
    centerY,
    left: centerX - radius,
    top: centerY - radius,
    diameterPx: cfg.diameterPx,
    flippedBelow,
    sourceRect: { x: srcX, y: srcY, width: cropW, height: cropH },
    crosshairX,
    crosshairY,
  };
}
