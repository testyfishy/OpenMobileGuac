/**
 * QEMU Extended Key Event (RFB pseudo-encoding `-258`) XT Set 1 scancode tables and wire encoder.
 *
 * Per the QEMU Extended Key Event RFB specification, extended (`0xe0 xx`) XT scancodes are encoded
 * in a single byte as `0x80 | xx`, and sent in a 12-byte Client-to-Server message:
 * `[255 (QEMU), 0 (ExtendedKey submessage), down (u16 BE), keysym (u32 BE), keycode (u32 BE)]`.
 */

const RFB_MSG_QEMU = 255;
const RFB_QEMU_SUBMSG_EXTENDED_KEY = 0;

/**
 * Standard DOM `KeyboardEvent.code` -> QEMU/RFB XT Set 1 scancode (`0xe0 xx` encoded as `0x80 | xx`).
 */
const DOM_CODE_TO_RFB_SCANCODE: ReadonlyMap<string, number> = new Map<string, number>([
  // Escape & function row
  ['Escape', 0x01],
  ['F1', 0x3b],
  ['F2', 0x3c],
  ['F3', 0x3d],
  ['F4', 0x3e],
  ['F5', 0x3f],
  ['F6', 0x40],
  ['F7', 0x41],
  ['F8', 0x42],
  ['F9', 0x43],
  ['F10', 0x44],
  ['F11', 0x57],
  ['F12', 0x58],
  ['PrintScreen', 0x80 | 0x37],
  ['ScrollLock', 0x46],
  ['Pause', 0x80 | 0x46],

  // Number row
  ['Backquote', 0x29],
  ['Digit1', 0x02],
  ['Digit2', 0x03],
  ['Digit3', 0x04],
  ['Digit4', 0x05],
  ['Digit5', 0x06],
  ['Digit6', 0x07],
  ['Digit7', 0x08],
  ['Digit8', 0x09],
  ['Digit9', 0x0a],
  ['Digit0', 0x0b],
  ['Minus', 0x0c],
  ['Equal', 0x0d],
  ['Backspace', 0x0e],

  // Top alpha row
  ['Tab', 0x0f],
  ['KeyQ', 0x10],
  ['KeyW', 0x11],
  ['KeyE', 0x12],
  ['KeyR', 0x13],
  ['KeyT', 0x14],
  ['KeyY', 0x15],
  ['KeyU', 0x16],
  ['KeyI', 0x17],
  ['KeyO', 0x18],
  ['KeyP', 0x19],
  ['BracketLeft', 0x1a],
  ['BracketRight', 0x1b],
  ['Backslash', 0x2b],

  // Home alpha row
  ['CapsLock', 0x3a],
  ['KeyA', 0x1e],
  ['KeyS', 0x1f],
  ['KeyD', 0x20],
  ['KeyF', 0x21],
  ['KeyG', 0x22],
  ['KeyH', 0x23],
  ['KeyJ', 0x24],
  ['KeyK', 0x25],
  ['KeyL', 0x26],
  ['Semicolon', 0x27],
  ['Quote', 0x28],
  ['Enter', 0x1c],

  // Bottom alpha row
  ['ShiftLeft', 0x2a],
  ['IntlBackslash', 0x56],
  ['KeyZ', 0x2c],
  ['KeyX', 0x2d],
  ['KeyC', 0x2e],
  ['KeyV', 0x2f],
  ['KeyB', 0x30],
  ['KeyN', 0x31],
  ['KeyM', 0x32],
  ['Comma', 0x33],
  ['Period', 0x34],
  ['Slash', 0x35],
  ['ShiftRight', 0x36],

  // Bottom modifier row
  ['ControlLeft', 0x1d],
  ['MetaLeft', 0x80 | 0x5b],
  ['OSLeft', 0x80 | 0x5b],
  ['AltLeft', 0x38],
  ['Space', 0x39],
  ['AltRight', 0x80 | 0x38],
  ['MetaRight', 0x80 | 0x5c],
  ['OSRight', 0x80 | 0x5c],
  ['ContextMenu', 0x80 | 0x5d],
  ['ControlRight', 0x80 | 0x1d],

  // Navigation & editing cluster
  ['Insert', 0x80 | 0x52],
  ['Home', 0x80 | 0x47],
  ['PageUp', 0x80 | 0x49],
  ['Delete', 0x80 | 0x53],
  ['End', 0x80 | 0x4f],
  ['PageDown', 0x80 | 0x51],

  // Arrow keys
  ['ArrowUp', 0x80 | 0x48],
  ['ArrowLeft', 0x80 | 0x4b],
  ['ArrowDown', 0x80 | 0x50],
  ['ArrowRight', 0x80 | 0x4d],

  // Numpad
  ['NumLock', 0x45],
  ['NumpadDivide', 0x80 | 0x35],
  ['NumpadMultiply', 0x37],
  ['NumpadSubtract', 0x4a],
  ['NumpadAdd', 0x4e],
  ['NumpadEnter', 0x80 | 0x1c],
  ['Numpad7', 0x47],
  ['Numpad8', 0x48],
  ['Numpad9', 0x49],
  ['Numpad4', 0x4b],
  ['Numpad5', 0x4c],
  ['Numpad6', 0x4d],
  ['Numpad1', 0x4f],
  ['Numpad2', 0x50],
  ['Numpad3', 0x51],
  ['Numpad0', 0x52],
  ['NumpadDecimal', 0x53],
  ['NumpadEqual', 0x59],

  // International & media keys
  ['IntlRo', 0x73],
  ['IntlYen', 0x7d],
  ['AudioVolumeMute', 0x80 | 0x20],
  ['AudioVolumeDown', 0x80 | 0x2e],
  ['AudioVolumeUp', 0x80 | 0x30],
]);

/**
 * Fallback X11 keysym -> QEMU/RFB XT scancode table for environments where only an X11 keysym
 * is available (such as mobile soft-keyboards or synthetic shortcut keys).
 */
const KEYSYM_TO_RFB_SCANCODE: ReadonlyMap<number, number> = new Map<number, number>([
  // Space & US ASCII punctuation
  [0x0020, 0x39], // Space
  [0x0021, 0x02], // !
  [0x0022, 0x28], // "
  [0x0023, 0x04], // #
  [0x0024, 0x05], // $
  [0x0025, 0x06], // %
  [0x0026, 0x08], // &
  [0x0027, 0x28], // '
  [0x0028, 0x0a], // (
  [0x0029, 0x0b], // )
  [0x002a, 0x09], // *
  [0x002b, 0x0d], // +
  [0x002c, 0x33], // ,
  [0x002d, 0x0c], // -
  [0x002e, 0x34], // .
  [0x002f, 0x35], // /
  [0x003a, 0x27], // :
  [0x003b, 0x27], // ;
  [0x003c, 0x33], // <
  [0x003d, 0x0d], // =
  [0x003e, 0x34], // >
  [0x003f, 0x35], // ?
  [0x0040, 0x03], // @
  [0x005b, 0x1a], // [
  [0x005c, 0x2b], // \
  [0x005d, 0x1b], // ]
  [0x005e, 0x07], // ^
  [0x005f, 0x0c], // _
  [0x0060, 0x29], // `
  [0x007b, 0x1a], // {
  [0x007c, 0x2b], // |
  [0x007d, 0x1b], // }
  [0x007e, 0x29], // ~

  // Digits 0..9
  [0x0030, 0x0b],
  [0x0031, 0x02],
  [0x0032, 0x03],
  [0x0033, 0x04],
  [0x0034, 0x05],
  [0x0035, 0x06],
  [0x0036, 0x07],
  [0x0037, 0x08],
  [0x0038, 0x09],
  [0x0039, 0x0a],

  // Latin letters (a..z)
  [0x0061, 0x1e], // a
  [0x0062, 0x30], // b
  [0x0063, 0x2e], // c
  [0x0064, 0x20], // d
  [0x0065, 0x12], // e
  [0x0066, 0x21], // f
  [0x0067, 0x22], // g
  [0x0068, 0x23], // h
  [0x0069, 0x17], // i
  [0x006a, 0x24], // j
  [0x006b, 0x25], // k
  [0x006c, 0x26], // l
  [0x006d, 0x32], // m
  [0x006e, 0x31], // n
  [0x006f, 0x18], // o
  [0x0070, 0x19], // p
  [0x0071, 0x10], // q
  [0x0072, 0x13], // r
  [0x0073, 0x1f], // s
  [0x0074, 0x14], // t
  [0x0075, 0x16], // u
  [0x0076, 0x2f], // v
  [0x0077, 0x11], // w
  [0x0078, 0x2d], // x
  [0x0079, 0x15], // y
  [0x007a, 0x2c], // z

  // Control & whitespace keys
  [0xff08, 0x0e], // BackSpace
  [0xff09, 0x0f], // Tab
  [0xff0d, 0x1c], // Return
  [0xff13, 0x80 | 0x46], // Pause
  [0xff14, 0x46], // Scroll_Lock
  [0xff1b, 0x01], // Escape
  [0xff61, 0x80 | 0x37], // Print
  [0xff63, 0x80 | 0x52], // Insert
  [0xff67, 0x80 | 0x5d], // Menu
  [0xff7f, 0x45], // Num_Lock
  [0xffff, 0x80 | 0x53], // Delete

  // Navigation & arrows
  [0xff50, 0x80 | 0x47], // Home
  [0xff51, 0x80 | 0x4b], // Left
  [0xff52, 0x80 | 0x48], // Up
  [0xff53, 0x80 | 0x4d], // Right
  [0xff54, 0x80 | 0x50], // Down
  [0xff55, 0x80 | 0x49], // Page_Up
  [0xff56, 0x80 | 0x51], // Page_Down
  [0xff57, 0x80 | 0x4f], // End

  // Keypad
  [0xff8d, 0x80 | 0x1c], // KP_Enter
  [0xffaa, 0x37], // KP_Multiply
  [0xffab, 0x4e], // KP_Add
  [0xffad, 0x4a], // KP_Subtract
  [0xffae, 0x53], // KP_Decimal
  [0xffaf, 0x80 | 0x35], // KP_Divide
  [0xffb0, 0x52], // KP_0
  [0xffb1, 0x4f], // KP_1
  [0xffb2, 0x50], // KP_2
  [0xffb3, 0x51], // KP_3
  [0xffb4, 0x4b], // KP_4
  [0xffb5, 0x4c], // KP_5
  [0xffb6, 0x4d], // KP_6
  [0xffb7, 0x47], // KP_7
  [0xffb8, 0x48], // KP_8
  [0xffb9, 0x49], // KP_9

  // Function keys F1..F12
  [0xffbe, 0x3b], // F1
  [0xffbf, 0x3c], // F2
  [0xffc0, 0x3d], // F3
  [0xffc1, 0x3e], // F4
  [0xffc2, 0x3f], // F5
  [0xffc3, 0x40], // F6
  [0xffc4, 0x41], // F7
  [0xffc5, 0x42], // F8
  [0xffc6, 0x43], // F9
  [0xffc7, 0x44], // F10
  [0xffc8, 0x57], // F11
  [0xffc9, 0x58], // F12

  // Modifiers (0xffe1..0xffec & ISO_Level3_Shift)
  [0xffe1, 0x2a], // Shift_L
  [0xffe2, 0x36], // Shift_R
  [0xffe3, 0x1d], // Control_L
  [0xffe4, 0x80 | 0x1d], // Control_R
  [0xffe5, 0x3a], // Caps_Lock
  [0xffe6, 0x3a], // Shift_Lock
  [0xffe7, 0x80 | 0x5b], // Meta_L
  [0xffe8, 0x80 | 0x5c], // Meta_R
  [0xffe9, 0x38], // Alt_L
  [0xffea, 0x80 | 0x38], // Alt_R
  [0xffeb, 0x80 | 0x5b], // Super_L
  [0xffec, 0x80 | 0x5c], // Super_R
  [0xfe03, 0x80 | 0x38], // ISO_Level3_Shift (AltGr)
]);

/**
 * Map a standard DOM `KeyboardEvent.code` string (e.g. `'KeyA'`, `'ControlRight'`, `'ArrowUp'`)
 * to its QEMU/RFB XT scancode, or `null` if unknown.
 */
export function domCodeToRfbScancode(code: string): number | null {
  return DOM_CODE_TO_RFB_SCANCODE.get(code) ?? null;
}

/**
 * Returns `true` only for layout-independent non-character control, navigation, function,
 * and modifier keysyms (`0xff08..0xffff`, `0xfe03`). Character keysyms (`A`, `!`, `@`, etc.)
 * MUST NOT synthesize US-QWERTY scancodes when no physical `KeyboardEvent.code` is present,
 * otherwise mobile soft keyboards and non-US layouts emit wrong characters on QEMU/TigerVNC.
 */
export function isUnambiguousNonCharKeysym(keysym: number): boolean {
  const k = keysym >>> 0;
  return k === 0xfe03 || (k >= 0xff08 && k <= 0xffff);
}

/**
 * Fallback mapping from an X11 keysym (e.g. `0x0061`, `0xff0d`, `0xffe3`, `0xff52`)
 * to its QEMU/RFB XT scancode, or `null` if unmapped.
 */
export function keysymToRfbScancode(keysym: number): number | null {
  // Normalize uppercase ASCII letters A..Z (0x41..0x5a) to lowercase a..z (0x61..0x7a).
  const normalized = keysym >= 0x0041 && keysym <= 0x005a ? keysym + 0x20 : keysym;
  return KEYSYM_TO_RFB_SCANCODE.get(normalized) ?? null;
}

/**
 * Serialize a QEMU Extended Key Event (`-258`) Client-to-Server RFB message (12 bytes):
 * `[255, 0, down(u16 BE: 1|0), keysym(u32 BE), keycode(u32 BE)]`.
 */
export function encodeQemuExtendedKeyEvent(
  keysym: number,
  scancode: number,
  pressed: boolean,
): Uint8Array<ArrayBuffer> {
  const buffer = new ArrayBuffer(12);
  const out = new Uint8Array(buffer);
  const view = new DataView(buffer);

  out[0] = RFB_MSG_QEMU;
  out[1] = RFB_QEMU_SUBMSG_EXTENDED_KEY;
  view.setUint16(2, pressed ? 1 : 0, false);
  view.setUint32(4, keysym >>> 0, false);
  view.setUint32(8, scancode >>> 0, false);

  return out;
}
