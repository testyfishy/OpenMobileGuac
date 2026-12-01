/**
 * CursorClassifier: pure-geometry semantic classifier for remote Guacamole cursor bitmaps
 * (`IBeam`, `ResizeH`, `ResizeV`, `Hand`, `Arrow`, `Unknown`) plus magnetic micro-precision
 * gain for small resize/link targets.
 *
 * Pure TypeScript (no DOM). Conforms 100% to `protocol-conformance/vectors/cursor_classifier.json`.
 */

export type CursorClass = 'IBeam' | 'ResizeH' | 'ResizeV' | 'Hand' | 'Arrow' | 'Unknown';

export interface CursorClassification {
  readonly cursorClass: CursorClass;
  readonly confidence: number;
}

export const MAGNETIC_PRECISION_THRESHOLD_PX = 4.0;
export const MAGNETIC_MICRO_GAIN = 0.5;
export const MAGNETIC_DEFAULT_GAIN = 1.0;

/**
 * Returns `0.5` when hovering a fine resize border or link (`ResizeH`, `ResizeV`, `Hand`)
 * during sub-4px micro-movements, and `1.0` otherwise (zero sluggishness on fast flicks).
 */
export function magneticGain(cursorClass: CursorClass, moveDeltaPx: number): number {
  if (
    (cursorClass === 'ResizeH' || cursorClass === 'ResizeV' || cursorClass === 'Hand') &&
    Number.isFinite(moveDeltaPx) &&
    moveDeltaPx < MAGNETIC_PRECISION_THRESHOLD_PX
  ) {
    return MAGNETIC_MICRO_GAIN;
  }
  return MAGNETIC_DEFAULT_GAIN;
}

/** Classify a cursor from an ASCII alpha grid (`'.'` = 0, `'#'` = 255). */
export function classifyAlphaGrid(
  alphaGrid: readonly string[],
  width: number,
  height: number,
  hotspotX: number,
  hotspotY: number,
): CursorClassification {
  if (width <= 0 || height <= 0 || alphaGrid.length === 0) {
    return { cursorClass: 'Unknown', confidence: 0 };
  }
  const mask = new Uint8Array(width * height);
  const rows = Math.min(height, alphaGrid.length);
  for (let y = 0; y < rows; y++) {
    const row = alphaGrid[y] ?? '';
    const cols = Math.min(width, row.length);
    for (let x = 0; x < cols; x++) {
      if (row.charCodeAt(x) === 0x23 /* '#' */) mask[y * width + x] = 1;
    }
  }
  return classifyBinaryMask(mask, width, height, hotspotX, hotspotY);
}

/** Classify a cursor from an RGBA pixel buffer (`alpha >= 128` treated as opaque). */
export function classifyRgbaBitmap(
  rgba: Uint8ClampedArray | Uint8Array,
  width: number,
  height: number,
  hotspotX: number,
  hotspotY: number,
): CursorClassification {
  if (width <= 0 || height <= 0 || rgba.length < width * height * 4) {
    return { cursorClass: 'Unknown', confidence: 0 };
  }
  const mask = new Uint8Array(width * height);
  for (let i = 0, p = 0; p < width * height; i += 4, p++) {
    if ((rgba[i + 3] ?? 0) >= 128) mask[p] = 1;
  }
  return classifyBinaryMask(mask, width, height, hotspotX, hotspotY);
}

function clamp01(v: number): number {
  return Math.min(1, Math.max(0, v));
}

function meanSlice(arr: readonly number[], start: number, end: number): number {
  if (end <= start) return 0;
  let sum = 0;
  for (let i = start; i < end; i++) sum += arr[i] ?? 0;
  return sum / (end - start);
}

function maxSlice(arr: readonly number[], start: number, end: number): number {
  let m = 0;
  for (let i = start; i < end; i++) {
    const v = arr[i] ?? 0;
    if (v > m) m = v;
  }
  return m;
}

/** Core pure-geometry classification on a binarized `0 | 1` mask. */
export function classifyBinaryMask(
  mask: Uint8Array,
  width: number,
  height: number,
  hotspotX: number,
  hotspotY: number,
): CursorClassification {
  let minX = width;
  let maxX = -1;
  let minY = height;
  let maxY = -1;
  let opaqueCount = 0;

  for (let y = 0; y < height; y++) {
    const rowOff = y * width;
    for (let x = 0; x < width; x++) {
      if (mask[rowOff + x] === 1) {
        opaqueCount++;
        if (x < minX) minX = x;
        if (x > maxX) maxX = x;
        if (y < minY) minY = y;
        if (y > maxY) maxY = y;
      }
    }
  }

  if (opaqueCount < 8 || maxX < minX || maxY < minY) {
    return { cursorClass: 'Unknown', confidence: 0 };
  }

  const bw = maxX - minX + 1;
  const bh = maxY - minY + 1;
  if (bw < 2 || bh < 2 || Math.max(bw, bh) < 6) {
    return { cursorClass: 'Unknown', confidence: 0 };
  }

  const aspect = bw / bh;
  const fillRatio = opaqueCount / (bw * bh);
  const hx = clamp01((hotspotX - minX) / Math.max(1, bw - 1));
  const hy = clamp01((hotspotY - minY) / Math.max(1, bh - 1));

  // Symmetry IoU + per-row widths & per-column heights inside the tight bounding box.
  let symHMatch = 0;
  let symHUnion = 0;
  let symVMatch = 0;
  let symVUnion = 0;

  const rowW = new Array<number>(bh).fill(0);
  const colH = new Array<number>(bw).fill(0);
  const firstOpaqueInRow = new Array<number>(bh).fill(-1);

  for (let ry = 0; ry < bh; ry++) {
    const sy = minY + ry;
    const mirrorSy = minY + (bh - 1 - ry);
    const rowOff = sy * width;
    const mirrorRowOff = mirrorSy * width;
    for (let rx = 0; rx < bw; rx++) {
      const sx = minX + rx;
      const mirrorSx = minX + (bw - 1 - rx);
      const a = mask[rowOff + sx] === 1;
      const bhMirror = mask[rowOff + mirrorSx] === 1;
      const bvMirror = mask[mirrorRowOff + sx] === 1;

      if (a) {
        rowW[ry] = (rowW[ry] ?? 0) + 1;
        colH[rx] = (colH[rx] ?? 0) + 1;
        if (firstOpaqueInRow[ry] === -1) firstOpaqueInRow[ry] = rx;
      }
      if (a || bhMirror) {
        symHUnion++;
        if (a && bhMirror) symHMatch++;
      }
      if (a || bvMirror) {
        symVUnion++;
        if (a && bvMirror) symVMatch++;
      }
    }
  }

  const symH = symHUnion > 0 ? symHMatch / symHUnion : 0;
  const symV = symVUnion > 0 ? symVMatch / symVUnion : 0;

  const midRowStart = Math.floor(0.3 * bh);
  const midRowEnd = Math.max(midRowStart + 1, Math.ceil(0.7 * bh));
  const midRowMean = meanSlice(rowW, midRowStart, Math.min(bh, midRowEnd));
  const topBandMax = maxSlice(rowW, 0, Math.min(bh, Math.max(1, Math.ceil(0.35 * bh))));
  const botBandMax = maxSlice(rowW, Math.min(bh - 1, Math.floor(0.65 * bh)), bh);

  const midColStart = Math.floor(0.3 * bw);
  const midColEnd = Math.max(midColStart + 1, Math.ceil(0.7 * bw));
  const midColMean = meanSlice(colH, midColStart, Math.min(bw, midColEnd));
  const leftBandMax = maxSlice(colH, 0, Math.min(bw, Math.max(1, Math.ceil(0.35 * bw))));
  const rightBandMax = maxSlice(colH, Math.min(bw - 1, Math.floor(0.65 * bw)), bw);

  const firstCol = colH[0] ?? 0;
  const lastCol = colH[bw - 1] ?? 0;
  const firstRow = rowW[0] ?? 0;
  const lastRow = rowW[bh - 1] ?? 0;

  // 1. ResizeH
  if (
    aspect >= 1.25 &&
    symH >= 0.75 &&
    symV >= 0.75 &&
    leftBandMax >= 1.6 * midColMean &&
    rightBandMax >= 1.6 * midColMean &&
    firstCol <= 0.55 * leftBandMax &&
    lastCol <= 0.55 * rightBandMax
  ) {
    return { cursorClass: 'ResizeH', confidence: Math.min(0.99, 0.5 + 0.25 * symH + 0.24 * symV) };
  }

  // 2. ResizeV
  if (
    aspect <= 0.8 &&
    symH >= 0.75 &&
    symV >= 0.75 &&
    topBandMax >= 1.6 * midRowMean &&
    botBandMax >= 1.6 * midRowMean &&
    firstRow <= 0.55 * topBandMax &&
    lastRow <= 0.55 * botBandMax
  ) {
    return { cursorClass: 'ResizeV', confidence: Math.min(0.99, 0.5 + 0.25 * symH + 0.24 * symV) };
  }

  // 3. IBeam (flat-serif OR thin bar)
  const flatSerif =
    topBandMax >= 1.6 * midRowMean &&
    botBandMax >= 1.6 * midRowMean &&
    firstRow >= 0.6 * topBandMax &&
    lastRow >= 0.6 * botBandMax;
  const maxRowWidth = maxSlice(rowW, 0, bh);
  const thinBar = aspect <= 0.35 && maxRowWidth <= 4 && fillRatio >= 0.55;
  if (aspect <= 0.7 && symH >= 0.75 && symV >= 0.75 && (flatSerif || thinBar)) {
    return { cursorClass: 'IBeam', confidence: Math.min(0.99, 0.5 + 0.25 * symH + 0.24 * symV) };
  }

  // 4. Arrow
  const straightRows = Math.min(bh, Math.max(3, Math.floor(0.6 * bh)));
  let straightHits = 0;
  for (let r = 0; r < straightRows; r++) {
    const col = firstOpaqueInRow[r] ?? -1;
    if (col >= 0 && col <= 1) straightHits++;
  }
  const leftStraightness = straightRows > 0 ? straightHits / straightRows : 0;
  if (
    hx <= 0.25 &&
    hy <= 0.25 &&
    symH < 0.7 &&
    symV < 0.7 &&
    firstRow <= 3 &&
    midRowMean >= 1.5 * firstRow &&
    leftStraightness >= 0.75
  ) {
    return {
      cursorClass: 'Arrow',
      confidence: Math.min(0.98, 0.55 + 0.35 * leftStraightness + 0.08 * (1 - symH)),
    };
  }

  // 5. Hand
  const fingerEnd = Math.min(bh, Math.max(2, Math.floor(0.35 * bh)));
  const fingerMean = meanSlice(rowW, 0, fingerEnd);
  const palmStart = Math.floor(0.45 * bh);
  const palmEnd = Math.min(bh, Math.max(palmStart + 1, Math.floor(0.85 * bh)));
  const palmMean = meanSlice(rowW, palmStart, palmEnd);
  if (
    hx >= 0.18 &&
    hx <= 0.7 &&
    hy <= 0.25 &&
    symV < 0.7 &&
    fingerMean <= 0.42 * bw &&
    palmMean >= 1.75 * fingerMean &&
    palmMean >= 0.55 * bw
  ) {
    return {
      cursorClass: 'Hand',
      confidence: Math.min(
        0.97,
        0.65 +
          0.25 * Math.min(1, (palmMean / Math.max(1, fingerMean) - 1.5) / 2) +
          0.07 * (1 - symV),
      ),
    };
  }

  return { cursorClass: 'Unknown', confidence: 0 };
}
