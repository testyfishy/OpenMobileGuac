/**
 * Key bar layout helpers for the UI (KEY-7, KEY-9): labels and the token picker. The token
 * grammar and the pure edits live in `session/keys/KeyLayout.ts`; key sets in
 * `session/keys/KeySets.ts`.
 *
 * `null` (the legacy `keyBarLayout` setting) means "no per-connection layout".
 */

import type { SavedCombo } from '../../session/keys/ComboLibrary.ts';
import {
  COMBO_PREFIX,
  STICKY_TOKENS,
  editRows,
  normalizeRows,
  parseToken,
  savedToken,
  type KeyLayoutRows,
  type KeyRowsEdit,
} from '../../session/keys/KeyLayout.ts';
import { COMBO_PRESETS, KEY_NAMES, formatCombo } from '../../session/keys/KeyModel.ts';
import { BUILTIN_KEY_SETS, GENERAL_SET_ID } from '../../session/keys/KeySets.ts';
import { sessionStrings } from './sessionStrings.ts';

export {
  MAX_ROWS,
  MAX_KEYS_PER_ROW,
  STICKY_TOKENS,
  comboToken,
  parseToken,
  textToken,
  visibleRows,
  type KeyToken,
} from '../../session/keys/KeyLayout.ts';

export type KeyBarLayout = KeyLayoutRows;
export type KeyBarEdit = KeyRowsEdit | { readonly type: 'reset' };

/** The General set's rows (what the key bar showed before key sets). */
export const DEFAULT_KEY_BAR_LAYOUT: KeyBarLayout =
  BUILTIN_KEY_SETS.find((s) => s.id === GENERAL_SET_ID)?.rows ?? BUILTIN_KEY_SETS[0]?.rows ?? [];

const LABELS: Readonly<Record<string, string>> = {
  Super: 'Win',
  PageUp: 'PgUp',
  PageDown: 'PgDn',
  Delete: 'Del',
  Insert: 'Ins',
  Backspace: '⌫',
  Enter: '⏎',
  Left: '←',
  Up: '↑',
  Down: '↓',
  Right: '→',
  PrintScreen: 'PrtSc',
  ScrollLock: 'ScrLk',
  CapsLock: 'Caps',
  NumLock: 'Num',
  Space: 'Space',
  Plus: '+',
  Comma: ',',
};

/** Label of a combo key name (`Super` → `Win`, `Comma` → `,`). */
export function keyCapLabel(name: string): string {
  return LABELS[name] ?? name;
}

/** Key caps in a canonical combo text: `Super+D` → `Win+D`. */
export function comboTextLabel(text: string): string {
  return text
    .split(', ')
    .map((step) => step.split('+').map(keyCapLabel).join('+'))
    .join(', ');
}

function shortText(text: string): string {
  const chars = [...text.replace(/\n/g, '⏎')];
  return chars.length > 12 ? `${chars.slice(0, 11).join('')}…` : chars.join('');
}

/** Short visible label for a token. `combos` resolves saved-combo keys. */
export function tokenLabel(token: string, combos: readonly SavedCombo[] = []): string {
  const t = parseToken(token);
  if (!t) return token;
  if (t.kind === 'combo') return comboTextLabel(t.text);
  if (t.kind === 'fn') return 'Fn';
  if (t.kind === 'text') return shortText(t.text);
  if (t.kind === 'saved') return combos.find((c) => c.id === t.id)?.name ?? '?';
  const name = t.kind === 'modifier' ? t.mod : t.name;
  return keyCapLabel(name);
}

/** Accessible name for a token (words for symbol caps such as arrows). */
export function tokenSpokenLabel(token: string, combos: readonly SavedCombo[] = []): string {
  const t = parseToken(token);
  if (!t) return token;
  const s = sessionStrings.keyBar;
  if (t.kind === 'combo') return s.combo(t.text);
  if (t.kind === 'fn') return s.spoken['Fn'] ?? 'Fn';
  if (t.kind === 'text') return s.typeText(t.text);
  if (t.kind === 'saved') {
    const c = combos.find((x) => x.id === t.id);
    return c ? s.combo(c.name) : s.missingCombo;
  }
  const name = t.kind === 'modifier' ? t.mod : t.name;
  return s.spoken[name] ?? name;
}

/**
 * The keys of a side column (landscape phones), as groups shown top to bottom with a divider
 * between them. One column of fixed width, so showing the F keys never widens it (which would
 * refit the desktop): a set whose first row has Fn shows that row, and with Fn on the other
 * rows are inserted right after the Fn key, under the finger. Other sets list their rows in
 * order.
 */
export function columnGroups(layout: KeyBarLayout, fnOn: boolean): string[][] {
  const [first, ...rest] = layout;
  if (!first) return [];
  const fn = first.indexOf('Fn');
  if (fn < 0) return layout.map((r) => [...r]).filter((r) => r.length > 0);
  if (!fnOn) return [[...first]];
  return [first.slice(0, fn + 1), ...rest.map((r) => [...r]), first.slice(fn + 1)].filter(
    (r) => r.length > 0,
  );
}

/**
 * Short action sublabels shown beneath key caps on tablet side rails so primary shortcuts
 * (`Ctrl+C`, `Ctrl+V`, `Ctrl+X`, `⏎`, `⌫`) are effortless to spot with peripheral vision.
 */
const RAIL_HINTS: Readonly<Record<string, string>> = {
  'combo:Ctrl+C': 'Copy',
  'combo:Ctrl+V': 'Paste',
  'combo:Ctrl+X': 'Cut',
  'combo:Ctrl+Z': 'Undo',
  'combo:Ctrl+Y': 'Redo',
  'combo:Ctrl+A': 'All',
  'combo:Ctrl+S': 'Save',
  'combo:Ctrl+F': 'Find',
  'combo:Super+C': 'Copy',
  'combo:Super+V': 'Paste',
  'combo:Super+X': 'Cut',
  'combo:Super+Z': 'Undo',
  'combo:Alt+Tab': 'Switch',
  'combo:Super+Tab': 'Switch',
  Enter: 'Enter',
  Backspace: 'Back',
  Delete: 'Del',
};

/** Optional short sublabel for a token on a tablet side rail. */
export function tokenRailHint(token: string): string | undefined {
  return RAIL_HINTS[token];
}

/** Named keys routed to the left (modifier / navigation / system) rail on landscape tablets. */
const LEFT_RAIL_KEYS = new Set([
  'Tab',
  'Esc',
  'CapsLock',
  'NumLock',
  'ScrollLock',
  'PrintScreen',
  'Pause',
]);

/** System / window-switching combos routed to the left rail on landscape tablets. */
const LEFT_RAIL_COMBOS = new Set([
  'Alt+Tab',
  'Super+Tab',
  'Super+D',
  'Super+E',
  'Super+R',
  'Super+L',
  'Super+Space',
  'Ctrl+Alt+Delete',
  'Ctrl+Shift+Esc',
  'Alt+F4',
]);

function isLeftRailToken(token: string): boolean {
  const parsed = parseToken(token);
  if (!parsed) return false;
  if (parsed.kind === 'modifier' || parsed.kind === 'fn') return true;
  if (parsed.kind === 'key') return LEFT_RAIL_KEYS.has(parsed.name);
  if (parsed.kind === 'combo') return LEFT_RAIL_COMBOS.has(parsed.text);
  return false;
}

/**
 * Canonical placement order for the tablet deck's modifier/system row so `Esc`, `Tab`, `Ctrl`,
 * `Alt`, `Shift`, `Win` stay in the exact same positions across every key set (Essentials,
 * General, Windows, Terminal, macOS, Editing, Function), with extra system combos next and
 * `Fn` always anchored at the end.
 */
const CANONICAL_DECK_MOD_RANK: Readonly<Record<string, number>> = {
  Esc: 0,
  Tab: 1,
  Ctrl: 2,
  Alt: 3,
  Shift: 4,
  Super: 5,
  AltGr: 6,
  Fn: 999,
};

function canonicalizeDeckModifiers(tokens: readonly string[]): string[] {
  return tokens
    .map((token, index) => ({
      token,
      index,
      rank: CANONICAL_DECK_MOD_RANK[token] ?? 500,
    }))
    .sort((a, b) => (a.rank !== b.rank ? a.rank - b.rank : a.index - b.index))
    .map((entry) => entry.token);
}

export interface TabletRailSplit {
  /** Secondary (modifier/system) deck rows: canonical Esc, Tab, Ctrl, Alt, Shift, Win, extras, Fn. */
  readonly left: string[][];
  /** Primary (action) deck rows: Ctrl+C/V/X, Enter, Backspace, arrows/nav, text/saved combos. */
  readonly right: string[][];
}

/**
 * Partition a key set into primary action rows (`right`) and canonical modifier/system rows
 * (`left`) for the landscape tablet bottom deck (iPad 11"/13"). Modifiers always follow the
 * same canonical order across every key set so muscle memory never shifts when switching sets;
 * when `Fn` is active, F-key rows appear cleanly below the modifier row.
 */
export function splitTabletRails(layout: KeyBarLayout, fnOn: boolean): TabletRailSplit {
  const [first, ...rest] = layout;
  if (!first) return { left: [], right: [] };
  const left: string[][] = [];
  const right: string[][] = [];
  const pushPartitioned = (tokens: readonly string[]) => {
    const l: string[] = [];
    const r: string[] = [];
    for (const token of tokens) {
      if (isLeftRailToken(token)) l.push(token);
      else r.push(token);
    }
    if (l.length > 0) left.push(canonicalizeDeckModifiers(l));
    if (r.length > 0) right.push(r);
  };
  const fn = first.indexOf('Fn');
  if (fn < 0) {
    for (const row of layout) pushPartitioned(row);
    return { left, right };
  }
  if (!fnOn) {
    pushPartitioned(first);
    return { left, right };
  }
  pushPartitioned(first.slice(0, fn + 1));
  for (const row of rest) {
    if (row.length > 0) left.push([...row]);
  }
  pushPartitioned(first.slice(fn + 1));
  return { left, right };
}

/** Normalise a stored legacy layout. Returns null for "none". */
export function normalizeKeyBarLayout(raw: unknown): string[][] | null {
  return normalizeRows(raw);
}

/** The layout to render (legacy helper: null → General). */
export function resolveKeyBarLayout(layout: KeyBarLayout | null | undefined): KeyBarLayout {
  return layout && layout.length > 0 ? layout : DEFAULT_KEY_BAR_LAYOUT;
}

/** Apply an edit (legacy helper). `reset` → null. */
export function editKeyBarLayout(
  layout: KeyBarLayout | null | undefined,
  edit: KeyBarEdit,
): string[][] | null {
  if (edit.type === 'reset') return null;
  return editRows(resolveKeyBarLayout(layout), edit);
}

/**
 * Everything the user can add from the picker: sticky modifiers, Fn, named keys, preset
 * combos, saved combos (as `saved:` keys) and legacy text combos.
 */
export function availableTokens(
  legacyCombos: readonly string[] = [],
  saved: readonly SavedCombo[] = [],
): string[] {
  const out: string[] = [...STICKY_TOKENS, 'Fn'];
  for (const name of KEY_NAMES) if (!out.includes(name)) out.push(name);
  for (const p of COMBO_PRESETS) {
    const t = `${COMBO_PREFIX}${formatCombo(p.combo)}`;
    if (!out.includes(t)) out.push(t);
  }
  for (const c of saved) {
    const t = savedToken(c.id);
    if (t !== null && !out.includes(t)) out.push(t);
  }
  for (const c of legacyCombos) {
    const p = parseToken(`${COMBO_PREFIX}${c}`);
    const t = p?.kind === 'combo' ? `${COMBO_PREFIX}${p.text}` : null;
    if (t !== null && !out.includes(t)) out.push(t);
  }
  return out;
}
