import type { PluginListenerHandle } from '@capacitor/core';
import {
  getNativeDictationPlugin,
  hasNativeDictation,
  type DictationEngine,
  type DictationEvent,
  type DictationModelPhase,
  type DictationPermission,
  type DictationStartOptions,
  type DictationState,
  type DictationStatus,
  type OmgDictationPlugin,
} from '../../core/dictation/plugin.ts';
import {
  ClauseCommitter,
  type DictationCommitMode,
} from '../../session/dictation/ClauseCommitter.ts';
import {
  cleanDictationText,
  parseWordRemappings,
  type WordRemappingRule,
} from '../../session/dictation/HexTextCleaner.ts';
import { PASTE_KEY_DELAY_MS, pasteShortcut } from './sendPaste.ts';
import { sessionStrings } from './sessionStrings.ts';

export type DictationEngineChoice = 'auto' | 'apple' | 'parakeet';
export type DictationDeliveryMode = 'hybrid' | 'paste' | 'type';
export type DictationPasteShortcut = 'auto' | 'ctrl-v' | 'ctrl-shift-v' | 'meta-v';

export interface DictationHostBridge {
  readonly isConnected: () => boolean;
  readonly isViewOnly: () => boolean;
  readonly isTerminal: () => boolean;
  readonly sendClipboard: (text: string) => boolean;
  readonly pressShortcut: (combo: string) => void;
  readonly typeText: (text: string) => void;
  readonly pressEnter: () => void;
  readonly onClipboardSent?: (text: string) => void;
  readonly onNotify?: (message: string) => void;
}

export interface DictationControllerOptions {
  /** Injectable plugin for unit tests; defaults to native `OmgDictation` or Web Speech fallback. */
  readonly plugin?: OmgDictationPlugin | null;
  readonly host?: DictationHostBridge;
  readonly engineChoice?: DictationEngineChoice;
  readonly commitMode?: DictationCommitMode;
  readonly deliveryMode?: DictationDeliveryMode;
  readonly pasteShortcut?: DictationPasteShortcut;
  readonly removeFillers?: boolean;
  readonly wordRemappings?: string;
  readonly autoEnter?: boolean;
  /** Interval for silence/stability clause checks (default 250 ms). */
  readonly tickIntervalMs?: number;
  /** Delay between writing remote clipboard and sending paste shortcut (default `PASTE_KEY_DELAY_MS`). */
  readonly pasteDelayMs?: number;
  /** Settle gap after pressing paste shortcut before the next queued clause writes clipboard. */
  readonly postPasteSettleMs?: number;
  readonly now?: () => number;
  readonly sleep?: (ms: number) => Promise<void>;
}

export interface DictationSnapshot {
  readonly supported: boolean;
  readonly platform: 'ios' | 'android' | 'web';
  readonly engines: readonly DictationEngine[];
  readonly resolvedEngine: DictationEngine;
  readonly activeEngine: DictationEngine | null;
  readonly engineChoice: DictationEngineChoice;
  readonly commitMode: DictationCommitMode;
  readonly deliveryMode: DictationDeliveryMode;
  readonly pasteShortcut: DictationPasteShortcut;
  readonly removeFillers: boolean;
  readonly autoEnter: boolean;
  readonly state: DictationState;
  readonly listening: boolean;
  readonly rms: number;
  readonly microphonePermission: DictationPermission;
  readonly speechPermission: DictationPermission;
  readonly parakeetSupported: boolean;
  readonly parakeetDownloaded: boolean;
  readonly parakeetDownloading: boolean;
  readonly parakeetProgress: number;
  readonly parakeetPhase: DictationModelPhase | null;
  readonly parakeetSizeMb: number;
  readonly committedText: string;
  readonly pendingStable: string;
  readonly pendingVolatile: string;
  readonly fullText: string;
  readonly clauseCount: number;
  readonly error: string | null;
}

export type BottomKeyBarMode = 'auto' | 'shown' | 'hidden';

export interface BottomDeckState {
  readonly keyBarMode: BottomKeyBarMode;
  readonly dictationDeckOpen: boolean;
}

/**
 * Pure mutual-exclusion + unified toggle-to-close transition for the bottom deck slot
 * (`Keys` ↔ `Dictate`). Opening `Dictate` closes `Keys`; opening `Keys` closes `Dictate`
 * (without stopping active dictation — callers keep recording alive with the floating pill).
 */
export function toggleBottomDeck(
  state: BottomDeckState,
  target: 'keys' | 'dictate',
  keyBarCurrentlyVisible: boolean,
): BottomDeckState {
  if (target === 'dictate') {
    if (state.dictationDeckOpen) {
      return { ...state, dictationDeckOpen: false };
    }
    return { keyBarMode: 'hidden', dictationDeckOpen: true };
  }
  if (keyBarCurrentlyVisible) {
    return { keyBarMode: 'hidden', dictationDeckOpen: false };
  }
  return { keyBarMode: 'shown', dictationDeckOpen: false };
}

const DEFAULT_TICK_MS = 250;
const DEFAULT_POST_PASTE_SETTLE_MS = 40;
const DEFAULT_PARAKEET_SIZE_MB = 600;
const HYBRID_DIRECT_TYPE_MAX_LEN = 60;
const PRINTABLE_ASCII_SINGLE_LINE_RE = /^[\x20-\x7E]+$/;

function resolvePasteShortcutCombo(mode: DictationPasteShortcut, isTerminal: boolean): string {
  switch (mode) {
    case 'ctrl-v':
      return 'Ctrl+V';
    case 'ctrl-shift-v':
      return 'Ctrl+Shift+V';
    case 'meta-v':
      return 'Meta+V';
    case 'auto':
    default:
      return pasteShortcut(isTerminal);
  }
}

function shouldUseDirectType(mode: DictationDeliveryMode, text: string): boolean {
  if (mode === 'type') return true;
  if (mode === 'paste') return false;
  return text.length <= HYBRID_DIRECT_TYPE_MAX_LEN && PRINTABLE_ASCII_SINGLE_LINE_RE.test(text);
}

const UNSUPPORTED_STATUS: DictationStatus = {
  supported: false,
  platform: 'web',
  engines: [],
  defaultEngine: 'web',
  state: 'idle',
  microphonePermission: 'unsupported',
  speechPermission: 'unsupported',
  parakeetSupported: false,
  parakeetDownloaded: false,
  parakeetDownloading: false,
  parakeetProgress: 0,
  parakeetSizeMb: DEFAULT_PARAKEET_SIZE_MB,
};

interface BrowserSpeechRecognitionAlternative {
  readonly transcript: string;
}

interface BrowserSpeechRecognitionResult {
  readonly isFinal: boolean;
  readonly length: number;
  readonly [index: number]: BrowserSpeechRecognitionAlternative | undefined;
}

interface BrowserSpeechRecognitionEvent {
  readonly results: {
    readonly length: number;
    readonly [index: number]: BrowserSpeechRecognitionResult | undefined;
  };
}

interface BrowserSpeechRecognitionErrorEvent {
  readonly error?: string;
  readonly message?: string;
}

interface BrowserSpeechRecognition {
  continuous: boolean;
  interimResults: boolean;
  lang: string;
  onresult: ((event: BrowserSpeechRecognitionEvent) => void) | null;
  onerror: ((event: BrowserSpeechRecognitionErrorEvent) => void) | null;
  onend: (() => void) | null;
  onstart: (() => void) | null;
  start(): void;
  stop(): void;
  abort(): void;
}

type BrowserSpeechRecognitionCtor = new () => BrowserSpeechRecognition;

function getWebSpeechCtor(): BrowserSpeechRecognitionCtor | null {
  if (typeof window === 'undefined') return null;
  const w = window as unknown as {
    SpeechRecognition?: BrowserSpeechRecognitionCtor;
    webkitSpeechRecognition?: BrowserSpeechRecognitionCtor;
  };
  return w.SpeechRecognition ?? w.webkitSpeechRecognition ?? null;
}

/** Browser Web Speech API fallback implementing `OmgDictationPlugin` for desktop dev & web. */
export function createWebSpeechDictationPlugin(): OmgDictationPlugin {
  const Ctor = getWebSpeechCtor();
  const listeners = new Set<(event: DictationEvent) => void>();
  let recognition: BrowserSpeechRecognition | null = null;
  let state: DictationState = 'idle';
  let lastFullText = '';
  let cancelled = false;
  let stopResolver: ((value: { text: string }) => void) | null = null;

  const emit = (event: DictationEvent) => {
    for (const fn of listeners) fn(event);
  };

  const makeStatus = (): DictationStatus => ({
    supported: Ctor !== null,
    platform: 'web',
    engines: Ctor !== null ? ['web'] : [],
    defaultEngine: 'web',
    ...(state !== 'idle' ? { activeEngine: 'web' as const } : {}),
    state,
    microphonePermission: Ctor !== null ? 'granted' : 'unsupported',
    speechPermission: Ctor !== null ? 'granted' : 'unsupported',
    parakeetSupported: false,
    parakeetDownloaded: false,
    parakeetDownloading: false,
    parakeetProgress: 0,
    parakeetSizeMb: DEFAULT_PARAKEET_SIZE_MB,
  });

  return {
    async getStatus() {
      return makeStatus();
    },
    async requestPermissions() {
      const perm: DictationPermission = Ctor !== null ? 'granted' : 'unsupported';
      return { microphone: perm, speech: perm };
    },
    async prepareModel() {
      return makeStatus();
    },
    async deleteModel() {
      return makeStatus();
    },
    async start(options: DictationStartOptions) {
      if (!Ctor) {
        emit({
          type: 'error',
          code: 'unsupported',
          message: sessionStrings.dictation.unsupportedHint,
          recoverable: false,
        });
        return { started: false, engine: 'web' };
      }
      if (recognition) {
        try {
          recognition.abort();
        } catch {
          // Ignore stale abort error.
        }
        recognition = null;
      }
      cancelled = false;
      lastFullText = '';
      state = 'starting';
      emit({ type: 'state', state: 'starting', engine: 'web' });

      const rec = new Ctor();
      rec.continuous = true;
      rec.interimResults = true;
      if (options.locale) rec.lang = options.locale;

      rec.onstart = () => {
        state = 'listening';
        emit({ type: 'state', state: 'listening', engine: 'web' });
      };

      rec.onresult = (event) => {
        if (cancelled) return;
        const confirmedParts: string[] = [];
        const volatileParts: string[] = [];
        for (let i = 0; i < event.results.length; i++) {
          const res = event.results[i];
          const text = res?.[0]?.transcript?.trim() ?? '';
          if (!text) continue;
          if (res?.isFinal) confirmedParts.push(text);
          else volatileParts.push(text);
        }
        const confirmed = confirmedParts.join(' ');
        const volatile = volatileParts.join(' ');
        const fullText = [confirmed, volatile].filter(Boolean).join(' ');
        lastFullText = fullText;
        emit({
          type: 'partial',
          engine: 'web',
          confirmed,
          volatile,
          fullText,
        });
      };

      rec.onerror = (event) => {
        if (cancelled) return;
        const code = event.error ?? 'speech-error';
        if (code === 'no-speech' || code === 'aborted') return;
        emit({
          type: 'error',
          code,
          message: event.message || code,
          recoverable: code !== 'not-allowed' && code !== 'service-not-allowed',
        });
      };

      rec.onend = () => {
        recognition = null;
        const finalText = lastFullText;
        state = 'idle';
        emit({ type: 'state', state: 'idle', engine: 'web' });
        if (!cancelled && finalText.length > 0) {
          emit({ type: 'final', engine: 'web', text: finalText });
        }
        if (stopResolver) {
          const resolve = stopResolver;
          stopResolver = null;
          resolve({ text: cancelled ? '' : finalText });
        }
      };

      recognition = rec;
      try {
        rec.start();
        state = 'listening';
        emit({ type: 'state', state: 'listening', engine: 'web' });
        return { started: true, engine: 'web' };
      } catch (err) {
        recognition = null;
        state = 'idle';
        emit({ type: 'state', state: 'idle', engine: 'web' });
        emit({
          type: 'error',
          code: 'start-failed',
          message: err instanceof Error ? err.message : String(err),
          recoverable: true,
        });
        return { started: false, engine: 'web' };
      }
    },
    async stop() {
      const rec = recognition;
      if (!rec) {
        state = 'idle';
        emit({ type: 'state', state: 'idle', engine: 'web' });
        return { text: lastFullText };
      }
      state = 'finalizing';
      emit({ type: 'state', state: 'finalizing', engine: 'web' });
      return new Promise<{ text: string }>((resolve) => {
        stopResolver = resolve;
        try {
          rec.stop();
        } catch {
          stopResolver = null;
          recognition = null;
          state = 'idle';
          emit({ type: 'state', state: 'idle', engine: 'web' });
          resolve({ text: lastFullText });
        }
      });
    },
    async cancel() {
      cancelled = true;
      const rec = recognition;
      recognition = null;
      state = 'idle';
      lastFullText = '';
      if (rec) {
        try {
          rec.abort();
        } catch {
          // Ignore abort error.
        }
      }
      if (stopResolver) {
        const resolve = stopResolver;
        stopResolver = null;
        resolve({ text: '' });
      }
      emit({ type: 'state', state: 'idle', engine: 'web' });
    },
    async addListener(_eventName, listenerFunc) {
      listeners.add(listenerFunc);
      return {
        async remove() {
          listeners.delete(listenerFunc);
        },
      };
    },
  };
}

function resolveEngineForStatus(
  choice: DictationEngineChoice,
  status: DictationStatus,
): DictationEngine {
  if (choice === 'parakeet' && status.parakeetSupported) {
    return 'parakeet';
  }
  if (choice === 'apple' && status.engines.includes('apple')) {
    return 'apple';
  }
  // In Auto mode on iOS, automatically upgrade to live Parakeet TDT v3 once downloaded in Settings.
  if (choice === 'auto' && status.parakeetSupported && status.parakeetDownloaded) {
    return 'parakeet';
  }
  return status.defaultEngine;
}

const defaultSleep = (ms: number): Promise<void> =>
  new Promise((resolve) => {
    setTimeout(resolve, ms);
  });

const NOOP_HOST: DictationHostBridge = {
  isConnected: () => false,
  isViewOnly: () => true,
  isTerminal: () => false,
  sendClipboard: () => false,
  pressShortcut: () => undefined,
  typeText: () => undefined,
  pressEnter: () => undefined,
};

export class DictationController {
  private readonly plugin: OmgDictationPlugin;
  private host: DictationHostBridge;
  private readonly committer: ClauseCommitter;
  private readonly tickIntervalMs: number;
  private readonly pasteDelayMs: number;
  private readonly postPasteSettleMs: number;
  private readonly now: () => number;
  private readonly sleep: (ms: number) => Promise<void>;

  private status: DictationStatus = UNSUPPORTED_STATUS;
  private engineChoice: DictationEngineChoice;
  private deliveryMode: DictationDeliveryMode;
  private pasteShortcutMode: DictationPasteShortcut;
  private removeFillers: boolean;
  private wordRemappingsRaw: string;
  private parsedRemappings: readonly WordRemappingRule[];
  private autoEnter: boolean;
  private state: DictationState = 'idle';
  private activeEngine: DictationEngine | null = null;
  private rms = 0;
  private error: string | null = null;
  private disposed = false;
  private ignoringFinal = false;
  private enterSentForUtterance = false;
  private deliveredChunkCount = 0;
  private startGen = 0;
  private startInFlight = false;

  private listenerHandle: PluginListenerHandle | null = null;
  private listenerAttached = false;
  private tickTimer: ReturnType<typeof setInterval> | null = null;
  private deliveryQueue: Promise<void> = Promise.resolve();

  private readonly subscribers = new Set<() => void>();
  private snapshot: DictationSnapshot;

  constructor(options: DictationControllerOptions) {
    this.plugin =
      options.plugin !== undefined && options.plugin !== null
        ? options.plugin
        : hasNativeDictation()
          ? getNativeDictationPlugin()
          : createWebSpeechDictationPlugin();
    this.host = options.host ?? NOOP_HOST;
    this.engineChoice = options.engineChoice ?? 'auto';
    this.deliveryMode = options.deliveryMode ?? 'hybrid';
    this.pasteShortcutMode = options.pasteShortcut ?? 'auto';
    this.removeFillers = options.removeFillers ?? true;
    this.wordRemappingsRaw = options.wordRemappings ?? '';
    this.parsedRemappings = parseWordRemappings(this.wordRemappingsRaw);
    this.autoEnter = options.autoEnter ?? false;
    this.tickIntervalMs = options.tickIntervalMs ?? DEFAULT_TICK_MS;
    this.pasteDelayMs = options.pasteDelayMs ?? PASTE_KEY_DELAY_MS;
    this.postPasteSettleMs = options.postPasteSettleMs ?? DEFAULT_POST_PASTE_SETTLE_MS;
    this.now = options.now ?? (() => Date.now());
    this.sleep = options.sleep ?? defaultSleep;
    this.committer = new ClauseCommitter({ mode: options.commitMode ?? 'clause' });
    this.snapshot = this.buildSnapshot();
  }

  subscribe = (listener: () => void): (() => void) => {
    this.subscribers.add(listener);
    return () => {
      this.subscribers.delete(listener);
    };
  };

  getSnapshot = (): DictationSnapshot => this.snapshot;

  /** Bind the live session host bridge (called from an effect to keep render ref-free). */
  setHost(host: DictationHostBridge): void {
    this.host = host;
  }

  /** Attach native/web event listener and refresh plugin status. */
  async refreshStatus(): Promise<DictationStatus> {
    if (this.disposed) return this.status;
    await this.ensureListener();
    try {
      const next = await this.plugin.getStatus();
      if (!this.disposed) {
        this.status = next;
        // P0-1: NEVER clobber an in-flight start or active finalizing transition with `'idle'`.
        const busyTransition =
          this.startInFlight || this.state === 'starting' || this.state === 'finalizing';
        if (!busyTransition || next.state !== 'idle') {
          this.state = next.state;
          if (next.state === 'idle') {
            this.activeEngine = null;
          } else if (next.activeEngine) {
            this.activeEngine = next.activeEngine;
          }
        }
        this.emitChange();
      }
    } catch {
      // Keep last known status when status probe fails.
    }
    return this.status;
  }

  setEngine(choice: DictationEngineChoice): void {
    if (this.engineChoice === choice) return;
    this.engineChoice = choice;
    this.error = null;
    this.emitChange();

    // P1-9: If actively listening and the resolved engine actually changed (and is ready),
    // cleanly restart on the new engine so the UI never lies about what is recording.
    if (this.state === 'listening') {
      const nextEngine = resolveEngineForStatus(choice, this.status);
      const nextReady = nextEngine !== 'parakeet' || this.status.parakeetDownloaded;
      if (nextEngine !== this.activeEngine && nextReady) {
        void this.restartWithNewEngine();
      }
    }
  }

  setCommitMode(mode: DictationCommitMode): void {
    if (this.committer.getMode() === mode) return;
    this.committer.setMode(mode);
    this.emitChange();
  }

  setDeliveryMode(mode: DictationDeliveryMode): void {
    if (this.deliveryMode === mode) return;
    this.deliveryMode = mode;
    this.emitChange();
  }

  setPasteShortcut(mode: DictationPasteShortcut): void {
    if (this.pasteShortcutMode === mode) return;
    this.pasteShortcutMode = mode;
    this.emitChange();
  }

  setRemoveFillers(enabled: boolean): void {
    if (this.removeFillers === enabled) return;
    this.removeFillers = enabled;
    this.emitChange();
  }

  setWordRemappings(raw: string): void {
    if (this.wordRemappingsRaw === raw) return;
    this.wordRemappingsRaw = raw;
    this.parsedRemappings = parseWordRemappings(raw);
    this.emitChange();
  }

  setAutoEnter(enabled: boolean): void {
    if (this.autoEnter === enabled) return;
    this.autoEnter = enabled;
    this.emitChange();
  }

  /** Clear the preview buffer and error state. */
  clear(): void {
    this.committer.reset();
    this.error = null;
    this.enterSentForUtterance = false;
    this.deliveredChunkCount = 0;
    this.emitChange();
  }

  /** Start on-device listening and streaming clauses to the remote host. */
  async start(): Promise<boolean> {
    if (this.disposed) return false;
    if (this.startInFlight || this.state === 'listening' || this.state === 'starting') return true;
    if (this.host.isViewOnly()) {
      this.failStart(sessionStrings.dictation.viewOnlyHint);
      return false;
    }
    if (!this.host.isConnected()) {
      this.failStart(sessionStrings.dictation.notConnectedHint);
      return false;
    }

    const gen = ++this.startGen;
    this.startInFlight = true;
    this.ignoringFinal = false;
    this.enterSentForUtterance = false;
    this.deliveredChunkCount = 0;
    this.error = null;
    this.rms = 0;
    this.state = 'starting';
    this.emitChange();

    const isStale = () => this.disposed || gen !== this.startGen;

    try {
      await this.ensureListener();
      if (isStale()) return false;
      await this.refreshStatus();
      if (isStale()) return false;

      if (!this.status.supported) {
        this.startInFlight = false;
        this.state = 'idle';
        this.activeEngine = null;
        this.failStart(sessionStrings.dictation.unsupportedHint);
        return false;
      }

      const engine = resolveEngineForStatus(this.engineChoice, this.status);
      if (engine === 'parakeet' && !this.status.parakeetDownloaded) {
        this.startInFlight = false;
        this.state = 'idle';
        this.activeEngine = null;
        this.failStart(sessionStrings.dictation.parakeetNotDownloaded);
        return false;
      }

      const needsMic = this.status.microphonePermission !== 'granted';
      const needsSpeech = engine === 'apple' && this.status.speechPermission !== 'granted';
      if (needsMic || needsSpeech) {
        try {
          const perm = await this.plugin.requestPermissions({ engine });
          if (isStale()) return false;
          this.status = {
            ...this.status,
            microphonePermission: perm.microphone,
            speechPermission: perm.speech,
          };
          if (perm.microphone !== 'granted' || (engine === 'apple' && perm.speech !== 'granted')) {
            this.startInFlight = false;
            this.state = 'idle';
            this.activeEngine = null;
            this.failStart(sessionStrings.dictation.permissionDenied);
            return false;
          }
        } catch (err) {
          if (isStale()) return false;
          this.startInFlight = false;
          this.state = 'idle';
          this.activeEngine = null;
          this.failStart(
            err instanceof Error ? err.message : sessionStrings.dictation.permissionDenied,
          );
          return false;
        }
      }

      this.committer.reset();
      this.emitChange();

      try {
        const res = await this.plugin.start({ engine });
        if (isStale()) {
          if (res.started) {
            void this.plugin.cancel().catch(() => undefined);
          }
          return false;
        }
        if (!res.started) {
          this.startInFlight = false;
          this.state = 'idle';
          this.activeEngine = null;
          this.stopTickTimer();
          this.emitChange();
          return false;
        }
        this.startInFlight = false;
        this.activeEngine = res.engine ?? engine;
        this.state = 'listening';
        this.startTickTimer();
        this.emitChange();
        return true;
      } catch (err) {
        if (isStale()) return false;
        this.startInFlight = false;
        this.state = 'idle';
        this.activeEngine = null;
        this.stopTickTimer();
        this.failStart(err instanceof Error ? err.message : String(err));
        return false;
      }
    } finally {
      if (gen === this.startGen) {
        this.startInFlight = false;
      }
    }
  }

  /** Stop listening and flush any remaining uncommitted clause to the remote host. */
  async stop(): Promise<void> {
    return this.stopInternal(false);
  }

  private async stopInternal(suppressAutoEnter: boolean): Promise<void> {
    const wasInFlight = this.startInFlight;
    if (!wasInFlight && this.state === 'idle') return;
    this.startGen++;
    this.startInFlight = false;
    const wasStarting = wasInFlight || this.state === 'starting';
    this.stopTickTimer();
    this.state = 'finalizing';
    this.rms = 0;
    this.emitChange();

    let finalText: string | undefined;
    try {
      if (wasStarting) {
        await this.plugin.cancel();
      } else {
        const res = await this.plugin.stop();
        if (res && typeof res.text === 'string' && res.text.length > 0) {
          finalText = res.text;
        }
      }
    } catch {
      // Fall back to last buffered transcript on stop error.
    }

    if (!this.ignoringFinal && !wasStarting) {
      const delta = this.committer.flushAll(finalText);
      const allowAutoEnter = !suppressAutoEnter && this.autoEnter;
      if (delta !== null) {
        const delivered = this.enqueueDelivery(delta, allowAutoEnter);
        if (delivered && allowAutoEnter) {
          this.enterSentForUtterance = true;
        } else if (
          !delivered &&
          allowAutoEnter &&
          !this.enterSentForUtterance &&
          this.deliveredChunkCount > 0
        ) {
          this.enterSentForUtterance = true;
          this.enqueueEnterOnly();
        }
      } else if (allowAutoEnter && !this.enterSentForUtterance && this.deliveredChunkCount > 0) {
        this.enterSentForUtterance = true;
        this.enqueueEnterOnly();
      }
    }

    this.state = 'idle';
    this.activeEngine = null;
    this.rms = 0;
    this.emitChange();
  }

  private async restartWithNewEngine(): Promise<void> {
    await this.stopInternal(true);
    if (this.disposed || this.ignoringFinal) return;
    await this.start();
  }

  /** Abort listening without delivering any uncommitted tail. */
  async cancel(): Promise<void> {
    this.startGen++;
    this.startInFlight = false;
    this.ignoringFinal = true;
    this.stopTickTimer();
    this.state = 'idle';
    this.activeEngine = null;
    this.rms = 0;
    this.emitChange();
    try {
      await this.plugin.cancel();
    } catch {
      // Ignore cancel failure.
    }
  }

  private failStart(message: string): void {
    this.error = message;
    this.host.onNotify?.(message);
    this.emitChange();
  }

  /** Manually flush any pending uncommitted text to the remote host right now. */
  sendNow(): boolean {
    if (!this.host.isConnected() || this.host.isViewOnly()) return false;
    const delta = this.committer.flushAll();
    if (delta === null) return false;
    const delivered = this.enqueueDelivery(delta, this.autoEnter);
    if (delivered && this.autoEnter) {
      this.enterSentForUtterance = true;
    }
    this.emitChange();
    return delivered;
  }

  /** Download and compile the on-device Parakeet TDT v3 CoreML model (iOS). */
  async downloadParakeet(): Promise<boolean> {
    if (this.disposed) return false;
    await this.ensureListener();
    this.error = null;
    this.status = {
      ...this.status,
      parakeetDownloading: true,
      parakeetPhase: 'listing',
      parakeetProgress: 0,
    };
    this.emitChange();
    try {
      const next = await this.plugin.prepareModel({ engine: 'parakeet' });
      if (!this.disposed) {
        this.status = next;
        if (next.parakeetDownloaded) {
          this.engineChoice = 'parakeet';
        }
        this.emitChange();
        return next.parakeetDownloaded;
      }
      return false;
    } catch (err) {
      if (!this.disposed) {
        this.status = {
          ...this.status,
          parakeetDownloading: false,
          parakeetPhase: undefined,
        };
        this.error = err instanceof Error ? err.message : String(err);
        this.host.onNotify?.(this.error);
        this.emitChange();
      }
      return false;
    }
  }

  /** Delete the local Parakeet model cache to reclaim storage. */
  async deleteParakeet(): Promise<boolean> {
    if (this.disposed) return false;
    await this.ensureListener();
    this.error = null;
    try {
      const next = await this.plugin.deleteModel({ engine: 'parakeet' });
      if (!this.disposed) {
        this.status = next;
        if (this.engineChoice === 'parakeet' && !next.parakeetDownloaded) {
          this.engineChoice = 'apple';
        }
        this.emitChange();
        return !next.parakeetDownloaded;
      }
      return false;
    } catch (err) {
      if (!this.disposed) {
        this.error = err instanceof Error ? err.message : String(err);
        this.host.onNotify?.(this.error);
        this.emitChange();
      }
      return false;
    }
  }

  /** Trigger a deterministic stability/silence tick (public for testing and timer). */
  tick(nowMs?: number): void {
    if (this.disposed || this.state !== 'listening') return;
    const prev = this.committer.getSnapshot();
    const delta = this.committer.tick(nowMs ?? this.now());
    if (delta !== null) {
      this.enterSentForUtterance = false;
      this.enqueueDelivery(delta, false);
      this.emitChange();
      return;
    }
    // P1-7: Emit change when pendingVolatile promotes to pendingStable (Gray -> Orange after 450 ms).
    const next = this.committer.getSnapshot();
    if (
      next.pendingStable !== prev.pendingStable ||
      next.pendingVolatile !== prev.pendingVolatile
    ) {
      this.emitChange();
    }
  }

  /** Await completion of all currently queued host clipboard/keystroke deliveries. */
  flushDeliveryQueue(): Promise<void> {
    return this.deliveryQueue;
  }

  /** Clean up listeners, timers, and active microphone capture. */
  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.startGen++;
    this.startInFlight = false;
    this.stopTickTimer();
    if (this.state !== 'idle') {
      this.ignoringFinal = true;
      this.state = 'idle';
      this.activeEngine = null;
      void this.plugin.cancel().catch(() => undefined);
    }
    const handle = this.listenerHandle;
    this.listenerHandle = null;
    this.listenerAttached = false;
    if (handle) {
      void handle.remove().catch(() => undefined);
    }
    this.subscribers.clear();
  }

  private async ensureListener(): Promise<void> {
    if (this.listenerAttached || this.disposed) return;
    this.listenerAttached = true;
    try {
      const handle = await this.plugin.addListener('dictation', (event) => {
        this.handleEvent(event);
      });
      if (this.disposed) {
        void handle.remove().catch(() => undefined);
      } else {
        this.listenerHandle = handle;
      }
    } catch {
      this.listenerAttached = false;
    }
  }

  private handleEvent(event: DictationEvent): void {
    if (this.disposed) return;
    switch (event.type) {
      case 'partial': {
        if (this.ignoringFinal) return;
        const delta = this.committer.update(
          {
            ...(event.segmentId !== undefined ? { segmentId: event.segmentId } : {}),
            confirmed: event.confirmed,
            volatile: event.volatile,
            fullText: event.fullText,
            ...(event.isFinal !== undefined ? { isFinal: event.isFinal } : {}),
          },
          this.now(),
        );
        if (delta !== null) {
          this.enterSentForUtterance = false;
          this.enqueueDelivery(delta, false);
        }
        this.emitChange();
        break;
      }
      case 'final': {
        if (this.ignoringFinal) return;
        const delta = this.committer.flushAll(event.text);
        if (delta !== null) {
          const delivered = this.enqueueDelivery(delta, this.autoEnter);
          if (delivered && this.autoEnter) {
            this.enterSentForUtterance = true;
          }
        }
        this.emitChange();
        break;
      }
      case 'level': {
        // P1-7: Update RMS silently without emitting React re-renders at 12.5 Hz.
        this.rms = Math.max(0, Math.min(1, Number.isFinite(event.rms) ? event.rms : 0));
        break;
      }
      case 'state': {
        if (this.startInFlight && event.state === 'idle') {
          break;
        }
        this.state = event.state;
        if (event.state === 'listening') {
          if (event.engine) {
            this.activeEngine = event.engine;
          }
          this.startTickTimer();
        } else if (event.state === 'idle') {
          this.stopTickTimer();
          this.activeEngine = null;
          this.rms = 0;
        }
        this.emitChange();
        break;
      }
      case 'downloadProgress': {
        const progress = Math.max(0, Math.min(1, event.progress));
        this.status = {
          ...this.status,
          parakeetDownloading: event.phase !== 'ready',
          parakeetDownloaded: event.phase === 'ready' ? true : this.status.parakeetDownloaded,
          parakeetProgress: progress,
          parakeetPhase: event.phase,
        };
        this.emitChange();
        break;
      }
      case 'modelState': {
        // P2-4: Reflect live Parakeet download/delete changes emitted from Settings immediately.
        this.status = {
          ...this.status,
          parakeetDownloaded: event.downloaded,
          parakeetDownloading: event.downloading,
          ...(event.sizeMb !== undefined ? { parakeetSizeMb: event.sizeMb } : {}),
          ...(event.downloaded
            ? { parakeetProgress: 1, parakeetPhase: 'ready' as const }
            : !event.downloading
              ? { parakeetProgress: 0, parakeetPhase: undefined }
              : {}),
        };
        if (!event.downloaded && this.engineChoice === 'parakeet') {
          this.engineChoice = this.status.engines.includes('apple') ? 'apple' : 'auto';
        }
        this.emitChange();
        break;
      }
      case 'error': {
        this.error = event.message;
        if (event.recoverable === false) {
          this.state = 'idle';
          this.activeEngine = null;
          this.stopTickTimer();
          this.rms = 0;
          this.host.onNotify?.(event.message);
        }
        this.emitChange();
        break;
      }
    }
  }

  private startTickTimer(): void {
    if (this.tickTimer !== null) return;
    this.tickTimer = setInterval(() => {
      this.tick();
    }, this.tickIntervalMs);
  }

  private stopTickTimer(): void {
    if (this.tickTimer === null) return;
    clearInterval(this.tickTimer);
    this.tickTimer = null;
  }

  private enqueueDelivery(delta: string, isFinalFlush: boolean): boolean {
    const cleaned = cleanDictationText(delta, {
      removeFillers: this.removeFillers,
      remappings: this.parsedRemappings,
    });
    if (cleaned.length === 0) return false;

    this.deliveredChunkCount += 1;
    const mode = this.deliveryMode;
    const shortcutMode = this.pasteShortcutMode;
    const sendEnter = isFinalFlush && this.autoEnter;
    this.deliveryQueue = this.deliveryQueue
      .then(async () => {
        if (this.disposed || !this.host.isConnected() || this.host.isViewOnly()) return;
        if (shouldUseDirectType(mode, cleaned)) {
          this.host.typeText(cleaned);
        } else {
          const sent = this.host.sendClipboard(cleaned);
          if (!sent) return;
          this.host.onClipboardSent?.(cleaned);
          await this.sleep(this.pasteDelayMs);
          if (this.disposed || !this.host.isConnected() || this.host.isViewOnly()) return;
          this.host.pressShortcut(resolvePasteShortcutCombo(shortcutMode, this.host.isTerminal()));
          if (this.postPasteSettleMs > 0) {
            await this.sleep(this.postPasteSettleMs);
          }
        }
        if (sendEnter && !this.disposed && this.host.isConnected() && !this.host.isViewOnly()) {
          this.host.pressEnter();
        }
      })
      .catch(() => undefined);
    return true;
  }

  private enqueueEnterOnly(): void {
    this.deliveryQueue = this.deliveryQueue
      .then(async () => {
        if (this.disposed || !this.host.isConnected() || this.host.isViewOnly()) return;
        this.host.pressEnter();
      })
      .catch(() => undefined);
  }

  private buildSnapshot(): DictationSnapshot {
    const cs = this.committer.getSnapshot();
    return {
      supported: this.status.supported,
      platform: this.status.platform,
      engines: this.status.engines,
      resolvedEngine: resolveEngineForStatus(this.engineChoice, this.status),
      activeEngine: this.activeEngine,
      engineChoice: this.engineChoice,
      commitMode: this.committer.getMode(),
      deliveryMode: this.deliveryMode,
      pasteShortcut: this.pasteShortcutMode,
      removeFillers: this.removeFillers,
      autoEnter: this.autoEnter,
      state: this.state,
      listening: this.state === 'listening' || this.state === 'starting',
      rms: this.rms,
      microphonePermission: this.status.microphonePermission,
      speechPermission: this.status.speechPermission,
      parakeetSupported: this.status.parakeetSupported,
      parakeetDownloaded: this.status.parakeetDownloaded,
      parakeetDownloading: this.status.parakeetDownloading,
      parakeetProgress: this.status.parakeetProgress,
      parakeetPhase: this.status.parakeetPhase ?? null,
      parakeetSizeMb: this.status.parakeetSizeMb ?? DEFAULT_PARAKEET_SIZE_MB,
      committedText: cs.committedText,
      pendingStable: cs.pendingStable,
      pendingVolatile: cs.pendingVolatile,
      fullText: cs.fullText,
      clauseCount: cs.clauseCount,
      error: this.error,
    };
  }

  private emitChange(): void {
    this.snapshot = this.buildSnapshot();
    for (const fn of this.subscribers) fn();
  }
}
