import {
  useCallback,
  useEffect,
  useMemo,
  useReducer,
  useRef,
  useState,
  useSyncExternalStore,
  type CSSProperties,
  type JSX,
} from 'react';
import type { TunnelLike } from '../../core/transport/TunnelLike.ts';
import {
  EMPTY_CLIPBOARD_HISTORY,
  reduceClipboard,
} from '../../session/clipboard/ClipboardHistory.ts';
import { isFinished } from '../../session/transfer/TransferModel.ts';
import type { ComboStep } from '../../session/keys/ComboLibrary.ts';
import { parseCombo } from '../../session/keys/KeyModel.ts';
import {
  DEFAULT_KEY_LIBRARY,
  LEGACY_SET_ID,
  legacySet,
  newComboId,
  reduceKeyLibrary,
  resolveActiveKeySet,
  stepSet,
  switchableSets,
  type KeyLibrary,
  type KeyLibraryAction,
} from '../../session/keys/KeySets.ts';
import type { PointerMode } from '../../session/pointer/PointerModel.ts';
import { ClipboardSheet } from './ClipboardSheet.tsx';
import { ComboMenu } from './ComboMenu.tsx';
import { CredentialSheet } from './CredentialSheet.tsx';
import {
  DictationController,
  toggleBottomDeck,
  type BottomKeyBarMode,
} from './DictationController.ts';
import { DictationDeck } from './DictationDeck.tsx';
import type { RememberPolicy } from '../../session/credentials/rememberedParams.ts';
import { FilesSheet } from './FilesSheet.tsx';
import { ChromeButton } from './ChromeButton.tsx';
import {
  CursorArrow,
  IconBack,
  IconEye,
  IconMenu,
  IconMic,
  IconPower,
  IconView,
  IconViewers,
} from './icons.tsx';
import { InfoSheet } from './InfoSheet.tsx';
import { InputMenu } from './InputMenu.tsx';
import { KeyBar } from './KeyBar.tsx';
import { IncomingFileSheet } from './IncomingFileSheet.tsx';
import { KeySetManager, KeySetPicker, type SaveTextFile } from './KeySetManager.tsx';
import { microphoneAvailable, primeAudioInput } from './microphone.ts';
import type { StreamRequest } from './fileSave.ts';
import { keySetName, keySetNameIn } from './keySetNames.ts';
import { MoreSheet, type TerminalControls } from './MoreSheet.tsx';
import { sendAndPaste, shouldPasteAfterSend } from './sendPaste.ts';
import { ShareSheet, type SessionSharing } from './ShareSheet.tsx';
import { SheetBackContext, SheetSwipeContext } from './sheetBack.ts';
import { nextColorScheme, parseFontSize, stepFontSize } from '../../session/terminalFont.ts';
import {
  acquireNoKeyboardResize,
  enterImmersive,
  keepScreenAwake,
  nativeHideKeyboard,
  nativeShowKeyboard,
  onFoldChange,
  onForeground,
  onNativeDuoScreenChange,
  onNativeKeyboard,
  playHaptic,
  readDeviceClipboard,
  readFold,
  readNativeDuoScreen,
  writeDeviceClipboard,
  type FoldInfo,
  type KeepAwakeState,
} from './platform.ts';
import {
  SessionController,
  connectSettingsKey,
  type CredentialMemory,
  type SessionLogLevel,
} from './SessionController.ts';
import { sessionStrings } from './sessionStrings.ts';
import {
  DUO_RAIL_DEDUPED_IDS,
  activeMenuRootOf,
  isMenuNavActive,
  toggleMenuNav,
  type MenuNavState,
  type SessionActionContext,
} from './sessionActions.tsx';
import { normalizeSessionSettings, type SessionSettings } from './settings.ts';
import { isSignInFailure } from './status.ts';
import { TextInputBar } from './TextInputBar.tsx';
import { pipAvailable } from './pipFeed.ts';
import { StatusOverlay } from './StatusOverlay.tsx';
import { Toolbar } from './Toolbar.tsx';
import { ToolbarEditor } from './ToolbarEditor.tsx';
import {
  NO_EDGES,
  addEdges,
  columnReserve,
  dockReserve,
  effectiveToolbarStyle,
  keyBarPlacement,
  landscapeSide,
  tabletRailsActive,
  type CutoutSide,
  type Edges,
} from './toolbarItems.ts';
import { splitTabletRails } from './keyBarLayout.ts';
import { ViewMenu } from './ViewMenu.tsx';
import {
  classifyFormFactor,
  cutoutFrom,
  duoPostureOf,
  duoSystemRailSide,
  isMultiWindow,
  readWindowShape,
  sameFold,
  sameShape,
  shapeOf,
  splitLayoutFor,
  type DuoScreenKind,
  type WindowShape,
} from './deviceShape.ts';
import './SessionScreen.css';

export interface SessionLogEntry {
  readonly level: SessionLogLevel;
  readonly message: string;
}

export interface SessionScreenProps {
  /** Connection name. */
  title: string;
  /** 'rdp' | 'vnc' | 'ssh' | ... */
  protocol?: string;
  /** A fresh tunnel for each (re)connect attempt. */
  createTunnel: () => TunnelLike;
  /** Passed to client.connect(). */
  buildConnectData: (size: {
    width: number;
    height: number;
    dpi: number;
    /** false: request no audio (Quality low / Audio off). */
    audio?: boolean;
    /** true: omit slow software WebP so guacd uses fast SIMD JPEG + PNG. */
    fastCodecs?: boolean;
  }) => string;
  /** Holds a (re)connect while it returns a promise (the app lock). */
  connectGate?: () => Promise<void> | null;
  settings: SessionSettings;
  /** Persist per connection. */
  onSettingsChange: (patch: Partial<SessionSettings>) => void;
  /** User disconnected / closed. */
  onExit: () => void;
  isDemo?: boolean;
  /**
   * Shown (default true). False: stay connected, but ignore all input, release held keys
   * and buttons, drop the wake lock, pause loops and audio, and render no chrome.
   */
  active?: boolean;
  /** A small JPEG (≤ 320 px wide) of the remote screen: after connect, ≤ every 30 s, on hide/exit. */
  onThumbnail?: (dataUrl: string) => void;
  /** Lifecycle log (no secrets, clipboard contents or typed text). */
  onLog?: (entry: SessionLogEntry) => void;
  /** Back to the connection list, keeping the session open (shown in the More sheet). */
  onMinimize?: () => void;
  /**
   * The tunnel refused the Guacamole sign-in (`isSignInFailure`: an expired or revoked
   * token, typically on a reconnect after the connection dropped). Called once per ended
   * connection; the shell can sign in again and remount the session with a fresh tunnel.
   */
  onSignInExpired?: () => void;
  /**
   * Settings this connection stores itself (overriding the app / server defaults). Shown in
   * Session options with "Use app default".
   */
  overriddenKeys?: readonly string[];
  /** Forget the connection's own value for these keys (back to the app / server default). */
  onUseDefault?: (keys: string[]) => void;
  /**
   * KEY-9: the app's key library (key sets, saved combos, protocol defaults). Edits made in
   * the session go to `onKeyLibraryChange` (app-wide, not per connection). Without these
   * props the screen keeps a library of its own in memory (dev harness).
   */
  keyLibrary?: KeyLibrary;
  onKeyLibraryChange?: (next: KeyLibrary) => void;
  /** Save a text file for the user (key set export); default: a browser download. */
  saveTextFile?: SaveTextFile;
  /** Session info "Edit this connection" (only when the user may edit it). */
  onEditConnection?: () => void;
  /** More › "All settings for this connection" (Settings for it; the session stays open). */
  onConnectionSettings?: () => void;
  /**
   * Changes when the host's stored settings were edited elsewhere (Settings): the in-session
   * overlay is dropped so `settings` is followed again.
   */
  settingsRevision?: number;
  /** A note to show until dismissed ("Saved for this connection …"). */
  notice?: string;
  onDismissNotice?: () => void;
  /** "Share this session" (sharing profiles); absent for the demo. */
  sharing?: SessionSharing;
  /**
   * Someone else's session: joined from the admin's active sessions, or opened from a share
   * link. The view is never followed with a resize (it would resize the owner's desktop).
   */
  sharedViewer?: boolean;
  /**
   * FIL-1: the stream download request for a stream of this tunnel (native: received files
   * are fetched from it straight to disk, as the web client does). Absent: in band.
   */
  streamDownload?: (
    tunnelUuid: string,
    streamIndex: number,
    filename: string,
  ) => StreamRequest | null;
  /**
   * SRV-11: remembered answers to the remote computer's sign-in prompt, bound to this
   * connection, with the "Remember connection passwords" setting for the prompt's Remember
   * box. Absent: always ask, and the prompt offers no Remember box (Demo, joined sessions).
   */
  credentialMemory?: CredentialMemory & { readonly policy: RememberPolicy };
  /** Multi-session canvas hibernation registration hook (returns unsubscribe). */
  onRegisterHibernation?: (hooks: {
    readonly isLive: () => boolean;
    readonly hasActiveTransfer: () => boolean;
    readonly hasActivePip: () => boolean;
    readonly hasActiveAudio: () => boolean;
    readonly hibernate: () => string | null;
    readonly restore: () => void;
  }) => () => void;
}

/**
 * The time for a clipboard history entry. Only called from event handlers and promise
 * callbacks; a function of its own because the purity lint cannot tell that `sendToRemote`,
 * handed to `sendAndPaste`, never runs during render.
 */
const clockNow = (): number => Date.now();

/** Longest clipboard text typed as keystrokes (each character is two key events). */
const MAX_TYPED_CHARS = 4000;
const TOOLBAR_AUTOHIDE_MS = 5000;
/** Protocols rendered by guacd's terminal emulator. */
const TERMINAL_PROTOCOLS = new Set(['ssh', 'telnet', 'kubernetes']);
/** Bottom breather above the key deck divider on iPhone Duo inner-landscape (matches `.omg-safe-probe`). */
const DUO_INNER_LANDSCAPE_BOTTOM_BREATHER_PX = 6;

type MenuId =
  | 'view'
  | 'combos'
  | 'keysets'
  | 'keypicker'
  | 'input'
  | 'keybar'
  | 'toolbar'
  | 'more'
  | 'files'
  | 'clipboard'
  | 'info'
  | 'share';

type Menu = MenuId | null;

/**
 * The window size now. The window, not `screen.*`: on a foldable the app moves between the
 * cover and the inner screen without restarting, and Split View or a narrow window counts as
 * portrait / phone-sized (see deviceShape.ts).
 */
function readWindowSize(): { width: number; height: number } {
  if (typeof window === 'undefined') return { width: 0, height: 0 };
  return { width: window.innerWidth, height: window.innerHeight };
}

function readOrientation(): 'landscape' | 'portrait' | undefined {
  const type = typeof screen !== 'undefined' ? screen.orientation?.type : undefined;
  if (!type) return undefined;
  return type.startsWith('landscape') ? 'landscape' : 'portrait';
}

function readSideInsets(probe: HTMLElement | null): { left: number; right: number } | null {
  if (typeof window === 'undefined' || !probe) return null;
  const cs = getComputedStyle(probe);
  const px = (v: string) => (Number.isFinite(parseFloat(v)) ? parseFloat(v) : 0);
  return { left: px(cs.paddingLeft), right: px(cs.paddingRight) };
}

function readCutout(probe: HTMLElement | null): CutoutSide {
  if (typeof window === 'undefined') return 'unknown';
  return cutoutFrom((window as { orientation?: unknown }).orientation, readSideInsets(probe));
}

function sameEdges(a: Edges, b: Edges): boolean {
  return a.top === b.top && a.right === b.right && a.bottom === b.bottom && a.left === b.left;
}

/** Default split: the display gets this share of the height. */
const SPLIT_DISPLAY_SHARE = 0.58;

export function SessionScreen(props: SessionScreenProps): JSX.Element {
  const { title, onExit, isDemo, protocol, onMinimize } = props;
  // Read at render time: the table follows the app language (see sessionStrings.ts).
  const t = sessionStrings;
  const active = props.active !== false;
  const proto = (protocol ?? '').toLowerCase();
  const terminal = TERMINAL_PROTOCOLS.has(proto);
  // Ctrl+Alt+Del makes sense for graphical desktops (unknown protocol: offer it).
  const showCtrlAltDel = !terminal;
  // In-session overlay: the shell may not persist (yet) every field this screen offers,
  // so changes apply here at once and are also reported to the host.
  const [overlay, setOverlay] = useState<Partial<SessionSettings>>({});
  // Settings edited elsewhere (a new revision): follow the host's values again.
  const [overlayRevision, setOverlayRevision] = useState(props.settingsRevision);
  if (overlayRevision !== props.settingsRevision) {
    setOverlayRevision(props.settingsRevision);
    setOverlay({});
  }
  const settings = useMemo(
    () => normalizeSessionSettings({ ...props.settings, ...overlay }),
    [props.settings, overlay],
  );
  const hostChange = props.onSettingsChange;
  const onSettingsChange = useCallback(
    (patch: Partial<SessionSettings>) => {
      setOverlay((o) => ({ ...o, ...patch }));
      hostChange(patch);
    },
    [hostChange],
  );
  const latestSettings = useRef(settings);
  useEffect(() => {
    latestSettings.current = settings;
  });
  const settingsChangeRef = useRef(onSettingsChange);
  useEffect(() => {
    settingsChangeRef.current = onSettingsChange;
  });
  const hostUseDefault = props.onUseDefault;
  const useDefault = useCallback(
    (keys: string[]) => {
      setOverlay((o) => {
        const drop = new Set(keys);
        return Object.fromEntries(
          Object.entries(o).filter(([k]) => !drop.has(k)),
        ) as Partial<SessionSettings>;
      });
      hostUseDefault?.(keys);
    },
    [hostUseDefault],
  );
  // Not a hook (only named like one): an alias to call it from handlers.
  const followDefaults = useDefault;
  const overridden = useMemo(
    () => new Set<string>([...(props.overriddenKeys ?? [])]),
    [props.overriddenKeys],
  );
  const latest = useRef(props);
  useEffect(() => {
    latest.current = props;
  });

  const [toast, setToast] = useState<{ id: number; text: string } | null>(null);
  const showToast = (text: string) => setToast({ id: clockNow(), text });

  // CLP-5: this session's clipboard texts, memory only.
  const [clipHistory, clipDispatch] = useReducer(reduceClipboard, EMPTY_CLIPBOARD_HISTORY);

  const [controller] = useState(() => new SessionController(settings));
  const snap = useSyncExternalStore(controller.subscribe, controller.getSnapshot);
  const transferSnap = useSyncExternalStore(
    controller.transfers.subscribe,
    controller.transfers.getSnapshot,
  );
  const runningTransfers = transferSnap.transfers.filter((t) => !isFinished(t)).length;

  const terminalRef = useRef(terminal);
  useEffect(() => {
    terminalRef.current = terminal;
  }, [terminal]);

  const [dictation] = useState(
    () =>
      new DictationController({
        engineChoice: settings.dictationEngine,
        commitMode: settings.dictationCommitMode,
        deliveryMode: settings.dictationDelivery,
        autoEnter: settings.dictationAutoEnter,
      }),
  );
  const dictSnap = useSyncExternalStore(dictation.subscribe, dictation.getSnapshot);

  useEffect(() => {
    dictation.setHost({
      isConnected: () => controller.isConnected(),
      isViewOnly: () => latestSettings.current.viewOnly,
      isTerminal: () => terminalRef.current,
      sendClipboard: (text) => controller.sendClipboard(text),
      pressShortcut: (combo) => {
        const c = parseCombo(combo);
        if (c.ok) controller.runCombo(c.combo);
      },
      typeText: (text) => controller.typeText(text),
      pressEnter: () => controller.pressKey('Enter'),
      onClipboardSent: (text) =>
        clipDispatch({ type: 'add', text, direction: 'to-remote', at: Date.now() }),
      onNotify: (text) => setToast({ id: Date.now(), text }),
    });
  }, [dictation, controller]);

  useEffect(() => {
    void dictation.refreshStatus();
    return () => dictation.dispose();
  }, [dictation]);

  useEffect(() => {
    dictation.setEngine(settings.dictationEngine);
    dictation.setCommitMode(settings.dictationCommitMode);
    dictation.setDeliveryMode(settings.dictationDelivery);
    dictation.setAutoEnter(settings.dictationAutoEnter);
  }, [
    dictation,
    settings.dictationEngine,
    settings.dictationCommitMode,
    settings.dictationDelivery,
    settings.dictationAutoEnter,
  ]);

  const rootRef = useRef<HTMLDivElement>(null);
  const stageRef = useRef<HTMLDivElement>(null);
  const displayRef = useRef<HTMLDivElement>(null);
  const crispCanvasRef = useRef<HTMLCanvasElement>(null);
  const gestureRef = useRef<HTMLDivElement>(null);
  const cursorRef = useRef<HTMLDivElement>(null);
  const loupeRef = useRef<HTMLCanvasElement>(null);
  const tapRingRef = useRef<HTMLDivElement>(null);
  const fieldRef = useRef<HTMLTextAreaElement>(null);
  const probeRef = useRef<HTMLDivElement>(null);
  const chromeRef = useRef<HTMLDivElement>(null);
  const keyBarRef = useRef<HTMLDivElement>(null);
  const dockRef = useRef<HTMLDivElement>(null);
  const keyColRef = useRef<HTMLDivElement>(null);
  const toolbarRef = useRef<HTMLDivElement>(null);
  const surfaceRef = useRef<HTMLDivElement>(null);
  const rawSafeProbeRef = useRef<HTMLDivElement>(null);
  /** A soft keyboard is open by the native events (any field's, not only the hidden one). */
  const nativeKeyboardRef = useRef(false);

  // ---- Controller lifecycle. Options first (effects run in order), then attach.
  useEffect(() => {
    // Before attach (which connects): the protocol decides terminal-only sizing.
    controller.setProtocol(latest.current.protocol);
    controller.setOptions({
      createTunnel: () => latest.current.createTunnel(),
      buildConnectData: (size) => latest.current.buildConnectData(size),
      connectGate: () => latest.current.connectGate?.() ?? null,
      haptic: playHaptic,
      onRemoteClipboard: (text) => {
        clipDispatch({ type: 'add', text, direction: 'from-remote', at: Date.now() });
        if (!latest.current.settings.clipboardRemoteToDevice) return;
        // A hidden session (behind the app or another session) does not write the device
        // clipboard (AUDIT MUL-1); the text stays in its clipboard history.
        if (latest.current.active === false) return;
        // S5: bound unsolicited remote-to-device OS clipboard writes to 64 KiB.
        if (text.length > 65_536) return;
        void writeDeviceClipboard(text).then((ok) => {
          if (ok) setToast({ id: Date.now(), text: sessionStrings.toasts.remoteClipboardCopied });
        });
      },
      onLog: (entry) => latest.current.onLog?.(entry),
      onThumbnail: (url) => latest.current.onThumbnail?.(url),
      notify: (text) => setToast({ id: Date.now(), text }),
      hideNativeKeyboard: nativeHideKeyboard,
      sharedViewer: latest.current.sharedViewer === true,
      streamDownload: (uuid, index, name) =>
        latest.current.streamDownload?.(uuid, index, name) ?? null,
      credentialMemory: () => latest.current.credentialMemory ?? null,
      // The server refused audio input, access was denied or capture is unavailable: turn
      // "Send microphone" off so it is not retried on every connect.
      onMicrophoneProblem: () => settingsChangeRef.current({ microphone: false }),
    });
  }, [controller]);

  useEffect(() => {
    const els = {
      stage: stageRef.current,
      displayHost: displayRef.current,
      gestureLayer: gestureRef.current,
      cursor: cursorRef.current,
      field: fieldRef.current,
      safeAreaProbe: probeRef.current,
      chromeRoot: chromeRef.current,
    };
    const { stage, displayHost, gestureLayer, cursor, field, safeAreaProbe, chromeRoot } = els;
    if (
      !stage ||
      !displayHost ||
      !gestureLayer ||
      !cursor ||
      !field ||
      !safeAreaProbe ||
      !chromeRoot
    ) {
      return;
    }
    // A docked toolbar's space is known before the first connect, so the remote is asked for
    // (and fitted into) the area that is left.
    const tb = toolbarRef.current;
    const docked = (['dock-top', 'dock-bottom', 'dock-left', 'dock-right'] as const).find((s) =>
      tb?.classList.contains(`omg-toolbar--${s}`),
    );
    if (tb && docked) {
      const initialEl = docked === 'dock-bottom' ? (dockRef.current ?? tb) : tb;
      const r = dockReserve(docked, {
        width: initialEl.offsetWidth,
        height: initialEl.offsetHeight,
      });
      const splitOn = rootRef.current?.dataset['split'] === 'on';
      controller.setReservedInsets(splitOn ? { ...r, bottom: 0 } : r);
    }
    controller.attach({
      stage,
      displayHost,
      crispCanvas: crispCanvasRef.current,
      gestureLayer,
      cursor,
      field,
      safeAreaProbe,
      chromeRoot,
      loupe: loupeRef.current,
      tapRing: tapRingRef.current,
    });
    const unregHibernation = latest.current.onRegisterHibernation?.({
      isLive: () => controller.isConnected(),
      hasActiveTransfer: () => controller.hasActiveTransfer(),
      hasActivePip: () => controller.hasActivePip(),
      hasActiveAudio: () => controller.hasActiveAudio(),
      hibernate: () => controller.hibernateCanvas(),
      restore: () => controller.restoreCanvas(),
    });
    const kb = onNativeKeyboard((open, height, phase, floating) => {
      // Only let active-window docked keyboard events guard window-shape classification;
      // background Stage Manager scenes and floating iPad keyboards are ignored.
      const focused =
        typeof document === 'undefined' ||
        (document.visibilityState !== 'hidden' &&
          (typeof document.hasFocus !== 'function' || document.hasFocus()));
      nativeKeyboardRef.current = open && focused && !floating && (height === 0 || height >= 120);
      controller.setNativeKeyboard(open, height, phase, floating);
    });
    const clearNativeKb = () => {
      if (typeof document.hasFocus === 'function' && document.hasFocus()) return;
      nativeKeyboardRef.current = false;
    };
    window.addEventListener('blur', clearNativeKb);
    return () => {
      window.removeEventListener('blur', clearNativeKb);
      unregHibernation?.();
      kb.dispose();
      controller.detach();
    };
  }, [controller]);

  useEffect(() => {
    controller.updateSettings(settings);
  }, [controller, settings]);

  // ---- Expired sign-in: hand over to the shell (once per ended connection)
  const signInFailed = isSignInFailure(snap.phase);
  useEffect(() => {
    if (signInFailed) latest.current.onSignInExpired?.();
  }, [signInFailed]);

  // ---- Shown / hidden (the shell keeps hidden sessions mounted)
  useEffect(() => {
    controller.setActive(active);
  }, [controller, active]);
  // Ref-counted iOS `KeyboardResize.None` tied to active visibility: switching between
  // multiple sessions never clobbers another active session, and minimizing restores `Native`.
  useEffect(() => {
    if (!active) return;
    const sub = acquireNoKeyboardResize();
    return () => sub.dispose();
  }, [active]);

  // ---- Audio (AUD-1)
  useEffect(() => {
    controller.setAudioMuted(settings.audio === 'muted');
  }, [controller, settings.audio]);

  useEffect(() => {
    controller.setProtocol(protocol);
  }, [controller, protocol]);

  const lastAutoSent = useRef<string | null>(null);
  // ---- Clipboard send on connect (CLP-1, opt-in, default off: iOS may show a paste prompt)
  const connectedNow = snap.phase.kind === 'connected';
  const sessionEnded = snap.phase.kind === 'disconnected' || snap.phase.kind === 'error';
  useEffect(() => {
    if (!active || !connectedNow || settings.viewOnly) {
      void dictation.stop();
    }
  }, [dictation, active, connectedNow, settings.viewOnly]);
  // S5: wipe in-memory clipboard history and auto-sent tracker once a session ends.
  useEffect(() => {
    if (!sessionEnded) return;
    lastAutoSent.current = null;
    clipDispatch({ type: 'clear' });
  }, [sessionEnded]);

  const sentOnConnect = useRef(false);
  useEffect(() => {
    // Once per open session (not on every reconnect, which would prompt again on iOS).
    if (!connectedNow) return;
    if (!settings.clipboardSendOnConnect || settings.viewOnly || !active || sentOnConnect.current)
      return;
    sentOnConnect.current = true;
    void readDeviceClipboard().then((r) => {
      if (!r.ok || r.text === '' || latestSettings.current.viewOnly) return;
      if (controller.sendClipboard(r.text)) {
        lastAutoSent.current = r.text;
        clipDispatch({ type: 'add', text: r.text, direction: 'to-remote', at: Date.now() });
        setToast({ id: Date.now(), text: sessionStrings.toasts.deviceClipboardSent });
      }
    });
  }, [connectedNow, settings.clipboardSendOnConnect, settings.viewOnly, active, controller]);

  // ---- Window shape & iPhone Duo display posture
  const keyboardActive = snap.keyboardActive;
  // Any soft keyboard covering the viewport (hidden field OR TextInputBar / sheet inputs).
  const softKeyboardVisible = keyboardActive || snap.keyboardCover > 0;
  const [nativeDuo, setNativeDuo] = useState<DuoScreenKind>(() => readNativeDuoScreen());
  useEffect(() => {
    const sub = onNativeDuoScreenChange((next) =>
      setNativeDuo((prev) => (prev === next ? prev : next)),
    );
    return () => sub.dispose();
  }, []);
  // Window shape (landscape, phone-sized), re-read on every resize: rotation, fold / unfold
  // (cover ↔ inner screen), Split View. A keyboard that shrinks the WebView (Android, iOS
  // `native` resize) only changes the height and is ignored; a width change while it is up
  // (a rotation or a fold) applies at once (classifyWindow).
  const [shape, setShape] = useState<WindowShape>(() => shapeOf(readWindowSize()));
  const [stableSize, setStableSize] = useState(() => readWindowSize());
  const stableSizeRef = useRef(stableSize);
  const shapeRef = useRef<WindowShape>(shape);
  const seenSizes = useRef(new Map<number, { width: number; height: number }>());
  const [cutout, setCutout] = useState<CutoutSide>(() => readCutout(null));
  const [rawSideInsets, setRawSideInsets] = useState<{ left: number; right: number } | null>(null);
  // Read through refs: the listeners are added once, so a keyboard opening or closing does
  // not re-read the window halfway through its slide; the resize that follows does.
  const fieldKeyboardRef = useRef(keyboardActive);
  useEffect(() => {
    fieldKeyboardRef.current = keyboardActive;
  }, [keyboardActive]);
  const readWindowRef = useRef<(() => void) | null>(null);
  useEffect(() => {
    const read = () => {
      const size = readWindowSize();
      const { shape: next, remember } = readWindowShape({
        size,
        prev: shapeRef.current,
        fieldKeyboard: fieldKeyboardRef.current,
        nativeKeyboard: nativeKeyboardRef.current,
        seen: seenSizes.current,
        orientation: readOrientation(),
        screenShortSide:
          typeof screen !== 'undefined' ? Math.min(screen.width, screen.height) : undefined,
      });
      const updateStable = (s: { width: number; height: number }) => {
        if (stableSizeRef.current.width === s.width && stableSizeRef.current.height === s.height) {
          return;
        }
        stableSizeRef.current = s;
        setStableSize(s);
      };
      if (remember) {
        seenSizes.current.set(Math.round(size.width), size);
        updateStable(size);
      } else {
        const remembered = seenSizes.current.get(Math.round(size.width));
        if (remembered) {
          updateStable(remembered);
        } else if (Math.abs(size.width - stableSizeRef.current.width) >= 1) {
          // Fold/unfold or Stage Manager drag to an unseen width while keyboard is open:
          // accept current size immediately so `stableSize` never gets permanently stale.
          updateStable(size);
        }
      }
      if (!sameShape(next, shapeRef.current)) {
        shapeRef.current = next;
        setShape(next);
      }
      const rawProbe = rawSafeProbeRef.current ?? probeRef.current;
      const side = readSideInsets(rawProbe);
      setRawSideInsets((prev) =>
        prev && side && prev.left === side.left && prev.right === side.right ? prev : side,
      );
      setCutout(readCutout(rawProbe));
    };
    readWindowRef.current = read;
    let later: ReturnType<typeof setTimeout> | null = null;
    const rotated = () => {
      read();
      // Some WebViews report the new size a little after the event.
      if (later !== null) clearTimeout(later);
      later = setTimeout(() => {
        later = null;
        read();
      }, 250);
    };
    read();
    window.addEventListener('resize', read);
    window.addEventListener('orientationchange', rotated);
    const so = typeof screen !== 'undefined' ? screen.orientation : undefined;
    so?.addEventListener?.('change', rotated);
    return () => {
      readWindowRef.current = null;
      if (later !== null) clearTimeout(later);
      window.removeEventListener('resize', read);
      window.removeEventListener('orientationchange', rotated);
      so?.removeEventListener?.('change', rotated);
    };
  }, []);
  // On `KeyboardResize.None` WebViews, closing the keyboard does not fire `resize`: re-read
  // once the keyboard closes so any fold/unfold/resize that happened while typing settles.
  useEffect(() => {
    if (!softKeyboardVisible) readWindowRef.current?.();
  }, [softKeyboardVisible]);
  const screenSize =
    typeof screen !== 'undefined' ? { width: screen.width, height: screen.height } : null;
  const formFactor = classifyFormFactor(stableSize, nativeDuo, screenSize);
  // iPhone Duo outer cover screen is portrait-only (enforced natively in SceneDelegate + here).
  const landscape = formFactor === 'duo-outer' ? false : shape.landscape;
  const duoPosture = duoPostureOf(formFactor, landscape);
  const duoOuter = duoPosture === 'outer';
  const duoInner = formFactor === 'duo-inner';
  const duoInnerPortrait = duoPosture === 'inner-portrait';
  const duoRail = duoSystemRailSide(formFactor, rawSideInsets);
  const phone = duoOuter ? true : duoInner ? false : shape.compact;
  // Compute multi-window from `stableSize` (never keyboard-shrunk `size`) and keep it active
  // for all non-Duo iPad Split View / Stage Manager panes (including narrow 1/3 Split View).
  const effectiveMultiWindow = !duoOuter && !duoInner && isMultiWindow(stableSize, screenSize);

  // ---- Split layout (DSP-8): display above, trackpad surface + key bar below
  const [fold, setFold] = useState<FoldInfo>(() => readFold());
  useEffect(() => {
    const sub = onFoldChange(() => {
      const next = readFold();
      setFold((f) => (sameFold(f, next) ? f : next));
    });
    return () => sub.dispose();
  }, []);
  // iPhone Duo outer (portrait-only) and unfolded inner portrait both automatically pair
  // the top full-width remote desktop with a dedicated lower precision thumb trackpad
  // surface, turning the unused vertical space into an ergonomic control deck (toggleable
  // anytime via More › Split layout).
  const autoSplit = fold.horizontalFold || duoInnerPortrait || duoOuter;
  const split = settings.splitLayout === 'on' || (settings.splitLayout === 'auto' && autoSplit);
  useEffect(() => {
    controller.setTrackpadSurface(split ? surfaceRef.current : null);
    return () => controller.setTrackpadSurface(null);
  }, [controller, split]);

  // ---- Key bar & tablet/Duo deck state (Keys ↔ Dictate mutually exclusive in bottom deck slot)
  const [deckState, setDeckState] = useState<{
    readonly keyBarMode: BottomKeyBarMode;
    readonly dictationDeckOpen: boolean;
  }>({ keyBarMode: 'auto', dictationDeckOpen: false });
  const keyBarMode = deckState.keyBarMode;
  const dictationDeckOpen = deckState.dictationDeckOpen;
  const setKeyBarMode = (mode: BottomKeyBarMode) => {
    setDeckState((s) => ({ ...s, keyBarMode: mode }));
  };
  const [tabletFnOn, setTabletFnOn] = useState(false);
  // While the sign-in prompt is open its own field has the keyboard: the key bar and the
  // text bar (which would ride above the keyboard, under the prompt) stay away.
  const promptOpen = snap.credentials !== null;
  // Non-dismissible modal prompts (sign-in credentials or incoming file consent) block menu toggles
  // so Duo rail / toolbar taps cannot open a sheet behind the prompt.
  const modalPromptOpen = promptOpen || transferSnap.prompts.length > 0;
  const textBarVisible = settings.textInputBar && (split || !promptOpen);

  // ---- Toolbar style: floating over the desktop, or docked (space reserved at an edge)
  const tabletRails = tabletRailsActive({
    setting: settings.tabletRails,
    landscape,
    phone,
    split,
    duoInner,
    duoOuter,
  });
  // Auto key bar visibility:
  // - Landscape tablets & iPhone Duo (outer + inner): show the uniform 2-row bottom deck
  //   while no soft or hardware keyboard is active (1 tap on Keys always overrides, and
  //   opening the keyboard tucks the deck cleanly over the lower trackpad on Duo).
  // - Non-Duo split foldables: keep the bar beneath the trackpad.
  const autoKeyBar = tabletRails ? !softKeyboardVisible && !snap.hardwareKeyboard : keyboardActive;
  const splitFixedBar = split && !duoInnerPortrait && !duoOuter;
  const dictationDeckVisible = dictationDeckOpen && !promptOpen && active;
  const keyBarVisible =
    !dictationDeckVisible &&
    (splitFixedBar ||
      (!promptOpen && (keyBarMode === 'shown' || (keyBarMode === 'auto' && autoKeyBar))));
  const toolbarStyle = effectiveToolbarStyle(
    settings.toolbarStyle,
    landscape,
    // Phone-sized windows only: a tablet or a foldable's inner screen in landscape has
    // height to spare, so its dock stays put (a side dock is still a Toolbar style choice).
    phone && !tabletRails ? landscapeSide(settings.toolbarLandscape, cutout) : 'same',
  );
  const docked = toolbarStyle !== 'floating';
  const dockBottom = toolbarStyle === 'dock-bottom';
  const tabletDeckShown = tabletRails && keyBarVisible && active;
  const dockDeckShown =
    (((tabletRails || duoOuter) && keyBarVisible) || dictationDeckVisible) && active;
  // Anchor flush to top on wide rectangular tablets (iPad 11"/13") and non-split Duo outer;
  // pin flush to bottom (with a 6px breather above the key deck) on Duo inner-landscape so
  // the expanded 16:9 desktop drops its top-left corner >31 pt clear of the curved OLED bezel;
  // center vertically everywhere else. Scale cleanly above docked soft keyboards on tablets + Duo.
  useEffect(() => {
    controller.setDisplayAlignY(
      duoPosture === 'inner-landscape'
        ? 'bottom'
        : (tabletRails && !duoInner) || (duoOuter && !split)
          ? 'top'
          : 'center',
    );
    controller.setFitAboveKeyboard(
      (!phone || duoOuter) && !split && settings.tabletKeyboardLayout === 'fit',
    );
  }, [
    controller,
    duoPosture,
    tabletRails,
    duoInner,
    duoOuter,
    phone,
    split,
    settings.tabletKeyboardLayout,
  ]);
  // Re-read `.omg-safe-probe` whenever Duo posture or system rail changes so updated insets
  // apply immediately even without a window resize event.
  useEffect(() => {
    controller.measure();
  }, [controller, duoPosture, duoRail]);
  const [reserve, setReserve] = useState<Edges>(NO_EDGES);
  useEffect(() => {
    // Reserve edge space for a docked toolbar, and whenever a persistent bottom key deck or
    // Duo outer strip is shown (even when the toolbar itself is floating/top/side) so the
    // desktop or lower trackpad never slides behind the keys.
    const tbEl = docked ? toolbarRef.current : null;
    const dockEl = dockBottom && dockDeckShown ? (dockRef.current ?? tbEl) : tbEl;
    const extraKeyEl = !dockBottom && dockDeckShown && !split ? keyBarRef.current : null;
    if ((!dockEl && !extraKeyEl) || !active) {
      setReserve((r) => (sameEdges(r, NO_EDGES) ? r : NO_EDGES));
      return;
    }
    const report = () => {
      // Docked at the bottom on standard phones, the dock rides above the keyboard and drops
      // its safe-area padding: keep the keyboard-closed reserve so the desktop does not rescale.
      // On tablets and iPhone Duo, track the live dock height so there is zero dead gap.
      const base = dockEl
        ? dockReserve(toolbarStyle, {
            width: dockEl.offsetWidth,
            height: dockEl.offsetHeight,
          })
        : NO_EDGES;
      const extraBottom = extraKeyEl ? Math.max(0, Math.round(extraKeyEl.offsetHeight)) : 0;
      const next = extraBottom > 0 ? { ...base, bottom: Math.max(base.bottom, extraBottom) } : base;
      setReserve((r) => {
        const keepBottom =
          dockBottom &&
          softKeyboardVisible &&
          !tabletRails &&
          !duoOuter &&
          r.bottom > 0 &&
          r.top + r.left + r.right === 0;
        return keepBottom || sameEdges(r, next) ? r : next;
      });
    };
    const ro = new ResizeObserver(report);
    if (dockEl) ro.observe(dockEl);
    if (extraKeyEl && extraKeyEl !== dockEl) ro.observe(extraKeyEl);
    report();
    return () => ro.disconnect();
  }, [
    docked,
    dockBottom,
    toolbarStyle,
    active,
    softKeyboardVisible,
    dockDeckShown,
    tabletRails,
    duoOuter,
    split,
  ]);
  // ---- Key column (landscape phones): the key bar at a side, in the spare width. Its space
  // is reserved like a side toolbar's (added to it when both share a side), so the desktop is
  // fitted beside it and nothing is pushed up; the column is not part of the keyboard inset.
  const keyBarPlace = tabletRails
    ? 'bottom'
    : keyBarPlacement({
        setting: settings.keyBarLandscape,
        landscape,
        phone,
        split,
        toolbar: toolbarStyle,
        cutout,
      });
  const keyColumn = keyBarPlace === 'bottom' ? undefined : keyBarPlace;
  const keyColumnShown = keyColumn !== undefined && keyBarVisible && active;
  const [colReserve, setColReserve] = useState<Edges>(NO_EDGES);
  useEffect(() => {
    const el = keyColRef.current;
    if (!keyColumn || !keyColumnShown || !el) {
      setColReserve((r) => (sameEdges(r, NO_EDGES) ? r : NO_EDGES));
      return;
    }
    const report = () => {
      const next = columnReserve(keyColumn, el.offsetWidth);
      setColReserve((r) => (sameEdges(r, next) ? r : next));
    };
    const ro = new ResizeObserver(report);
    ro.observe(el);
    report();
    return () => ro.disconnect();
  }, [keyColumn, keyColumnShown]);

  // ---- KEY-9 key library and the active key set (resolved before rail reserve so dual
  // tablet rails know which sides are mounted).
  const [ownLibrary, setOwnLibrary] = useState<KeyLibrary>(DEFAULT_KEY_LIBRARY);
  const library = props.keyLibrary ?? ownLibrary;
  const hostLibrary = props.onKeyLibraryChange;
  const setLibrary = useCallback(
    (next: KeyLibrary) => {
      if (hostLibrary) hostLibrary(next);
      else setOwnLibrary(next);
    },
    [hostLibrary],
  );
  const libraryAction = (a: KeyLibraryAction) => setLibrary(reduceKeyLibrary(library, a).library);
  const legacy = settings.keyBarLayout
    ? legacySet(settings.keyBarLayout, t.keySets.legacyName)
    : undefined;
  const connectionSet = overlay.keySet ?? (overridden.has('keySet') ? settings.keySet : undefined);
  const activeSet = resolveActiveKeySet({
    library,
    connectionSet,
    legacyLayout: settings.keyBarLayout,
    protocol: proto,
    defaultSet: settings.keySet,
    legacyName: t.keySets.legacyName,
  }).set;
  const sets = switchableSets(library, legacy);
  const tabletSplit = tabletRails ? splitTabletRails(activeSet.rows, tabletFnOn) : null;
  // Multi-row bottom deck order: primary editing actions (Ctrl+C/V/X, Enter, Backspace) on top,
  // modifiers & window switching (Tab, Esc, Ctrl, Shift, Alt, Win, Alt+Tab) directly below.
  const tabletDeckRows = tabletSplit ? [...tabletSplit.right, ...tabletSplit.left] : null;
  const totalReserve = useMemo(() => addEdges(reserve, colReserve), [reserve, colReserve]);
  useEffect(() => {
    // Split layout: the stage ends above the trackpad, so a bottom dock covers only that.
    // Duo inner-landscape: add a 6px bottom breather above the key deck divider so the remote
    // taskbar stays crisply separated when the desktop is bottom-aligned.
    const next = split
      ? { ...totalReserve, bottom: 0 }
      : duoPosture === 'inner-landscape' && totalReserve.bottom > 0
        ? { ...totalReserve, bottom: totalReserve.bottom + DUO_INNER_LANDSCAPE_BOTTOM_BREATHER_PX }
        : totalReserve;
    controller.setReservedInsets(next);
  }, [controller, totalReserve, split, duoPosture]);

  // ---- Key bar height: part of the keyboard inset (the view pans above it; no rescale).
  // Docked at the bottom, the whole dock (key bar + toolbar) rides above the keyboard —
  // including in split mode so `splitKeyboard` knows when keyboard + dock reaches `.omg-stage`.
  useEffect(() => {
    const el = dockBottom ? dockRef.current : keyBarRef.current;
    if (!el) return;
    const report = () => controller.setKeyBarHeight(el.offsetHeight);
    const ro = new ResizeObserver(report);
    ro.observe(el);
    report();
    return () => ro.disconnect();
  }, [
    controller,
    keyBarVisible,
    dictationDeckVisible,
    textBarVisible,
    split,
    active,
    dockBottom,
    keyColumn,
  ]);

  // ---- Immersive (DSP-7)
  useEffect(() => {
    if (!settings.immersive || !active) return;
    const sub = enterImmersive();
    return () => sub.dispose();
  }, [settings.immersive, active]);

  // ---- Toolbar auto-hide
  const [toolbarExpanded, setToolbarExpanded] = useState(true);
  // The open sheet plus the sheets it was reached from, so a sub-sheet can go Back.
  const [menuNav, setMenuNav] = useState<MenuNavState<MenuId>>({
    menu: null,
    trail: [],
  });
  const menu: Menu = menuNav.menu;
  const activeMenuRoot = activeMenuRootOf(menuNav);
  const setMenu = useCallback((next: Menu) => {
    setMenuNav((nav) => {
      if (next === null) return { menu: null, trail: [] };
      if (next === nav.menu) return nav;
      // Reopening a sheet already on the trail returns to it instead of growing a loop.
      const at = nav.trail.indexOf(next);
      if (at >= 0) return { menu: next, trail: nav.trail.slice(0, at) };
      return { menu: next, trail: nav.menu === null ? [] : [...nav.trail, nav.menu] };
    });
  }, []);
  const toggleMenu = useCallback(
    (target: MenuId) => {
      setMenuNav((nav) => toggleMenuNav(nav, target, modalPromptOpen));
    },
    [modalPromptOpen],
  );
  const menuBack = useMemo(
    () =>
      menuNav.trail.length === 0
        ? null
        : () =>
            setMenuNav((nav) => ({
              menu: nav.trail[nav.trail.length - 1] ?? null,
              trail: nav.trail.slice(0, -1),
            })),
    [menuNav.trail.length],
  );
  const [activity, setActivity] = useState(0);
  const connected = snap.phase.kind === 'connected';
  const autoHide = !docked && settings.toolbarAutoHide && !keyboardActive;
  useEffect(() => {
    if (!autoHide || !toolbarExpanded || menu !== null || !connected) return;
    const t = setTimeout(() => setToolbarExpanded(false), TOOLBAR_AUTOHIDE_MS);
    return () => clearTimeout(t);
  }, [autoHide, toolbarExpanded, menu, connected, activity]);
  const bump = useCallback(() => setActivity((n) => n + 1), []);

  // ---- Toast timeout
  useEffect(() => {
    if (!toast) return;
    const t = setTimeout(() => setToast(null), 2600);
    return () => clearTimeout(t);
  }, [toast]);

  // ---- Duo AMOLED system rail 2-tap disconnect guard
  const [hudMetrics, setHudMetrics] = useState<{
    readonly rttMs: number | null;
    readonly fps: number;
    readonly health: 'unknown' | 'good' | 'fair' | 'poor';
    readonly transport: string;
  } | null>(null);

  const showHud = settings.telemetryHud && connected && active;
  useEffect(() => {
    if (!showHud) return;
    const immediate = setTimeout(() => {
      setHudMetrics(controller.getHudMetrics());
    }, 0);
    const id = setInterval(() => {
      setHudMetrics(controller.getHudMetrics());
    }, 1000);
    return () => {
      clearTimeout(immediate);
      clearInterval(id);
    };
  }, [showHud, controller]);

  const [railDisconnectConfirm, setRailDisconnectConfirm] = useState(false);
  useEffect(() => {
    if (!railDisconnectConfirm) return;
    const timer = setTimeout(() => setRailDisconnectConfirm(false), 3000);
    return () => clearTimeout(timer);
  }, [railDisconnectConfirm]);

  // ---- Keep-awake (DSP-7): only while shown and connected
  const [keepAwakeState, setKeepAwakeState] = useState<KeepAwakeState>('released');
  useEffect(() => {
    if (!settings.keepAwake || !connected || !active) return;
    const lock = keepScreenAwake((s) => {
      setKeepAwakeState(s);
      if (s !== 'released') latest.current.onLog?.({ level: 'debug', message: `Keep-awake: ${s}` });
    });
    return () => lock.dispose();
  }, [settings.keepAwake, connected, active]);

  // ---- Clipboard auto-send on foreground (CLP-1, opt-in; CLP-4: never read otherwise)
  useEffect(() => {
    if (!settings.clipboardAutoSendOnFocus || settings.viewOnly || !active) return;
    let mounted = true;
    const sub = onForeground(() => {
      // Back from the background the tunnel may be dead (guacd dropped the paused user)
      // while the phase still says connected: send only once it has proved alive, after
      // the quiet reconnect if one was needed. A text sent into a dead tunnel is lost and,
      // being `lastAutoSent`, would never be sent again.
      void controller.whenTunnelAlive().then(async (alive) => {
        if (!alive || !mounted || latestSettings.current.viewOnly) return;
        const r = await readDeviceClipboard();
        if (
          !mounted ||
          latestSettings.current.viewOnly ||
          !r.ok ||
          r.text === '' ||
          r.text === lastAutoSent.current
        )
          return;
        if (controller.sendClipboard(r.text)) {
          lastAutoSent.current = r.text;
          clipDispatch({ type: 'add', text: r.text, direction: 'to-remote', at: Date.now() });
          setToast({ id: Date.now(), text: sessionStrings.toasts.deviceClipboardSent });
        }
      });
    });
    return () => {
      mounted = false;
      sub.dispose();
    };
  }, [controller, settings.clipboardAutoSendOnFocus, settings.viewOnly, active]);

  // ---- Commands
  const exit = useCallback(() => {
    controller.disconnect();
    nativeHideKeyboard();
    onExit();
  }, [controller, onExit]);

  const touchOffered = snap.touchSupport > 0;
  const togglePointerMode = () => {
    const cycle: PointerMode[] = touchOffered
      ? ['direct', 'trackpad', 'touch']
      : ['direct', 'trackpad'];
    const i = cycle.indexOf(settings.pointerMode);
    const next = cycle[(i + 1) % cycle.length] ?? 'direct';
    onSettingsChange({ pointerMode: next });
    showToast(t.toasts.pointerMode(t.pointerModes.labels[next], t.pointerModes.toastHints[next]));
  };

  const runComboText = (text: string) => {
    const r = parseCombo(text);
    if (r.ok) controller.runCombo(r.combo);
  };

  const switchPerformanceMode = (mode: 'speed' | 'quality') => {
    const isSpeedNow = settings.quality === 'fast' || settings.quality === 'low';
    const alreadySelected = mode === 'speed' ? isSpeedNow : !isSpeedNow;
    if (alreadySelected) return;
    const patch: Partial<SessionSettings> =
      mode === 'speed' ? { quality: 'fast' } : { quality: 'best' };
    const nextSettings = { ...settings, ...patch };
    const needsReconnect = connectSettingsKey(settings) !== connectSettingsKey(nextSettings);
    onSettingsChange(patch);
    controller.updateSettings(nextSettings);
    const activePhase =
      snap.phase.kind === 'connected' ||
      snap.phase.kind === 'connecting' ||
      snap.phase.kind === 'reconnecting';
    if (needsReconnect && activePhase && !isDemo) {
      setMenu(null);
      controller.reconnect(
        mode === 'speed'
          ? 'Reconnecting in Speed mode (low latency)'
          : 'Reconnecting in Quality mode (sharp display)',
      );
    }
    showToast(mode === 'speed' ? t.toasts.modeSpeed : t.toasts.modeQuality);
  };

  const toggleKeyboard = () => {
    // Must stay synchronous: iOS only raises the keyboard for focus() inside the tap.
    if (snap.keyboardActive) {
      controller.hideKeyboard();
      nativeHideKeyboard();
    } else {
      controller.showKeyboard();
      nativeShowKeyboard();
      if (!tabletRails && keyBarMode === 'hidden') setKeyBarMode('auto');
    }
  };

  /**
   * Set the remote clipboard. Terminal protocols paste guacd's terminal clipboard with
   * Ctrl+Shift+V or a right-click (guacamole-server `terminal/terminal.c`). Only the Send
   * action presses that (or Ctrl+V) afterwards, and only with `sendPastes` on
   * (`sendPaste.ts`): with `disable-paste` the terminal keeps its own buffer (the last
   * selection, `ssh/user.c`), so turn the setting off for such connections.
   */
  const sendToRemote = (text: string): boolean => {
    if (!controller.sendClipboard(text)) return false;
    clipDispatch({ type: 'add', text, direction: 'to-remote', at: clockNow() });
    return true;
  };

  /** The Send action: the device clipboard to the remote, then (`sendPastes`) paste it. */
  const paste = () => {
    const { sendPastes, viewOnly } = latestSettings.current;
    void readDeviceClipboard().then((r) => {
      if (!r.ok) return showToast(r.reason);
      const s = sessionStrings.toasts;
      if (r.text === '') return showToast(s.clipboardEmpty);
      const doPaste = shouldPasteAfterSend({
        trigger: 'send-action',
        sendPastes,
        viewOnly,
        connected: controller.isConnected(),
      });
      const result = sendAndPaste(r.text, doPaste, terminal, {
        sendClipboard: sendToRemote,
        pressShortcut: (combo) => {
          const c = parseCombo(combo);
          if (c.ok) controller.runCombo(c.combo);
        },
        stillAllowed: () => controller.isConnected() && !latestSettings.current.viewOnly,
        schedule: (fn, ms) => {
          setTimeout(fn, ms);
        },
      });
      const n = [...r.text].length;
      if (result === 'not-sent') showToast(sessionStrings.common.notConnected);
      else if (result === 'sent-and-pasting') showToast(s.clipboardSentPasted(n));
      else showToast(terminal ? s.clipboardSentTerminal(n) : s.clipboardSent(n));
    });
  };

  const typeText = (text: string) => {
    if (!controller.isConnected()) return showToast(sessionStrings.common.notConnected);
    const chars = [...text];
    controller.typeText(chars.slice(0, MAX_TYPED_CHARS).join(''));
    showToast(
      chars.length > MAX_TYPED_CHARS
        ? sessionStrings.toasts.typedFirst(MAX_TYPED_CHARS)
        : sessionStrings.toasts.typed(chars.length),
    );
  };

  const typeClipboard = () => {
    if (latestSettings.current.viewOnly) return;
    void readDeviceClipboard().then((r) => {
      if (!r.ok || latestSettings.current.viewOnly) return r.ok ? undefined : showToast(r.reason);
      if (r.text === '') return showToast(sessionStrings.toasts.clipboardEmpty);
      typeText(r.text);
    });
  };

  const runSteps = (steps: readonly ComboStep[], label: string) => {
    if (!controller.isConnected()) return showToast(sessionStrings.common.notConnected);
    controller.runComboSteps(steps);
    showToast(sessionStrings.toasts.sentCombo(label));
  };

  const chooseSet = (id: string, toast = false) => {
    onSettingsChange({ keySet: id });
    if (toast) {
      const name = id === LEGACY_SET_ID ? t.keySets.legacyName : keySetNameIn(library, id);
      showToast(t.keySets.switched(name));
    }
  };
  const runSaved = (id: string) => {
    const c = library.combos.find((x) => x.id === id);
    if (c) runSteps(c.steps, c.name);
  };

  const closeMenu = useCallback(() => setMenu(null), [setMenu]);

  const atHinge = fold.horizontalFold && fold.foldTop !== null && settings.splitLayout !== 'off';
  // On iPhone Duo outer (466 x 678 pt), 38% top display (~258 pt) fits a 100%-width 16:9 or
  // 16:10 desktop cleanly while turning the remaining ~62% dead space into a thumb trackpad +
  // no-scroll 2-row key deck. On Duo inner portrait (626-669 x 890-951 pt), 46% top display
  // gives a balanced desktop + lower trackpad + 2-row deck workstation.
  const splitShare = duoOuter ? 0.38 : duoInnerPortrait ? 0.46 : SPLIT_DISPLAY_SHARE;
  const splitTop = atHinge ? `${fold.foldTop}px` : `${Math.round(splitShare * 100)}%`;
  // The desktop ends at the upper segment's bottom: on a dual-screen device with a hinge gap
  // nothing of it is drawn under the gap (seamless folding displays: the same as splitTop).
  const splitDisplay = atHinge ? `${fold.foldBottom ?? fold.foldTop}px` : splitTop;
  const rootStyle = {
    '--omg-kb-cover': `${snap.keyboardCover}px`,
    '--omg-split-top': splitTop,
    '--omg-split-display': splitDisplay,
    '--omg-dock-top': `${reserve.top}px`,
    '--omg-dock-bottom': `${reserve.bottom}px`,
    // Side toolbar + key column: what sheets, pills and toasts keep clear of.
    '--omg-dock-left': `${totalReserve.left}px`,
    '--omg-dock-right': `${totalReserve.right}px`,
    // The toolbar alone: a key column on its side sits next to it.
    '--omg-toolbar-left': `${reserve.left}px`,
    '--omg-toolbar-right': `${reserve.right}px`,
  } as CSSProperties;
  const effectiveMode: PointerMode =
    settings.pointerMode === 'touch' && !touchOffered ? 'direct' : settings.pointerMode;
  const prompt = snap.credentials;

  const toggleAudio = () => {
    // On ↔ muted here. "Off (not requested)" is changed back to on, which needs a reconnect.
    const next = settings.audio === 'on' ? 'muted' : 'on';
    onSettingsChange({ audio: next });
    showToast(next === 'muted' ? t.toasts.soundOff : t.toasts.soundOn);
  };
  // AUD-2: not in the Demo (no server takes audio input) or where the WebView cannot capture.
  const [micAvailable] = useState(() => !isDemo && microphoneAvailable());
  const toggleMic = () => {
    const on = !settings.microphone;
    // Inside the tap: mobile WebViews start the shared AudioContext only from a gesture.
    if (on) primeAudioInput();
    onSettingsChange({ microphone: on });
    showToast(on ? (connectedNow ? t.mic.starting : t.mic.notConnected) : t.mic.off);
  };
  const toggleViewOnly = () => {
    const on = !settings.viewOnly;
    onSettingsChange({ viewOnly: on });
    showToast(on ? t.toasts.viewOnlyOn : t.toasts.viewOnlyOff);
  };
  const toggleDuoRailMic = () => {
    if (modalPromptOpen || settings.viewOnly || !connected) return;
    if (dictSnap.listening) {
      void dictation.stop();
    } else {
      void dictation.start();
    }
  };
  const actionContext: SessionActionContext = {
    pointerMode: effectiveMode,
    keyboardActive,
    keyBarVisible,
    dictationOpen: dictationDeckOpen,
    dictationListening: dictSnap.listening,
    dictationAvailable: true,
    audioMuted: settings.audio !== 'on',
    micOn: settings.microphone,
    micLive: snap.microphone === 'live',
    micAvailable,
    viewOnly: settings.viewOnly,
    showCtrlAltDel,
    canMinimize: onMinimize !== undefined,
    pasteHint: terminal
      ? settings.sendPastes
        ? t.screen.pasteHintAutoTerminal
        : t.screen.pasteHintTerminal
      : settings.sendPastes
        ? t.screen.pasteHintAuto
        : t.screen.pasteHint,
    pasteLongPress: settings.pasteLongPress,
    runningTransfers,
    activeMenu: activeMenuRoot,
    onTogglePointerMode: togglePointerMode,
    onToggleKeyboard: () => {
      // Synchronous on purpose (iOS raises the keyboard only inside the tap).
      if (menu !== null) setMenu(null);
      toggleKeyboard();
    },
    onToggleKeyBar: () => {
      setDeckState((s) => toggleBottomDeck(s, 'keys', keyBarVisible));
    },
    onToggleDictation: () => {
      if (menu !== null) setMenu(null);
      setDeckState((s) => toggleBottomDeck(s, 'dictate', keyBarVisible));
    },
    onPaste: () => {
      setMenu(null);
      paste();
    },
    onTypeClipboard: () => {
      setMenu(null);
      typeClipboard();
    },
    onView: () => toggleMenu('view'),
    onZoomReset: () => {
      controller.resetZoom();
      showToast(t.toasts.zoomReset);
    },
    onZoom: (f) => controller.zoomBy(f),
    onCombos: () => toggleMenu('combos'),
    onKeySets: () => toggleMenu('keypicker'),
    onCtrlAltDel: () => {
      runComboText('Ctrl+Alt+Del');
      showToast(t.toasts.sentCombo('Ctrl+Alt+Del'));
      setMenu(null);
    },
    onClipboard: () => toggleMenu('clipboard'),
    onFiles: () => toggleMenu('files'),
    onToggleAudio: toggleAudio,
    onToggleMic: toggleMic,
    onToggleViewOnly: toggleViewOnly,
    onOptions: () => toggleMenu('input'),
    onInfo: () => toggleMenu('info'),
    onMinimize: () => {
      setMenu(null);
      nativeHideKeyboard();
      onMinimize?.();
    },
    onDisconnect: exit,
  };
  // Inside MoreSheet, opening a sub-sheet pushes onto the navigation trail so Back returns to
  // More and tapping More again closes the whole sub-sheet stack.
  const moreActionContext: SessionActionContext = {
    ...actionContext,
    onView: () => setMenu('view'),
    onCombos: () => setMenu('combos'),
    onKeySets: () => setMenu('keypicker'),
    onClipboard: () => setMenu('clipboard'),
    onFiles: () => setMenu('files'),
    onOptions: () => setMenu('input'),
    onInfo: () => setMenu('info'),
  };
  const viewRailActive = isMenuNavActive(menuNav, 'view');
  const moreRailActive = isMenuNavActive(menuNav, 'more');

  const toolbar = (
    <Toolbar
      ref={toolbarRef}
      style={toolbarStyle}
      labels={settings.toolbarLabels}
      expanded={docked || toolbarExpanded}
      onExpandedChange={(v) => {
        setToolbarExpanded(v);
        bump();
      }}
      immersive={settings.immersive}
      context={actionContext}
      items={settings.toolbarItems}
      onOpenMore={() => toggleMenu('more')}
      moreActive={moreRailActive}
      moreBadge={runningTransfers}
      hideMore={duoRail !== 'none'}
      {...(duoRail !== 'none' ? { hiddenIds: DUO_RAIL_DEDUPED_IDS } : {})}
      onActivity={bump}
    />
  );
  const keyBarSwipeHandler = settings.keyBarSwipeDismiss
    ? {
        onSwipeDown: () => {
          if (keyboardActive) toggleKeyboard();
          else if (!splitFixedBar) setKeyBarMode('hidden');
        },
      }
    : {};
  const keyBar = keyBarVisible && (
    <KeyBar
      modifiers={snap.modifiers}
      layout={activeSet.rows}
      {...(tabletRails && tabletDeckRows
        ? {
            tabletDeck: true,
            railGroups: tabletDeckRows,
            fnOn: tabletFnOn,
            onFnToggle: () => setTabletFnOn((v) => !v),
          }
        : {})}
      onKey={(name) => controller.pressKey(name)}
      onModifier={(mod) => controller.tapModifier(mod)}
      onCombo={runComboText}
      onText={(text) => controller.typeText(text)}
      onSaved={runSaved}
      combos={library.combos}
      setName={keySetName(activeSet)}
      onNextSet={() => chooseSet(stepSet(sets, activeSet.id, 1).id, true)}
      {...(settings.keySetLongPress ? { onPickSet: () => toggleMenu('keypicker') } : {})}
      {...(settings.keySetSwipe
        ? { onSwipeSet: (d: -1 | 1) => chooseSet(stepSet(sets, activeSet.id, d).id, true) }
        : {})}
      onCollapse={
        splitFixedBar || !settings.keyBarCollapseButton ? undefined : () => setKeyBarMode('hidden')
      }
      keyboardActive={keyboardActive}
      onHideKeyboard={toggleKeyboard}
      {...keyBarSwipeHandler}
      {...(keyColumn ? { column: keyColumn } : {})}
    />
  );
  const dictationDeck = dictationDeckVisible && (
    <DictationDeck
      snapshot={dictSnap}
      connected={connected}
      viewOnly={settings.viewOnly}
      onToggleMic={() => {
        if (dictSnap.listening) void dictation.stop();
        else void dictation.start();
      }}
      onSendNow={() => {
        dictation.sendNow();
      }}
      onClear={() => dictation.clear()}
      onEngineChange={(engine) => {
        dictation.setEngine(engine);
        onSettingsChange({ dictationEngine: engine });
      }}
      onCommitModeChange={(mode) => {
        dictation.setCommitMode(mode);
        onSettingsChange({ dictationCommitMode: mode });
      }}
      onDeliveryChange={(mode) => {
        dictation.setDeliveryMode(mode);
        onSettingsChange({ dictationDelivery: mode });
      }}
      onAutoEnterChange={(enabled) => {
        dictation.setAutoEnter(enabled);
        onSettingsChange({ dictationAutoEnter: enabled });
      }}
      onDownloadParakeet={() => {
        void dictation.downloadParakeet().then((downloaded) => {
          if (downloaded) onSettingsChange({ dictationEngine: 'parakeet' });
        });
      }}
      onDeleteParakeet={() => {
        void dictation.deleteParakeet().then((deleted) => {
          if (deleted && settings.dictationEngine === 'parakeet') {
            onSettingsChange({ dictationEngine: 'apple' });
          }
        });
      }}
    />
  );
  const keyBarSlot = (
    <div ref={keyBarRef} className="omg-keybar-slot">
      {textBarVisible && (
        <TextInputBar
          onSend={(text, enter) => {
            if (text !== '') controller.typeText(text);
            if (enter) controller.pressKey('Enter');
          }}
          onHideKeyboard={() => {
            controller.hideKeyboard();
            nativeHideKeyboard();
          }}
        />
      )}
      {dictationDeckVisible ? dictationDeck : !keyColumn && keyBar}
    </div>
  );
  const showLiveDictationPill =
    (dictSnap.listening || dictSnap.state === 'finalizing') && !dictationDeckVisible;

  return (
    <SheetSwipeContext.Provider value={settings.sheetSwipeClose}>
      <div
        ref={rootRef}
        className="omg-session"
        style={rootStyle}
        data-pointer-mode={effectiveMode}
        data-keyboard={softKeyboardVisible ? 'open' : 'closed'}
        data-split={split ? 'on' : 'off'}
        data-immersive={settings.immersive ? 'on' : 'off'}
        data-toolbar={toolbarStyle}
        data-keybar={tabletRails ? 'deck' : (keyColumn ?? 'bottom')}
        data-tablet-deck={tabletRails ? (tabletDeckShown ? 'on' : 'hidden') : 'off'}
        data-form-factor={formFactor}
        data-duo-posture={duoPosture}
        data-duo-rail={duoRail}
        data-multiwindow={effectiveMultiWindow ? 'true' : 'false'}
        data-cutout={landscape ? cutout : 'unknown'}
        data-active={active ? 'true' : 'false'}
        aria-hidden={active ? undefined : true}
      >
        <div ref={rawSafeProbeRef} className="omg-raw-safe-probe" aria-hidden="true" />
        <div ref={probeRef} className="omg-safe-probe" aria-hidden="true" />
        <div ref={stageRef} className="omg-stage">
          <div ref={displayRef} className="omg-display" />
          <canvas ref={crispCanvasRef} className="omg-crisp-canvas" aria-hidden="true" />
          {snap.frozenSnapshotUrl && (
            <img
              className="omg-frozen-frame"
              src={snap.frozenSnapshotUrl}
              alt=""
              aria-hidden="true"
            />
          )}
          <div ref={tapRingRef} className="omg-tap-ring" aria-hidden="true" />
          <div ref={cursorRef} className="omg-cursor" aria-hidden="true">
            <div data-cursor-image="" />
            <div data-cursor-fallback="">
              <CursorArrow />
            </div>
          </div>
          <canvas
            ref={loupeRef}
            className="omg-loupe"
            aria-label={t.screen.loupeLabel}
            aria-hidden={!snap.loupeActive}
          />
          <div
            ref={gestureRef}
            className="omg-gesture"
            role="application"
            aria-label={t.screen.remoteDesktop(title)}
            aria-roledescription={t.screen.remoteDesktopRole}
          />
        </div>
        {split && (
          <div
            ref={surfaceRef}
            className="omg-trackpad"
            role="application"
            aria-label={t.screen.trackpadSurface}
            aria-roledescription={t.screen.trackpadRole}
          >
            <span className="omg-trackpad__hint" aria-hidden="true">
              {t.common.trackpad}
            </span>
          </div>
        )}

        <textarea
          ref={fieldRef}
          className="omg-text-input"
          aria-label={t.screen.keyboardInput}
          autoComplete="off"
          autoCorrect={settings.keyboardAutocorrect ? 'on' : 'off'}
          autoCapitalize={settings.keyboardCapitals ? 'sentences' : 'off'}
          spellCheck={settings.keyboardAutocorrect}
          inputMode="text"
          rows={2}
          tabIndex={active ? undefined : -1}
          data-gramm="false"
          data-1p-ignore=""
          data-lpignore="true"
        />

        <div ref={chromeRef} className="omg-chrome" hidden={!active}>
          {active && (
            <>
              {isDemo && <div className="omg-badge">{t.common.demo}</div>}
              {docked && !dockBottom && toolbar}
              {keyColumn && keyBarVisible && (
                <div
                  ref={keyColRef}
                  className={`omg-keycol omg-keycol--${keyColumn}`}
                  // Next to a toolbar docked on the same side, or at the screen edge.
                  data-edge={toolbarStyle === `dock-${keyColumn}` ? 'inner' : 'outer'}
                >
                  {keyBar}
                </div>
              )}
              <div ref={dockRef} className="omg-dock">
                {dockBottom ? (
                  <>
                    {keyBarSlot}
                    {toolbar}
                  </>
                ) : (
                  <>
                    {!docked && toolbar}
                    {keyBarSlot}
                  </>
                )}
              </div>

              {showHud && hudMetrics && duoRail === 'none' && (
                <div
                  className={`omg-hud omg-hud--float omg-hud--${hudMetrics.health}`}
                  aria-hidden="true"
                >
                  <span className="omg-hud__dot" />
                  <span>{hudMetrics.rttMs !== null ? `${hudMetrics.rttMs} ms` : '— ms'}</span>
                  <span className="omg-hud__sep">·</span>
                  <span>{hudMetrics.fps} fps</span>
                  <span className="omg-hud__tag">{hudMetrics.transport}</span>
                </div>
              )}
              {duoRail !== 'none' && (
                <aside
                  className={`omg-duo-rail omg-duo-rail--${duoRail}`}
                  aria-label={t.toolbar.moreActions}
                  onPointerDown={(e) => e.stopPropagation()}
                  onTouchStart={(e) => e.stopPropagation()}
                >
                  {showHud && hudMetrics && (
                    <div
                      className={`omg-hud omg-hud--rail omg-hud--${hudMetrics.health}`}
                      aria-hidden="true"
                    >
                      <span className="omg-hud__dot" />
                      <span>{hudMetrics.rttMs !== null ? `${hudMetrics.rttMs}ms` : '--'}</span>
                      <span>{hudMetrics.fps}fps</span>
                      <span className="omg-hud__tag">{hudMetrics.transport}</span>
                    </div>
                  )}
                  <div className="omg-duo-rail__group">
                    {onMinimize !== undefined && (
                      <ChromeButton
                        className="omg-duo-rail__btn"
                        aria-label={t.common.back}
                        title={t.common.back}
                        onClick={() => {
                          setMenu(null);
                          nativeHideKeyboard();
                          onMinimize();
                        }}
                      >
                        <IconBack />
                        <span className="omg-duo-rail__label">{t.common.back}</span>
                      </ChromeButton>
                    )}
                    <ChromeButton
                      className={
                        dictSnap.listening
                          ? 'omg-duo-rail__btn omg-duo-rail__btn--dictate omg-duo-rail__btn--live'
                          : 'omg-duo-rail__btn omg-duo-rail__btn--dictate'
                      }
                      data-action="duo-dictate"
                      data-active={dictSnap.listening ? 'true' : 'false'}
                      aria-label={dictSnap.listening ? t.dictation.stopMic : t.dictation.startMic}
                      aria-pressed={dictSnap.listening}
                      title={dictSnap.listening ? t.dictation.stopMic : t.dictation.startMic}
                      disabled={modalPromptOpen || settings.viewOnly || !connected}
                      onClick={toggleDuoRailMic}
                    >
                      <span className="omg-duo-rail__icon-wrap">
                        <IconMic off={false} />
                        {dictSnap.listening && (
                          <span className="omg-duo-rail__live-dot" aria-hidden="true" />
                        )}
                      </span>
                      <span className="omg-duo-rail__label">
                        {dictSnap.listening ? t.dictation.listeningShort : t.dictation.micShort}
                      </span>
                    </ChromeButton>
                    <ChromeButton
                      className="omg-duo-rail__btn"
                      aria-label={t.toolbar.viewLabel}
                      aria-pressed={viewRailActive}
                      aria-haspopup="dialog"
                      data-active={viewRailActive ? 'true' : 'false'}
                      title={t.toolbar.viewLabel}
                      disabled={modalPromptOpen}
                      onClick={() => toggleMenu('view')}
                    >
                      <IconView />
                      <span className="omg-duo-rail__label">{t.toolbar.view}</span>
                    </ChromeButton>
                    <ChromeButton
                      className="omg-duo-rail__btn"
                      aria-label={
                        runningTransfers > 0
                          ? t.toolbar.moreActionsRunning(runningTransfers)
                          : t.toolbar.moreActions
                      }
                      aria-pressed={moreRailActive}
                      aria-haspopup="dialog"
                      data-active={moreRailActive ? 'true' : 'false'}
                      title={t.toolbar.moreActions}
                      disabled={modalPromptOpen}
                      onClick={() => toggleMenu('more')}
                    >
                      <span className="omg-duo-rail__icon-wrap">
                        <IconMenu />
                        {runningTransfers > 0 && (
                          <span className="omg-duo-rail__badge">{runningTransfers}</span>
                        )}
                      </span>
                      <span className="omg-duo-rail__label">{t.toolbar.more}</span>
                    </ChromeButton>
                    <ChromeButton
                      className="omg-duo-rail__btn omg-duo-rail__btn--danger"
                      data-confirm={railDisconnectConfirm ? 'true' : 'false'}
                      aria-label={
                        railDisconnectConfirm ? t.toolbar.disconnectConfirm : t.common.close
                      }
                      title={railDisconnectConfirm ? t.toolbar.disconnectConfirm : t.common.close}
                      onClick={() => {
                        if (railDisconnectConfirm) {
                          setRailDisconnectConfirm(false);
                          exit();
                        } else {
                          setRailDisconnectConfirm(true);
                        }
                      }}
                    >
                      <IconPower />
                      <span className="omg-duo-rail__label">
                        {railDisconnectConfirm ? t.toolbar.tapAgain : t.common.close}
                      </span>
                    </ChromeButton>
                  </div>
                </aside>
              )}

              <SheetBackContext.Provider value={menuBack}>
                {menu === 'more' && (
                  <MoreSheet
                    context={moreActionContext}
                    pointerMode={effectiveMode}
                    audioActive={snap.audioStreams > 0}
                    hasFilesystem={transferSnap.filesystems.length > 0}
                    toggles={{
                      naturalScroll: settings.naturalScroll,
                      tapDrag: settings.tapDrag,
                      largeCursor: settings.largeCursor,
                      textInputBar: settings.textInputBar,
                      split,
                      immersive: settings.immersive,
                    }}
                    onToggle={(key, on) => {
                      if (key === 'split') {
                        onSettingsChange({ splitLayout: splitLayoutFor(on, autoSplit) });
                      } else onSettingsChange({ [key]: on });
                    }}
                    onEditToolbar={() => setMenu('toolbar')}
                    quality={settings.quality}
                    audio={settings.audio}
                    viewOnly={settings.viewOnly}
                    sendPastes={settings.sendPastes}
                    reconnectToApply={snap.reconnectToApply}
                    onPerformanceMode={switchPerformanceMode}
                    onQuality={(q) => onSettingsChange({ quality: q })}
                    onAudio={(a) => onSettingsChange({ audio: a })}
                    onReconnect={() => {
                      setMenu(null);
                      controller.reconnect();
                    }}
                    terminal={
                      terminal
                        ? terminalControls(snap.mutableArguments, (n, v) =>
                            controller.setArgument(n, v),
                          )
                        : null
                    }
                    {...(props.sharing ? { onShare: () => setMenu('share') } : {})}
                    {...(settings.pictureInPicture && pipAvailable() && snap.pictureInPictureReady
                      ? {
                          onPictureInPicture: () => {
                            closeMenu();
                            controller.openPictureInPicture();
                          },
                        }
                      : {})}
                    {...(props.onConnectionSettings
                      ? {
                          onConnectionSettings: () => {
                            closeMenu();
                            props.onConnectionSettings?.();
                          },
                        }
                      : {})}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'toolbar' && (
                  <ToolbarEditor
                    items={settings.toolbarItems}
                    style={settings.toolbarStyle}
                    labels={settings.toolbarLabels}
                    context={actionContext}
                    onItems={(items) => {
                      // "Reset to default": follow the defaults again rather than storing
                      // the built-in row as this connection's own choice.
                      if (items === null && props.onUseDefault) followDefaults(['toolbarItems']);
                      else onSettingsChange({ toolbarItems: items });
                    }}
                    onStyle={(s) => onSettingsChange({ toolbarStyle: s })}
                    onLabels={(l) => onSettingsChange({ toolbarLabels: l })}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'files' && (
                  <FilesSheet
                    transfers={controller.transfers}
                    connected={connected}
                    viewOnly={settings.viewOnly}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'clipboard' && (
                  <ClipboardSheet
                    history={clipHistory}
                    terminal={terminal}
                    onSend={sendToRemote}
                    onType={typeText}
                    onCopyToDevice={(text) => {
                      void writeDeviceClipboard(text).then((ok) =>
                        showToast(
                          ok
                            ? sessionStrings.toasts.copiedToDevice
                            : sessionStrings.toasts.copyFailed,
                        ),
                      );
                    }}
                    onReadDevice={async () => {
                      const r = await readDeviceClipboard();
                      if (!r.ok) {
                        showToast(r.reason);
                        return null;
                      }
                      return r.text;
                    }}
                    onClear={() => clipDispatch({ type: 'clear' })}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'share' && props.sharing && (
                  <ShareSheet
                    sharing={props.sharing}
                    tunnelUuid={controller.tunnelUuid()}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'info' && (
                  <InfoSheet
                    title={title}
                    protocol={protocol}
                    isDemo={isDemo}
                    settings={settings}
                    getInfo={controller.getInfo}
                    keepAwake={
                      settings.keepAwake
                        ? t.info.keepAwake[keepAwakeState]
                        : t.info.keepAwakeOffInSettings
                    }
                    mutableArguments={snap.mutableArguments}
                    {...(props.onEditConnection
                      ? { onEditConnection: props.onEditConnection }
                      : {})}
                    onSetArgument={(name, value) => {
                      const ok = controller.setArgument(name, value);
                      showToast(
                        ok
                          ? sessionStrings.toasts.argumentSent
                          : sessionStrings.toasts.argumentLocked,
                      );
                      return ok;
                    }}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'view' && (
                  <ViewMenu
                    zoomResetGesture={settings.gestureZoomReset && effectiveMode !== 'touch'}
                    fitMode={settings.fitMode}
                    matchDeviceSize={settings.matchDeviceSize}
                    protocol={protocol}
                    quality={settings.quality}
                    onPerformanceMode={switchPerformanceMode}
                    onFitMode={(m) => {
                      onSettingsChange({ fitMode: m });
                      showToast(
                        m === settings.fitMode
                          ? t.toasts.viewReset
                          : t.toasts.view(t.fitModes.labels[m].toLowerCase()),
                      );
                      if (m === settings.fitMode) controller.resetZoom();
                    }}
                    onResetZoom={() => {
                      controller.resetZoom();
                      showToast(t.toasts.zoomReset);
                    }}
                    onZoom={(f) => controller.zoomBy(f)}
                    onMatchDeviceSize={(on) => {
                      onSettingsChange({ matchDeviceSize: on });
                      showToast(on ? t.toasts.matchOn : t.toasts.matchOff);
                    }}
                    telemetryHud={settings.telemetryHud}
                    onTelemetryHud={(on) => onSettingsChange({ telemetryHud: on })}
                    crispText={settings.crispText}
                    onCrispText={(mode) => onSettingsChange({ crispText: mode })}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'input' && (
                  <InputMenu
                    settings={settings}
                    touchSupport={snap.touchSupport}
                    overridden={overridden}
                    onChange={onSettingsChange}
                    {...(props.onUseDefault ? { onUseDefault: useDefault } : {})}
                    onEditList={(editor) =>
                      setMenu(
                        editor === 'toolbar'
                          ? 'toolbar'
                          : editor === 'keySets'
                            ? 'keysets'
                            : 'combos',
                      )
                    }
                    summaryContext={{ keySetName: () => keySetName(activeSet) }}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'keypicker' && (
                  <KeySetPicker
                    sets={sets}
                    activeId={activeSet.id}
                    onUse={(id) => chooseSet(id, true)}
                    onManage={() => setMenu('keysets')}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'keysets' && (
                  <KeySetManager
                    library={library}
                    onLibrary={setLibrary}
                    activeId={activeSet.id}
                    onUse={(id) => chooseSet(id)}
                    legacy={legacy}
                    onCombos={() => setMenu('combos')}
                    {...(props.saveTextFile ? { saveFile: props.saveTextFile } : {})}
                    onClose={closeMenu}
                  />
                )}
                {menu === 'combos' && (
                  <ComboMenu
                    combos={library.combos}
                    legacy={settings.customCombos}
                    onRun={runSteps}
                    onLibrary={libraryAction}
                    newId={() => newComboId(library)}
                    onTypeClipboard={typeClipboard}
                    onClose={closeMenu}
                  />
                )}
              </SheetBackContext.Provider>

              {transferSnap.prompts[0] && !prompt && (
                <IncomingFileSheet
                  prompt={transferSnap.prompts[0]}
                  waiting={transferSnap.prompts.length - 1}
                  onAnswer={(accept) => {
                    const pr = transferSnap.prompts[0];
                    if (!pr) return;
                    controller.transfers.answerIncoming(pr.id, accept);
                    if (!accept) showToast(t.files.declined(pr.filename));
                  }}
                />
              )}
              {prompt ? (
                <CredentialSheet
                  title={title}
                  fields={prompt}
                  rememberPolicy={props.credentialMemory?.policy ?? null}
                  onSubmit={(values, remember) => controller.submitCredentials(values, remember)}
                  onCancel={() => {
                    // As the web client: disconnect; the overlay then offers Reconnect.
                    controller.cancelCredentials();
                    nativeHideKeyboard();
                  }}
                />
              ) : snap.quietReconnect ? null : (
                <StatusOverlay
                  phase={snap.phase}
                  title={title}
                  onRetry={() => controller.retry()}
                  onClose={exit}
                />
              )}

              {showLiveDictationPill ? (
                <div
                  className="omg-live-dictation-pill"
                  role="status"
                  aria-live="polite"
                  aria-label={t.screen.dictationLabel}
                >
                  <ChromeButton
                    className="omg-live-dictation-pill__body"
                    data-action="live-pill-expand"
                    aria-label={t.dictation.expandDeck}
                    onClick={() => setDeckState({ keyBarMode: 'hidden', dictationDeckOpen: true })}
                  >
                    <span
                      className="omg-dictation-pill__dot omg-dictation-pill__dot--pulse"
                      aria-hidden="true"
                    />
                    <span className="omg-live-dictation-pill__text">
                      {dictSnap.pendingStable || dictSnap.pendingVolatile ? (
                        <>
                          {dictSnap.pendingStable && (
                            <span className="omg-live-dictation-pill__stable">
                              {dictSnap.pendingStable}
                            </span>
                          )}
                          {dictSnap.pendingVolatile && (
                            <>
                              {dictSnap.pendingStable && ' '}
                              <span className="omg-live-dictation-pill__volatile">
                                {dictSnap.pendingVolatile}
                              </span>
                            </>
                          )}
                        </>
                      ) : dictSnap.committedText ? (
                        <span className="omg-live-dictation-pill__committed">
                          ✓ {dictSnap.committedText}
                        </span>
                      ) : (
                        <span className="omg-live-dictation-pill__hint">
                          {t.dictation.listeningHint}
                        </span>
                      )}
                    </span>
                  </ChromeButton>
                  <ChromeButton
                    className="omg-live-dictation-pill__stop"
                    data-action="live-pill-stop"
                    aria-label={t.dictation.stopMic}
                    onClick={() => void dictation.stop()}
                  >
                    {t.dictation.listeningShort}
                  </ChromeButton>
                </div>
              ) : snap.dictationPreview.length > 0 ? (
                <div
                  className="omg-dictation-pill"
                  role="status"
                  aria-label={t.screen.dictationLabel}
                >
                  <span className="omg-dictation-pill__dot" aria-hidden="true" />
                  <span className="omg-dictation-pill__text">{snap.dictationPreview}</span>
                </div>
              ) : snap.predictiveEchoText.length > 0 ? (
                <div
                  className="omg-echo-pill"
                  role="status"
                  aria-label={t.screen.predictiveEchoLabel}
                >
                  {snap.predictiveEchoText}
                </div>
              ) : null}

              {snap.viewOnly ||
              snap.reconnectToApply ||
              snap.quietReconnect ||
              snap.showTypePill ||
              snap.microphone !== 'off' ||
              snap.viewers.length > 0 ? (
                <div className="omg-pills">
                  {snap.showTypePill && !snap.keyboardActive ? (
                    <ChromeButton
                      className="omg-pill omg-pill--type"
                      onClick={() => {
                        controller.showKeyboard();
                        nativeShowKeyboard();
                      }}
                    >
                      {t.screen.typePill}
                    </ChromeButton>
                  ) : null}
                  {snap.microphone !== 'off' ? (
                    <ChromeButton
                      className="omg-pill omg-pill--mic"
                      aria-label={t.mic.stop}
                      onClick={toggleMic}
                    >
                      <IconMic off={false} />{' '}
                      {snap.microphone === 'live' ? t.mic.live : t.mic.starting}
                    </ChromeButton>
                  ) : null}
                  {snap.viewers.length > 0 ? (
                    <ChromeButton
                      className="omg-pill omg-pill--viewers"
                      onClick={() =>
                        showToast(
                          t.viewers.list(
                            snap.viewers.map((n) => n || t.viewers.anonymous).join(', '),
                          ),
                        )
                      }
                    >
                      <IconViewers /> {t.viewers.pill(snap.viewers.length)}
                    </ChromeButton>
                  ) : null}
                  {snap.quietReconnect ? (
                    <span className="omg-pill" role="status">
                      {t.screen.resuming}
                    </span>
                  ) : null}
                  {snap.viewOnly ? (
                    <ChromeButton className="omg-pill omg-pill--viewonly" onClick={toggleViewOnly}>
                      <IconEye off={false} /> {t.screen.viewOnlyPill}
                    </ChromeButton>
                  ) : null}
                  {snap.reconnectToApply ? (
                    <ChromeButton className="omg-pill" onClick={() => controller.reconnect()}>
                      {t.screen.reconnectToApply}
                    </ChromeButton>
                  ) : null}
                </div>
              ) : null}

              <div className="omg-toast-region" role="status" aria-live="polite">
                {props.notice && (
                  <div className="omg-toast omg-toast--notice" data-notice="per-connection">
                    <span>{props.notice}</span>
                    <ChromeButton
                      className="omg-btn--small omg-btn--ghost"
                      onClick={() => props.onDismissNotice?.()}
                    >
                      {sessionStrings.toasts.perConnectionDismiss}
                    </ChromeButton>
                  </div>
                )}
                {toast && (
                  <div key={toast.id} className="omg-toast">
                    {toast.text}
                  </div>
                )}
              </div>
            </>
          )}
        </div>
      </div>
    </SheetSwipeContext.Provider>
  );
}

/** − / + font size and colour scheme for terminal sessions, when the server offers them. */
function terminalControls(
  args: readonly { name: string; value: string }[],
  set: (name: string, value: string) => boolean,
): TerminalControls | null {
  const font = args.find((a) => a.name === 'font-size');
  const scheme = args.find((a) => a.name === 'color-scheme');
  if (!font && !scheme) return null;
  return {
    fontSize: font ? parseFontSize(font.value) : null,
    colorScheme: scheme ? scheme.value || 'gray-black' : null,
    onFontStep: (delta) => {
      if (font) set('font-size', String(stepFontSize(parseFontSize(font.value), delta)));
    },
    onNextScheme: () => {
      if (scheme) set('color-scheme', nextColorScheme(scheme.value));
    },
  };
}
