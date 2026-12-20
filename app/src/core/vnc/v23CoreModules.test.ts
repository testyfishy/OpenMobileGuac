/**
 * OpenMobileGuac v2.3 Direct VNC Core Modules Test Suite:
 * - AdaptiveVncQuality: preset bounds, rapid motion drop, medium burst detection,
 *   cooldown anti-chatter, crisp idle settle recovery, EWMA high-RTT bias & floor clamping,
 *   and dispose() timer cleanup.
 * - rfbScancodes: standard & extended (`0x80 | xx`) DOM KeyboardEvent.code mappings,
 *   X11 keysym fallback mappings, and 12-byte QEMU Extended Key Event (`-258`) serialization.
 */

import { afterEach, describe, expect, it, vi } from 'vitest';
import { AdaptiveVncQuality, type AdaptiveQualityPreset } from './adaptiveQuality.ts';
import {
  domCodeToRfbScancode,
  encodeQemuExtendedKeyEvent,
  keysymToRfbScancode,
} from './rfbScancodes.ts';

describe('AdaptiveVncQuality', () => {
  afterEach(() => {
    vi.useRealTimers();
  });

  it('initializes at the idle quality bound for each preset without emitting on construct', () => {
    const expectedIdle: ReadonlyArray<readonly [AdaptiveQualityPreset, number]> = [
      ['low', 6],
      ['fast', 9],
      ['auto', 9],
      ['best', 9],
    ];

    for (const [basePreset, idle] of expectedIdle) {
      const changes: number[] = [];
      const controller = new AdaptiveVncQuality({
        basePreset,
        onQualityChange: (q) => changes.push(q),
      });

      expect(controller.currentQuality).toBe(idle);
      expect(controller.ewmaRttMs).toBeNull();
      expect(changes).toEqual([]);
      controller.dispose();
    }
  });

  it('drops quality on rapid single-frame motion (>= 0.18) and restores crisp idle quality after settleDelayMs', () => {
    vi.useFakeTimers();
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: (q) => changes.push(q),
      cooldownMs: 350,
      settleDelayMs: 450,
    });

    // Small damage below thresholds does not drop quality
    controller.onFrameMotion(0.02, 1000);
    expect(controller.currentQuality).toBe(9);
    expect(changes).toEqual([]);

    // Rapid damage (>= 0.18) drops immediately to motion level (7)
    controller.onFrameMotion(0.18, 1050);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([7]);

    // Still in motion just before settleDelayMs elapses
    vi.advanceTimersByTime(449);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([7]);

    // Settles cleanly back to crisp idle quality (9) at 450 ms
    vi.advanceTimersByTime(1);
    expect(controller.currentQuality).toBe(9);
    expect(changes).toEqual([7, 9]);

    controller.dispose();
  });

  it('detects >= 3 medium frames within 250 ms as motion, but ignores sparse medium frames', () => {
    vi.useFakeTimers();
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'fast',
      onQualityChange: (q) => changes.push(q),
    });

    // Sparse medium frames (> 250 ms apart) never accumulate 3 in window
    controller.onFrameMotion(0.08, 1000);
    controller.onFrameMotion(0.08, 1300);
    controller.onFrameMotion(0.08, 1600);
    expect(controller.currentQuality).toBe(9);
    expect(changes).toEqual([]);

    // Burst of 3 medium frames within 250 ms drops to fast motion level (7)
    controller.onFrameMotion(0.08, 2000);
    controller.onFrameMotion(0.08, 2100);
    expect(controller.currentQuality).toBe(9);
    controller.onFrameMotion(0.08, 2240);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([7]);

    // Ongoing motion resets the 160 ms settle deadline
    vi.advanceTimersByTime(120);
    controller.onFrameMotion(0.2, 2360);
    vi.advanceTimersByTime(140);
    controller.onFrameMotion(0.2, 2500);
    vi.advanceTimersByTime(159);
    expect(controller.currentQuality).toBe(7);

    vi.advanceTimersByTime(1);
    expect(controller.currentQuality).toBe(9);
    expect(changes).toEqual([7, 9]);

    controller.dispose();
  });

  it('enforces cooldownMs anti-chatter between transitions and still settles when cooldown > settleDelayMs', () => {
    vi.useFakeTimers();
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: (q) => changes.push(q),
      cooldownMs: 350,
      settleDelayMs: 200,
    });

    // Drop to motion (7) at t = 1000
    controller.onFrameMotion(0.25, 1000);
    expect(changes).toEqual([7]);

    // High RTT arrives 100 ms later (within 350 ms cooldown): must NOT chatter
    controller.onRttSample(110, 1100);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([7]);

    // At 200 ms (t = 1200), settle fires while still in cooldown; defers remaining 150 ms
    vi.advanceTimersByTime(200);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([7]);

    // At 350 ms total (t = 1350), cooldown expires and settles to idle minus high-RTT bias (9 - 1 = 8)
    vi.advanceTimersByTime(150);
    expect(controller.currentQuality).toBe(8);
    expect(changes).toEqual([7, 8]);

    controller.dispose();
  });

  it('tracks EWMA RTT (alpha = 0.25), biases quality down above 70 ms, and clamps to highRtt floor', () => {
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'best',
      onQualityChange: (q) => changes.push(q),
      cooldownMs: 350,
    });

    // Low RTT keeps idle quality (9)
    controller.onRttSample(20, 1000);
    expect(controller.ewmaRttMs).toBe(20);
    expect(controller.currentQuality).toBe(9);

    // Single spike smoothed by EWMA: 0.25 * 140 + 0.75 * 20 = 50 ms (<= 70 ms) -> no drop
    controller.onRttSample(140, 1400);
    expect(controller.ewmaRttMs).toBeCloseTo(50, 5);
    expect(controller.currentQuality).toBe(9);

    // Sustained > 70 ms RTT pushes EWMA above 70 ms -> 1-step drop (9 -> 8)
    controller.onRttSample(160, 1800); // 0.25*160 + 0.75*50 = 77.5 ms
    expect(controller.ewmaRttMs).toBeCloseTo(77.5, 5);
    expect(controller.currentQuality).toBe(8);
    expect(changes).toEqual([8]);

    // Severe RTT (> 140 ms) drops by 2 steps from idle (9 -> 7)
    controller.onRttSample(360, 2200); // 0.25*360 + 0.75*77.5 = 148.125 ms
    expect(controller.ewmaRttMs).toBeCloseTo(148.125, 5);
    expect(controller.currentQuality).toBe(7);
    expect(changes).toEqual([8, 7]);

    // Combining motion (8) + severe RTT bias (-2 -> 6) hits best.highRtt floor (6)
    controller.onFrameMotion(0.3, 2600);
    expect(controller.currentQuality).toBe(6);
    expect(changes).toEqual([8, 7, 6]);

    controller.dispose();
  });

  it('clamps to preset highRtt floor across low preset and ignores invalid inputs', () => {
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'low',
      onQualityChange: (q) => changes.push(q),
      cooldownMs: 0,
    });

    controller.onRttSample(-5, 1000);
    controller.onRttSample(Number.NaN, 1000);
    controller.onFrameMotion(Number.NaN, 1000);
    expect(controller.currentQuality).toBe(6);
    expect(changes).toEqual([]);

    // Severe RTT + rapid motion: low.motion(4) - 2 = 2 -> clamped to low.highRtt(3)
    controller.onRttSample(250, 1000);
    expect(controller.currentQuality).toBe(4);
    controller.onFrameMotion(0.5, 1100);
    expect(controller.currentQuality).toBe(3);

    controller.dispose();
  });

  it('cancels pending settle timer and suppresses further updates after dispose()', () => {
    vi.useFakeTimers();
    const changes: number[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: (q) => changes.push(q),
      settleDelayMs: 450,
    });

    controller.onFrameMotion(0.35, 1000);
    expect(changes).toEqual([7]);

    controller.dispose();

    // Advancing past settleDelayMs must NOT invoke onQualityChange
    vi.advanceTimersByTime(2000);
    expect(changes).toEqual([7]);

    // Post-dispose calls are no-ops
    controller.onRttSample(200, 4000);
    controller.onFrameMotion(0.5, 5000);
    expect(changes).toEqual([7]);
  });
});

describe('rfbScancodes', () => {
  it('maps standard non-extended DOM KeyboardEvent.code values to XT Set 1 scancodes', () => {
    expect(domCodeToRfbScancode('Escape')).toBe(0x01);
    expect(domCodeToRfbScancode('Digit1')).toBe(0x02);
    expect(domCodeToRfbScancode('Digit0')).toBe(0x0b);
    expect(domCodeToRfbScancode('Minus')).toBe(0x0c);
    expect(domCodeToRfbScancode('Equal')).toBe(0x0d);
    expect(domCodeToRfbScancode('Backspace')).toBe(0x0e);
    expect(domCodeToRfbScancode('Tab')).toBe(0x0f);
    expect(domCodeToRfbScancode('KeyQ')).toBe(0x10);
    expect(domCodeToRfbScancode('KeyP')).toBe(0x19);
    expect(domCodeToRfbScancode('BracketLeft')).toBe(0x1a);
    expect(domCodeToRfbScancode('BracketRight')).toBe(0x1b);
    expect(domCodeToRfbScancode('Enter')).toBe(0x1c);
    expect(domCodeToRfbScancode('ControlLeft')).toBe(0x1d);
    expect(domCodeToRfbScancode('KeyA')).toBe(0x1e);
    expect(domCodeToRfbScancode('Semicolon')).toBe(0x27);
    expect(domCodeToRfbScancode('Quote')).toBe(0x28);
    expect(domCodeToRfbScancode('Backquote')).toBe(0x29);
    expect(domCodeToRfbScancode('ShiftLeft')).toBe(0x2a);
    expect(domCodeToRfbScancode('Backslash')).toBe(0x2b);
    expect(domCodeToRfbScancode('KeyZ')).toBe(0x2c);
    expect(domCodeToRfbScancode('KeyM')).toBe(0x32);
    expect(domCodeToRfbScancode('Comma')).toBe(0x33);
    expect(domCodeToRfbScancode('Period')).toBe(0x34);
    expect(domCodeToRfbScancode('Slash')).toBe(0x35);
    expect(domCodeToRfbScancode('ShiftRight')).toBe(0x36);
    expect(domCodeToRfbScancode('AltLeft')).toBe(0x38);
    expect(domCodeToRfbScancode('Space')).toBe(0x39);
    expect(domCodeToRfbScancode('CapsLock')).toBe(0x3a);
    expect(domCodeToRfbScancode('F1')).toBe(0x3b);
    expect(domCodeToRfbScancode('F10')).toBe(0x44);
    expect(domCodeToRfbScancode('F11')).toBe(0x57);
    expect(domCodeToRfbScancode('F12')).toBe(0x58);
  });

  it('encodes extended 0xe0 XT keys as 0x80 | xx per QEMU Extended Key Event (-258)', () => {
    expect(domCodeToRfbScancode('NumpadEnter')).toBe(0x80 | 0x1c);
    expect(domCodeToRfbScancode('ControlRight')).toBe(0x80 | 0x1d);
    expect(domCodeToRfbScancode('AltRight')).toBe(0x80 | 0x38);
    expect(domCodeToRfbScancode('Home')).toBe(0x80 | 0x47);
    expect(domCodeToRfbScancode('ArrowUp')).toBe(0x80 | 0x48);
    expect(domCodeToRfbScancode('PageUp')).toBe(0x80 | 0x49);
    expect(domCodeToRfbScancode('ArrowLeft')).toBe(0x80 | 0x4b);
    expect(domCodeToRfbScancode('ArrowRight')).toBe(0x80 | 0x4d);
    expect(domCodeToRfbScancode('End')).toBe(0x80 | 0x4f);
    expect(domCodeToRfbScancode('ArrowDown')).toBe(0x80 | 0x50);
    expect(domCodeToRfbScancode('PageDown')).toBe(0x80 | 0x51);
    expect(domCodeToRfbScancode('Insert')).toBe(0x80 | 0x52);
    expect(domCodeToRfbScancode('Delete')).toBe(0x80 | 0x53);
    expect(domCodeToRfbScancode('MetaLeft')).toBe(0x80 | 0x5b);
    expect(domCodeToRfbScancode('MetaRight')).toBe(0x80 | 0x5c);

    // Unknown and prototype-property strings safely return null
    expect(domCodeToRfbScancode('UnknownKey')).toBeNull();
    expect(domCodeToRfbScancode('toString')).toBeNull();
  });

  it('maps X11 keysyms via fallback for letters, digits, control keys, modifiers, arrows, and F1..F12', () => {
    // Upper and lower case Latin letters resolve to the same physical scancode
    expect(keysymToRfbScancode(0x0061)).toBe(0x1e); // 'a'
    expect(keysymToRfbScancode(0x0041)).toBe(0x1e); // 'A'
    expect(keysymToRfbScancode(0x007a)).toBe(0x2c); // 'z'
    expect(keysymToRfbScancode(0x005a)).toBe(0x2c); // 'Z'

    // Digits
    expect(keysymToRfbScancode(0x0030)).toBe(0x0b); // '0'
    expect(keysymToRfbScancode(0x0031)).toBe(0x02); // '1'
    expect(keysymToRfbScancode(0x0039)).toBe(0x0a); // '9'

    // Control keys
    expect(keysymToRfbScancode(0xff0d)).toBe(0x1c); // Return
    expect(keysymToRfbScancode(0xff08)).toBe(0x0e); // BackSpace
    expect(keysymToRfbScancode(0xff09)).toBe(0x0f); // Tab
    expect(keysymToRfbScancode(0xff1b)).toBe(0x01); // Escape

    // Modifiers 0xffe1..0xffeb
    expect(keysymToRfbScancode(0xffe1)).toBe(0x2a); // Shift_L
    expect(keysymToRfbScancode(0xffe2)).toBe(0x36); // Shift_R
    expect(keysymToRfbScancode(0xffe3)).toBe(0x1d); // Control_L
    expect(keysymToRfbScancode(0xffe4)).toBe(0x9d); // Control_R
    expect(keysymToRfbScancode(0xffe5)).toBe(0x3a); // Caps_Lock
    expect(keysymToRfbScancode(0xffe7)).toBe(0xdb); // Meta_L
    expect(keysymToRfbScancode(0xffe8)).toBe(0xdc); // Meta_R
    expect(keysymToRfbScancode(0xffe9)).toBe(0x38); // Alt_L
    expect(keysymToRfbScancode(0xffea)).toBe(0xb8); // Alt_R
    expect(keysymToRfbScancode(0xffeb)).toBe(0xdb); // Super_L

    // Arrows
    expect(keysymToRfbScancode(0xff51)).toBe(0xcb); // Left
    expect(keysymToRfbScancode(0xff52)).toBe(0xc8); // Up
    expect(keysymToRfbScancode(0xff53)).toBe(0xcd); // Right
    expect(keysymToRfbScancode(0xff54)).toBe(0xd0); // Down

    // F1..F12
    expect(keysymToRfbScancode(0xffbe)).toBe(0x3b); // F1
    expect(keysymToRfbScancode(0xffc7)).toBe(0x44); // F10
    expect(keysymToRfbScancode(0xffc8)).toBe(0x57); // F11
    expect(keysymToRfbScancode(0xffc9)).toBe(0x58); // F12

    // Unmapped keysym returns null
    expect(keysymToRfbScancode(0x0101f600)).toBeNull();
  });

  it('serializes the exact 12-byte QEMU Extended Key Event wire message', () => {
    // Key down: ArrowUp (keysym 0xff52, scancode 0xc8)
    const downMsg = encodeQemuExtendedKeyEvent(0xff52, 0xc8, true);
    expect(downMsg).toBeInstanceOf(Uint8Array);
    expect(downMsg.byteLength).toBe(12);
    expect(Array.from(downMsg)).toEqual([
      255, // QEMU message type
      0, // Extended Key Event submessage
      0x00,
      0x01, // down = 1 (u16 BE)
      0x00,
      0x00,
      0xff,
      0x52, // keysym = 0x0000ff52 (u32 BE)
      0x00,
      0x00,
      0x00,
      0xc8, // keycode = 0x000000c8 (u32 BE)
    ]);

    // Key up: Unicode keysym 0x010020ac (€) with scancode 0x12 (KeyE)
    const upMsg = encodeQemuExtendedKeyEvent(0x010020ac, 0x12, false);
    expect(upMsg.byteLength).toBe(12);
    expect(Array.from(upMsg)).toEqual([
      255,
      0,
      0x00,
      0x00, // down = 0 (u16 BE)
      0x01,
      0x00,
      0x20,
      0xac, // keysym = 0x010020ac (u32 BE)
      0x00,
      0x00,
      0x00,
      0x12, // keycode = 0x00000012 (u32 BE)
    ]);
  });
});
