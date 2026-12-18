import { describe, expect, it } from 'vitest';
import {
  classifyFormFactor,
  classifyWindow,
  cutoutFrom,
  duoPostureOf,
  duoSystemRailSide,
  foldFromSignals,
  isMultiWindow,
  NO_FOLD,
  sameShape,
  shapeOf,
  type FoldSignals,
} from './deviceShape.ts';

// Window sizes (CSS px). iPhone Duo: derived from Apple's screenshot specifications at 3x
// (outer 1398×2034 px, inner 2007×2853 px); Galaxy Z Fold-class inner screen; iPad mini.
const DUO_OUTER = { width: 466, height: 678 };
const DUO_OUTER_LAND = { width: 678, height: 466 };
const DUO_INNER = { width: 669, height: 951 };
const DUO_INNER_LAND = { width: 951, height: 669 };
const PHONE = { width: 393, height: 852 };
const IPAD_MINI = { width: 744, height: 1133 };

describe('shapeOf', () => {
  it('the cover screen is phone-sized in both orientations', () => {
    expect(shapeOf(DUO_OUTER)).toMatchObject({ compact: true, landscape: false });
    expect(shapeOf(DUO_OUTER_LAND)).toMatchObject({ compact: true, landscape: true });
  });
  it('the inner screen is not, in both orientations', () => {
    expect(shapeOf(DUO_INNER)).toMatchObject({ compact: false, landscape: false });
    expect(shapeOf(DUO_INNER_LAND)).toMatchObject({ compact: false, landscape: true });
    expect(shapeOf(IPAD_MINI).compact).toBe(false);
  });
  it('a half-width Split View window on the inner screen is phone-sized', () => {
    expect(shapeOf({ width: 470, height: 669 })).toMatchObject({ compact: true, landscape: false });
  });
  it('an empty size is treated as a phone, not landscape', () => {
    expect(shapeOf({ width: 0, height: 0 })).toMatchObject({ compact: true, landscape: false });
  });
});

describe('classifyWindow', () => {
  it('without a keyboard: the current size, every time (fold and unfold)', () => {
    let s = shapeOf(DUO_OUTER);
    s = classifyWindow({ size: DUO_INNER_LAND, prev: s, keyboardUp: false });
    expect(s).toMatchObject({ compact: false, landscape: true, width: 951 });
    s = classifyWindow({ size: DUO_OUTER, prev: s, keyboardUp: false });
    expect(s).toMatchObject({ compact: true, landscape: false, width: 466 });
  });

  it('a keyboard that shrinks only the height keeps the shape', () => {
    const prev = shapeOf(PHONE);
    // A portrait phone with a 500 px keyboard would look landscape-ish / short.
    const s = classifyWindow({ size: { width: 393, height: 352 }, prev, keyboardUp: true });
    expect(s).toBe(prev);
    // A tablet with the keyboard up is not read as a phone.
    const tab = shapeOf(DUO_INNER_LAND);
    expect(classifyWindow({ size: { width: 951, height: 330 }, prev: tab, keyboardUp: true })).toBe(
      tab,
    );
  });

  it('a fold with the keyboard up applies at once, from the size last seen at that width', () => {
    const prev = shapeOf(DUO_INNER_LAND);
    const s = classifyWindow({
      size: { width: 466, height: 330 },
      prev,
      keyboardUp: true,
      remembered: DUO_OUTER,
      orientation: 'landscape', // ignored: the remembered size is better
    });
    expect(s).toMatchObject({ compact: true, landscape: false, width: 466 });
  });

  it('an unseen width with the keyboard up uses the device orientation for landscape', () => {
    const prev = shapeOf(PHONE);
    const s = classifyWindow({
      size: { width: 852, height: 120 },
      prev,
      keyboardUp: true,
      orientation: 'landscape',
    });
    expect(s).toMatchObject({ compact: true, landscape: true, width: 852 });
    const p = classifyWindow({
      size: { width: 669, height: 700 },
      prev,
      keyboardUp: true,
      orientation: 'portrait',
    });
    expect(p.landscape).toBe(false);
  });

  it('an unseen width with the keyboard up does not trust the shrunk height', () => {
    // A tablet rotated for the first time with the keyboard up.
    const tab = classifyWindow({
      size: { width: 1133, height: 340 },
      prev: shapeOf(IPAD_MINI),
      keyboardUp: true,
      orientation: 'landscape',
      screenShortSide: 744,
    });
    expect(tab).toMatchObject({ compact: false, landscape: true });
    // A first unfold to the inner screen's portrait with the keyboard up: the width decides.
    const inner = classifyWindow({
      size: { width: 669, height: 520 },
      prev: shapeOf(DUO_OUTER),
      keyboardUp: true,
      orientation: 'portrait',
      screenShortSide: 466, // stale: the other display
    });
    expect(inner).toMatchObject({ compact: false, landscape: false });
    // A first unfold to the inner screen's landscape: the screen's short side, if current.
    const land = classifyWindow({
      size: { width: 951, height: 330 },
      prev: shapeOf(DUO_OUTER),
      keyboardUp: true,
      orientation: 'landscape',
      screenShortSide: 669,
    });
    expect(land).toMatchObject({ compact: false, landscape: true });
  });

  it('sameShape compares every field', () => {
    expect(sameShape(shapeOf(DUO_OUTER), shapeOf(DUO_OUTER))).toBe(true);
    expect(sameShape(shapeOf(DUO_OUTER), shapeOf({ width: 467, height: 678 }))).toBe(false);
  });
});

describe('cutoutFrom', () => {
  it('an asymmetric safe area names the camera side', () => {
    expect(cutoutFrom(undefined, { left: 0, right: 59 })).toBe('right');
    expect(cutoutFrom(-90, { left: 48, right: 0 })).toBe('left');
  });
  it('equal or no insets fall back to window.orientation', () => {
    expect(cutoutFrom(90, { left: 59, right: 59 })).toBe('left');
    expect(cutoutFrom(-90, null)).toBe('right');
    expect(cutoutFrom(0, { left: 0, right: 0 })).toBe('unknown');
    expect(cutoutFrom(90, { left: 3, right: 0 })).toBe('left');
  });
});

describe('foldFromSignals', () => {
  const base: FoldSignals = { stacked: false, sideBySide: false, width: 841, height: 673 };

  it('no API: no fold', () => {
    expect(foldFromSignals(base)).toEqual(NO_FOLD);
  });

  it('two stacked segments: a horizontal hinge at the lower segment', () => {
    const f = foldFromSignals({
      ...base,
      segments: [
        { top: 0, height: 330, left: 0, width: 841 },
        { top: 343, height: 330, left: 0, width: 841 },
      ],
    });
    expect(f).toEqual({ horizontalFold: true, foldTop: 343, foldBottom: 330 });
  });

  it('segments in any order', () => {
    const f = foldFromSignals({
      ...base,
      segments: [
        { top: 337, height: 336 },
        { top: 0, height: 337 },
      ],
    });
    expect(f).toEqual({ horizontalFold: true, foldTop: 337, foldBottom: 337 });
  });

  it('side-by-side segments (book fold): no horizontal fold', () => {
    const f = foldFromSignals({
      ...base,
      segments: [
        { top: 0, height: 669, left: 0, width: 475 },
        { top: 0, height: 669, left: 476, width: 475 },
      ],
      posture: 'folded',
      angle: 90,
    });
    expect(f).toEqual(NO_FOLD);
  });

  it('the media query alone: hinge at half height', () => {
    expect(foldFromSignals({ ...base, stacked: true })).toEqual({
      horizontalFold: true,
      foldTop: 337,
      foldBottom: 337,
    });
  });

  it('posture "folded" with a side-by-side media query is a book fold', () => {
    expect(foldFromSignals({ ...base, sideBySide: true, posture: 'folded', angle: 90 })).toEqual(
      NO_FOLD,
    );
  });

  it('posture only: a near-square landscape window turned from natural portrait', () => {
    expect(foldFromSignals({ ...base, posture: 'folded', angle: 90 }).horizontalFold).toBe(true);
    expect(foldFromSignals({ ...base, posture: 'folded', angle: 270 }).horizontalFold).toBe(true);
  });

  it('posture only does not misfire on an iPhone Duo / Pixel Fold style book fold', () => {
    // Natural orientation landscape (angle 0): the hinge is vertical.
    const duo = { stacked: false, sideBySide: false, width: 951, height: 669 };
    expect(foldFromSignals({ ...duo, posture: 'folded', angle: 0 })).toEqual(NO_FOLD);
    // Angle unknown: not enough to tell.
    expect(foldFromSignals({ ...duo, posture: 'folded' })).toEqual(NO_FOLD);
    // Portrait: never a horizontal fold from posture alone.
    expect(
      foldFromSignals({ ...duo, width: 669, height: 951, posture: 'folded', angle: 90 }),
    ).toEqual(NO_FOLD);
  });

  it('posture only does not misfire on a flip phone turned sideways (tall screen)', () => {
    expect(
      foldFromSignals({ ...base, width: 880, height: 380, posture: 'folded', angle: 90 }),
    ).toEqual(NO_FOLD);
  });

  it('posture "continuous": no fold', () => {
    expect(foldFromSignals({ ...base, posture: 'continuous', angle: 90 })).toEqual(NO_FOLD);
  });
});

describe('isMultiWindow (iPadOS Stage Manager / Split View)', () => {
  const IPAD_13 = { width: 1366, height: 1024 };
  const IPHONE = { width: 852, height: 393 };

  it('detects Stage Manager and Split View windows on iPad', () => {
    expect(isMultiWindow({ width: 650, height: 1024 }, IPAD_13)).toBe(true);
    expect(isMultiWindow({ width: 1050, height: 860 }, IPAD_13)).toBe(true);
  });

  it('is false for full-screen iPad windows (either orientation) and phones', () => {
    expect(isMultiWindow(IPAD_13, IPAD_13)).toBe(false);
    expect(isMultiWindow({ width: 1024, height: 1366 }, IPAD_13)).toBe(false);
    expect(isMultiWindow({ width: 393, height: 800 }, IPHONE)).toBe(false);
  });
});

describe('classifyFormFactor & duoPostureOf (iPhone Duo outer vs inner)', () => {
  it('identifies iPhone Duo outer and inner screens across Apple spec dimensions', () => {
    expect(classifyFormFactor(DUO_OUTER)).toBe('duo-outer');
    expect(classifyFormFactor(DUO_OUTER_LAND)).toBe('duo-outer');
    expect(classifyFormFactor(DUO_INNER)).toBe('duo-inner');
    expect(classifyFormFactor(DUO_INNER_LAND)).toBe('duo-inner');
    // Alternate 1878x2670 @3x inner display spec (626x890 pt).
    expect(classifyFormFactor({ width: 626, height: 890 })).toBe('duo-inner');
    expect(classifyFormFactor({ width: 890, height: 626 })).toBe('duo-inner');
    // iOS Display Zoom ("Larger Text", ~0.85x points) keeps outer and inner cleanly separated.
    expect(classifyFormFactor({ width: 397, height: 578 })).toBe('duo-outer');
    expect(classifyFormFactor({ width: 532, height: 757 })).toBe('duo-inner');
    expect(classifyFormFactor({ width: 757, height: 532 })).toBe('duo-inner');
  });

  it('never misclassifies iPad 50/50 Split View or Stage Manager windows as iPhone Duo', () => {
    const ipad13 = { width: 1366, height: 1024 };
    const ipad11 = { width: 1180, height: 820 };
    const ipadMini = { width: 1133, height: 744 };
    // Native iOS confirms non-Duo ('none') -> never applies Duo geometry heuristics.
    expect(classifyFormFactor({ width: 678, height: 1024 }, 'none')).toBe('tablet');
    expect(classifyFormFactor({ width: 585, height: 820 }, 'none')).toBe('tablet');
    expect(classifyFormFactor({ width: 680, height: 480 }, 'none')).toBe('phone');
    // Even before native bridge initializes ('unknown'), physical tablet screenSize blocks Duo.
    expect(classifyFormFactor({ width: 678, height: 1024 }, 'unknown', ipad13)).toBe('tablet');
    expect(classifyFormFactor({ width: 585, height: 820 }, 'unknown', ipad11)).toBe('tablet');
    expect(classifyFormFactor({ width: 561, height: 744 }, 'unknown', ipadMini)).toBe('tablet');
    expect(classifyFormFactor({ width: 680, height: 480 }, 'unknown', ipad13)).toBe('phone');
  });

  it('never misclassifies standard tall iPhones, iPads, or narrow iPad Split View panes as Duo', () => {
    expect(classifyFormFactor({ width: 375, height: 667 })).toBe('phone');
    expect(classifyFormFactor(PHONE)).toBe('phone');
    expect(classifyFormFactor({ width: 852, height: 393 })).toBe('phone');
    expect(classifyFormFactor({ width: 440, height: 956 })).toBe('phone');
    expect(classifyFormFactor({ width: 438, height: 1024 })).toBe('phone');
    expect(classifyFormFactor(IPAD_MINI)).toBe('tablet');
    expect(classifyFormFactor({ width: 1180, height: 820 })).toBe('tablet');
    expect(classifyFormFactor({ width: 1366, height: 1024 })).toBe('tablet');
  });

  it('honors native SceneDelegate Duo screen classification over transient WebView sizes', () => {
    // Mid-keyboard shrink on outer screen still resolves to duo-outer when native confirms it.
    expect(classifyFormFactor({ width: 466, height: 360 }, 'outer')).toBe('duo-outer');
    expect(classifyFormFactor({ width: 669, height: 500 }, 'inner')).toBe('duo-inner');
  });

  it('locks iPhone Duo outer screen strictly to outer (portrait) and specializes inner portrait vs landscape', () => {
    expect(duoPostureOf('duo-outer', false)).toBe('outer');
    expect(duoPostureOf('duo-outer', true)).toBe('outer');
    expect(duoPostureOf('duo-inner', false)).toBe('inner-portrait');
    expect(duoPostureOf('duo-inner', true)).toBe('inner-landscape');
    expect(duoPostureOf('phone', true)).toBe('none');
    expect(duoPostureOf('tablet', true)).toBe('none');
  });

  it('detects Apple iPhone Duo side system column only on Duo with wide asymmetric safe-area margin', () => {
    expect(duoSystemRailSide('duo-inner', { left: 0, right: 86 })).toBe('right');
    expect(duoSystemRailSide('duo-outer', { left: 0, right: 86 })).toBe('right');
    expect(duoSystemRailSide('duo-inner', { left: 86, right: 0 })).toBe('left');
    // Top status bar (no wide side inset) -> no rail.
    expect(duoSystemRailSide('duo-inner', { left: 0, right: 0 })).toBe('none');
    // Standard iPhone landscape (symmetric 59 px safe areas) & iPads -> never activates Duo rail.
    expect(duoSystemRailSide('phone', { left: 59, right: 59 })).toBe('none');
    expect(duoSystemRailSide('phone', { left: 0, right: 86 })).toBe('none');
    expect(duoSystemRailSide('tablet', { left: 0, right: 86 })).toBe('none');
  });
});
