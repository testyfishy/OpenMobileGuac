import type { ReactNode } from 'react';
import type { PointerMode } from '../../session/pointer/PointerModel.ts';
import {
  IconBack,
  IconClipboard,
  IconCombo,
  IconFolder,
  IconInfo,
  IconKeyboard,
  IconKeySets,
  IconKeys,
  IconMic,
  IconMultiTouch,
  IconPaste,
  IconPower,
  IconShield,
  IconSliders,
  IconTouch,
  IconTrackpad,
  IconView,
  IconVolume,
  IconEye,
  IconZoomIn,
  IconZoomOut,
  IconZoomReset,
} from './icons.tsx';
import { sessionStrings } from './sessionStrings.ts';
import type { ToolbarAction } from './toolbarItems.ts';

export type SessionActionId = ToolbarAction | 'dictate';

/** One session action as the toolbar, the More sheet and the toolbar editor show it. */
export interface SessionAction {
  readonly id: SessionActionId;
  readonly icon: ReactNode;
  /** Short label under the toolbar icon. */
  readonly label: string;
  /** Accessible name (and the name in the More sheet / editor). */
  readonly name: string;
  /** On/off state (keyboard up, extra keys shown, trackpad mode, muted). */
  readonly pressed?: boolean;
  /** Live active indicator (e.g. voice dictation actively listening). */
  readonly live?: boolean;
  /** Not offered for this connection (e.g. Ctrl+Alt+Del in a terminal). */
  readonly available: boolean;
  readonly badge?: number;
  readonly danger?: boolean;
  /** Opens a sheet (aria-haspopup). */
  readonly opensSheet?: boolean;
  readonly onRun: () => void;
  /** Long press (Paste: type the clipboard instead). */
  readonly onLongPress?: () => void;
}

export interface SessionActionContext {
  readonly pointerMode: PointerMode;
  readonly keyboardActive: boolean;
  readonly keyBarVisible: boolean;
  /** v3.0: Live dictation deck open or actively listening. */
  readonly dictationOpen?: boolean;
  readonly dictationListening?: boolean;
  readonly dictationAvailable?: boolean;
  readonly audioMuted: boolean;
  /** AUD-2: "Send microphone" is on (`micLive`: audio is actually being sent). */
  readonly micOn?: boolean;
  readonly micLive?: boolean;
  /** This WebView can capture audio at all. */
  readonly micAvailable?: boolean;
  readonly viewOnly: boolean;
  readonly showCtrlAltDel: boolean;
  readonly canMinimize: boolean;
  readonly pasteHint: string;
  /** Holding Paste types the clipboard instead (`pasteLongPress`); default on. */
  readonly pasteLongPress?: boolean;
  readonly runningTransfers: number;
  /** Currently active top-level menu root (for pressed-state highlight on menu-opening buttons). */
  readonly activeMenu?: string | null;
  readonly onTogglePointerMode: () => void;
  readonly onToggleKeyboard: () => void;
  readonly onToggleKeyBar: () => void;
  readonly onToggleDictation?: () => void;
  readonly onPaste: () => void;
  readonly onTypeClipboard: () => void;
  readonly onView: () => void;
  readonly onZoomReset: () => void;
  readonly onZoom: (factor: number) => void;
  readonly onCombos: () => void;
  /** KEY-9: open the key set switcher. */
  readonly onKeySets: () => void;
  readonly onCtrlAltDel: () => void;
  readonly onClipboard: () => void;
  readonly onFiles: () => void;
  readonly onToggleAudio: () => void;
  readonly onToggleMic?: () => void;
  readonly onToggleViewOnly: () => void;
  readonly onOptions: () => void;
  readonly onInfo: () => void;
  readonly onMinimize: () => void;
  readonly onDisconnect: () => void;
}

export type SessionActions = Readonly<Record<SessionActionId, SessionAction>>;

/** Navigation stack for session sheets/menus (`trail[0]` is the root menu that opened a sub-sheet). */
export interface MenuNavState<M extends string> {
  readonly menu: M | null;
  readonly trail: readonly M[];
}

/**
 * Unified toggle-to-close transition for top-level menu buttons:
 * - While a non-dismissible modal prompt is open (`blocked`), leave menu state untouched.
 * - If `target` is currently open or is the root of the active sub-sheet trail, close the menu.
 * - Otherwise switch directly to `{ menu: target, trail: [] }`.
 */
export function toggleMenuNav<M extends string>(
  nav: MenuNavState<M>,
  target: M,
  blocked = false,
): MenuNavState<M> {
  if (blocked) return nav;
  if (nav.menu === target || nav.trail[0] === target) {
    return { menu: null, trail: [] };
  }
  return { menu: target, trail: [] };
}

/** Whether `target` is the currently open sheet or the root menu that opened the current sub-sheet. */
export function isMenuNavActive<M extends string>(nav: MenuNavState<M>, target: M): boolean {
  return nav.menu === target || nav.trail[0] === target;
}

/** Root top-level menu for the active navigation stack (`trail[0] ?? menu`). */
export function activeMenuRootOf<M extends string>(nav: MenuNavState<M>): M | null {
  return nav.trail[0] ?? nav.menu;
}

/** Toolbar action ids already pinned on the iPhone Duo AMOLED system rail (omitted from bottom bar). */
export const DUO_RAIL_DEDUPED_IDS: ReadonlySet<string> = new Set(['view']);

/** Every action with its current state, keyed by id. */
export function buildSessionActions(c: SessionActionContext): SessionActions {
  const t = sessionStrings.toolbar;
  const short = t.short;
  const names = t.names;
  const trackpad = c.pointerMode === 'trackpad';
  const touch = c.pointerMode === 'touch';
  const modeLabel = trackpad
    ? sessionStrings.common.trackpad
    : touch
      ? t.modeMultiTouch
      : t.modeTouch;
  const a = (
    id: SessionActionId,
    icon: ReactNode,
    onRun: () => void,
    extra: Partial<SessionAction> = {},
  ): SessionAction => ({
    id,
    icon,
    label: short[id],
    name: names[id],
    available: true,
    onRun,
    ...extra,
  });
  return {
    pointer: a(
      'pointer',
      trackpad ? <IconTrackpad /> : touch ? <IconMultiTouch /> : <IconTouch />,
      c.onTogglePointerMode,
      {
        label: modeLabel,
        name: t.pointer(modeLabel),
        pressed: trackpad || touch,
      },
    ),
    keyboard: a('keyboard', <IconKeyboard />, c.onToggleKeyboard, {
      name: c.keyboardActive ? t.hideKeyboard : t.showKeyboard,
      pressed: c.keyboardActive,
    }),
    'extra-keys': a('extra-keys', <IconKeys />, c.onToggleKeyBar, {
      name: c.keyBarVisible ? t.extraKeysOn : t.extraKeysOff,
      pressed: c.keyBarVisible,
    }),
    dictate: a('dictate', <IconMic off={false} />, c.onToggleDictation ?? (() => undefined), {
      name: c.dictationListening ? t.dictateStop : c.dictationOpen ? t.dictateClose : t.dictateOpen,
      pressed: c.dictationOpen === true || c.dictationListening === true,
      live: c.dictationListening === true,
      available: c.dictationAvailable !== false,
    }),
    paste: a(
      'paste',
      <IconPaste />,
      c.onPaste,
      c.pasteLongPress === false
        ? { name: c.pasteHint }
        : { name: t.pasteLongPress(c.pasteHint), onLongPress: c.onTypeClipboard },
    ),
    view: a('view', <IconView />, c.onView, {
      name: t.viewLabel,
      opensSheet: true,
      pressed: c.activeMenu === 'view',
    }),
    'zoom-reset': a('zoom-reset', <IconZoomReset />, c.onZoomReset),
    'zoom-in': a('zoom-in', <IconZoomIn />, () => c.onZoom(1.25)),
    'zoom-out': a('zoom-out', <IconZoomOut />, () => c.onZoom(0.8)),
    combos: a('combos', <IconCombo />, c.onCombos, {
      opensSheet: true,
      pressed: c.activeMenu === 'combos',
    }),
    'key-sets': a('key-sets', <IconKeySets />, c.onKeySets, {
      opensSheet: true,
      pressed: c.activeMenu === 'keypicker' || c.activeMenu === 'keysets',
    }),
    'ctrl-alt-del': a('ctrl-alt-del', <IconShield />, c.onCtrlAltDel, {
      available: c.showCtrlAltDel,
    }),
    'type-clipboard': a('type-clipboard', <IconPaste />, c.onTypeClipboard),
    clipboard: a('clipboard', <IconClipboard />, c.onClipboard, {
      opensSheet: true,
      pressed: c.activeMenu === 'clipboard',
    }),
    files: a('files', <IconFolder />, c.onFiles, {
      opensSheet: true,
      pressed: c.activeMenu === 'files',
      ...(c.runningTransfers > 0 ? { badge: c.runningTransfers } : {}),
    }),
    sound: a('sound', <IconVolume muted={c.audioMuted} />, c.onToggleAudio, {
      label: c.audioMuted ? sessionStrings.toasts.soundOff : short.sound,
      name: c.audioMuted ? t.soundOff : t.soundOn,
      pressed: c.audioMuted,
    }),
    mic: a('mic', <IconMic off={!c.micOn} />, c.onToggleMic ?? (() => undefined), {
      name: c.micOn ? sessionStrings.mic.stop : sessionStrings.mic.send,
      pressed: c.micOn === true,
      available: c.micAvailable === true && c.onToggleMic !== undefined,
    }),
    'view-only': a('view-only', <IconEye off={false} />, c.onToggleViewOnly, {
      pressed: c.viewOnly,
    }),
    options: a('options', <IconSliders />, c.onOptions, {
      opensSheet: true,
      pressed: c.activeMenu === 'input',
    }),
    info: a('info', <IconInfo />, c.onInfo, {
      opensSheet: true,
      pressed: c.activeMenu === 'info',
    }),
    back: a('back', <IconBack />, c.onMinimize, { available: c.canMinimize }),
    disconnect: a('disconnect', <IconPower />, c.onDisconnect, { danger: true }),
  };
}
