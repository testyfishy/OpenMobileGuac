import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import type {
  DictationEvent,
  DictationStatus,
  OmgDictationPlugin,
} from '../../core/dictation/plugin.ts';
import {
  DictationController,
  toggleBottomDeck,
  type BottomDeckState,
  type DictationSnapshot,
} from './DictationController.ts';
import { DictationDeck } from './DictationDeck.tsx';
import sessionScreenSrc from './SessionScreen.tsx?raw';
import {
  DUO_RAIL_DEDUPED_IDS,
  buildSessionActions,
  type SessionActionContext,
} from './sessionActions.tsx';
import { Toolbar, type ToolbarProps } from './Toolbar.tsx';

const noop = () => undefined;

function makeActionContext(overrides: Partial<SessionActionContext> = {}): SessionActionContext {
  return {
    pointerMode: 'trackpad',
    keyboardActive: false,
    keyBarVisible: true,
    dictationOpen: false,
    dictationListening: false,
    dictationAvailable: true,
    audioMuted: false,
    viewOnly: false,
    showCtrlAltDel: true,
    canMinimize: true,
    pasteHint: 'Send clipboard',
    runningTransfers: 0,
    onTogglePointerMode: noop,
    onToggleKeyboard: noop,
    onToggleKeyBar: noop,
    onToggleDictation: noop,
    onPaste: noop,
    onTypeClipboard: noop,
    onView: noop,
    onZoomReset: noop,
    onZoom: noop,
    onCombos: noop,
    onKeySets: noop,
    onCtrlAltDel: noop,
    onClipboard: noop,
    onFiles: noop,
    onToggleAudio: noop,
    onToggleViewOnly: noop,
    onOptions: noop,
    onInfo: noop,
    onMinimize: noop,
    onDisconnect: noop,
    ...overrides,
  };
}

function renderToolbar(overrides: Partial<ToolbarProps> = {}): string {
  return renderToStaticMarkup(
    <Toolbar
      style="dock-bottom"
      labels="auto"
      expanded
      onExpandedChange={noop}
      context={makeActionContext()}
      items={null}
      onOpenMore={noop}
      onActivity={noop}
      {...overrides}
    />,
  );
}

interface MockDictationHarness {
  readonly plugin: OmgDictationPlugin;
  readonly emit: (event: DictationEvent) => void;
  setStatus: (patch: Partial<DictationStatus>) => void;
  setStopText: (text: string) => void;
  readonly calls: string[];
}

function createMockDictationPlugin(initial: Partial<DictationStatus> = {}): MockDictationHarness {
  const listeners = new Set<(event: DictationEvent) => void>();
  const calls: string[] = [];
  let stopText = '';
  let status: DictationStatus = {
    supported: true,
    platform: 'ios',
    engines: ['apple', 'parakeet'],
    defaultEngine: 'apple',
    state: 'idle',
    microphonePermission: 'granted',
    speechPermission: 'granted',
    parakeetSupported: true,
    parakeetDownloaded: false,
    parakeetDownloading: false,
    parakeetProgress: 0,
    parakeetSizeMb: 600,
    ...initial,
  };

  const emit = (event: DictationEvent) => {
    for (const fn of listeners) fn(event);
  };

  const plugin: OmgDictationPlugin = {
    async getStatus() {
      return status;
    },
    async requestPermissions(opts) {
      calls.push(`requestPermissions:${opts?.engine ?? 'auto'}`);
      return { microphone: status.microphonePermission, speech: status.speechPermission };
    },
    async prepareModel() {
      calls.push('prepareModel:parakeet');
      status = {
        ...status,
        parakeetDownloading: true,
        parakeetPhase: 'downloading',
        parakeetProgress: 0.42,
      };
      emit({ type: 'downloadProgress', engine: 'parakeet', progress: 0.42, phase: 'downloading' });
      status = {
        ...status,
        parakeetDownloading: false,
        parakeetDownloaded: true,
        parakeetPhase: 'ready',
        parakeetProgress: 1,
      };
      emit({ type: 'downloadProgress', engine: 'parakeet', progress: 1, phase: 'ready' });
      return status;
    },
    async deleteModel() {
      calls.push('deleteModel:parakeet');
      status = {
        ...status,
        parakeetDownloaded: false,
        parakeetDownloading: false,
        parakeetProgress: 0,
        parakeetPhase: undefined,
      };
      return status;
    },
    async start(opts) {
      calls.push(`start:${opts.engine}`);
      status = { ...status, state: 'listening', activeEngine: opts.engine };
      emit({ type: 'state', state: 'listening', engine: opts.engine });
      return { started: true, engine: opts.engine };
    },
    async stop() {
      calls.push('stop');
      status = { ...status, state: 'idle', activeEngine: undefined };
      emit({ type: 'state', state: 'idle' });
      return { text: stopText };
    },
    async cancel() {
      calls.push('cancel');
      status = { ...status, state: 'idle', activeEngine: undefined };
      emit({ type: 'state', state: 'idle' });
    },
    async addListener(_name, fn) {
      listeners.add(fn);
      return {
        async remove() {
          listeners.delete(fn);
        },
      };
    },
  };

  return {
    plugin,
    emit,
    calls,
    setStatus: (patch) => {
      status = { ...status, ...patch };
    },
    setStopText: (text) => {
      stopText = text;
    },
  };
}

function makeSnapshot(overrides: Partial<DictationSnapshot> = {}): DictationSnapshot {
  return {
    supported: true,
    platform: 'ios',
    engines: ['apple', 'parakeet'],
    resolvedEngine: 'apple',
    engineChoice: 'auto',
    commitMode: 'clause',
    deliveryMode: 'paste',
    autoEnter: false,
    state: 'idle',
    listening: false,
    rms: 0,
    microphonePermission: 'granted',
    speechPermission: 'granted',
    parakeetSupported: true,
    parakeetDownloaded: false,
    parakeetDownloading: false,
    parakeetProgress: 0,
    parakeetPhase: null,
    parakeetSizeMb: 600,
    committedText: '',
    pendingStable: '',
    pendingVolatile: '',
    fullText: '',
    clauseCount: 0,
    error: null,
    ...overrides,
  };
}

describe('v3.0.0 DictationDeck ↔ Keys mutual exclusion & toggle-to-close', () => {
  it('swaps Keys and DictationDeck cleanly and supports toggle-to-close for both', () => {
    const initial: BottomDeckState = { keyBarMode: 'auto', dictationDeckOpen: false };

    // Opening Dictate closes Keys and opens DictationDeck.
    const dictOpen = toggleBottomDeck(initial, 'dictate', true);
    expect(dictOpen).toEqual({ keyBarMode: 'hidden', dictationDeckOpen: true });

    // Tapping Dictate again closes DictationDeck (toggle-to-close).
    const dictClosed = toggleBottomDeck(dictOpen, 'dictate', false);
    expect(dictClosed).toEqual({ keyBarMode: 'hidden', dictationDeckOpen: false });

    // Opening Keys while DictationDeck is open closes DictationDeck and shows Keys.
    const keysSwapped = toggleBottomDeck(dictOpen, 'keys', false);
    expect(keysSwapped).toEqual({ keyBarMode: 'shown', dictationDeckOpen: false });

    // Tapping Keys again hides Keys (toggle-to-close).
    const keysClosed = toggleBottomDeck(keysSwapped, 'keys', true);
    expect(keysClosed).toEqual({ keyBarMode: 'hidden', dictationDeckOpen: false });
  });

  it('includes Dictate in the default bottom toolbar right after Keys and highlights listening state', () => {
    const duoHtml = renderToolbar({ hideMore: true, hiddenIds: DUO_RAIL_DEDUPED_IDS });
    const actionsInOrder = [...duoHtml.matchAll(/data-action="([^"]+)"/g)].map((m) => m[1]);
    expect(actionsInOrder).toEqual(['pointer', 'keyboard', 'extra-keys', 'dictate', 'paste']);

    const liveHtml = renderToolbar({
      context: makeActionContext({ dictationListening: true, dictationOpen: false }),
    });
    expect(liveHtml).toMatch(/omg-tool omg-tool--on omg-tool--live[^>]*data-action="dictate"/);
    expect(liveHtml).toContain('omg-tool__live-dot');
    expect(buildSessionActions(makeActionContext({ dictationListening: true })).dictate.live).toBe(
      true,
    );
  });

  it('wires Duo Right AMOLED Rail Mic quick-toggle and floating live-transcript pill in SessionScreen', () => {
    expect(sessionScreenSrc).toContain('data-action="duo-dictate"');
    expect(sessionScreenSrc).toContain('onClick={toggleDuoRailMic}');
    expect(sessionScreenSrc).toContain("toggleBottomDeck(s, 'dictate', keyBarVisible)");
    expect(sessionScreenSrc).toContain("toggleBottomDeck(s, 'keys', keyBarVisible)");
    // Floating pill appears when listening and DictationDeck is closed (0% vertical screen lost).
    expect(sessionScreenSrc).toContain('className="omg-live-dictation-pill"');
    expect(sessionScreenSrc).toContain('data-action="live-pill-expand"');
    expect(sessionScreenSrc).toContain('data-action="live-pill-stop"');
    expect(sessionScreenSrc).toContain(
      "const showLiveDictationPill =\n    (dictSnap.listening || dictSnap.state === 'finalizing') && !dictationDeckVisible;",
    );
  });
});

describe('v3.0.0 DictationController end-to-end clause delivery', () => {
  it('delivers clauses serially via Smart Paste (Ctrl+V for desktop, Ctrl+Shift+V for terminals) without clipboard collision', async () => {
    const events: string[] = [];
    let isTerminal = false;
    let nowMs = 1000;
    const mock = createMockDictationPlugin();

    const ctrl = new DictationController({
      plugin: mock.plugin,
      commitMode: 'clause',
      deliveryMode: 'paste',
      autoEnter: false,
      pasteDelayMs: 1,
      postPasteSettleMs: 1,
      now: () => nowMs,
      sleep: async () => {
        await Promise.resolve();
      },
      host: {
        isConnected: () => true,
        isViewOnly: () => false,
        isTerminal: () => isTerminal,
        sendClipboard: (text) => {
          events.push(`clip:${text}`);
          return true;
        },
        pressShortcut: (combo) => {
          events.push(`shortcut:${combo}`);
        },
        typeText: (text) => {
          events.push(`type:${text}`);
        },
        pressEnter: () => {
          events.push('enter');
        },
      },
    });

    const started = await ctrl.start();
    expect(started).toBe(true);
    expect(ctrl.getSnapshot().listening).toBe(true);

    // Emit two rapid confirmed sentences in sequence.
    mock.emit({
      type: 'partial',
      engine: 'apple',
      confirmed: 'First sentence.',
      volatile: 'Second',
      fullText: 'First sentence. Second',
    });
    nowMs = 1100;
    mock.emit({
      type: 'partial',
      engine: 'apple',
      confirmed: 'First sentence. Second sentence.',
      volatile: 'tail words',
      fullText: 'First sentence. Second sentence. tail words',
    });

    await ctrl.flushDeliveryQueue();
    // Serialized queue guarantees clip1 -> Ctrl+V -> clip2 -> Ctrl+V (zero overwrite race!).
    expect(events).toEqual([
      'clip:First sentence.',
      'shortcut:Ctrl+V',
      'clip: Second sentence.',
      'shortcut:Ctrl+V',
    ]);

    // Switch to SSH terminal + Auto-Enter and stop mic -> flushes tail with Ctrl+Shift+V + Enter!
    isTerminal = true;
    ctrl.setAutoEnter(true);
    mock.setStopText('First sentence. Second sentence. tail words');
    await ctrl.stop();
    await ctrl.flushDeliveryQueue();

    expect(events).toEqual([
      'clip:First sentence.',
      'shortcut:Ctrl+V',
      'clip: Second sentence.',
      'shortcut:Ctrl+V',
      'clip: tail words',
      'shortcut:Ctrl+Shift+V',
      'enter',
    ]);
    expect(ctrl.getSnapshot().listening).toBe(false);
    ctrl.dispose();
  });

  it('supports Type keystroke delivery mode and respects viewOnly guard', async () => {
    const typed: string[] = [];
    let viewOnly = false;
    const mock = createMockDictationPlugin();

    const ctrl = new DictationController({
      plugin: mock.plugin,
      commitMode: 'clause',
      deliveryMode: 'type',
      autoEnter: true,
      host: {
        isConnected: () => true,
        isViewOnly: () => viewOnly,
        isTerminal: () => false,
        sendClipboard: () => true,
        pressShortcut: noop,
        typeText: (text) => typed.push(text),
        pressEnter: () => typed.push('<Enter>'),
      },
    });

    await ctrl.start();
    mock.emit({
      type: 'partial',
      engine: 'apple',
      confirmed: 'Typed directly.',
      volatile: '',
      fullText: 'Typed directly.',
    });
    await ctrl.flushDeliveryQueue();
    expect(typed).toEqual(['Typed directly.']);

    // Stopping with autoEnter sends Enter even when all clauses were already committed!
    mock.setStopText('Typed directly.');
    await ctrl.stop();
    await ctrl.flushDeliveryQueue();
    expect(typed).toEqual(['Typed directly.', '<Enter>']);

    // View-only blocks starting dictation.
    viewOnly = true;
    expect(await ctrl.start()).toBe(false);
    ctrl.dispose();
  });

  it('tracks Parakeet download progress and switches active engine when ready', async () => {
    const mock = createMockDictationPlugin({ parakeetSupported: true, parakeetDownloaded: false });
    const ctrl = new DictationController({
      plugin: mock.plugin,
      host: {
        isConnected: () => true,
        isViewOnly: () => false,
        isTerminal: () => false,
        sendClipboard: () => true,
        pressShortcut: noop,
        typeText: noop,
        pressEnter: noop,
      },
    });

    await ctrl.refreshStatus();
    expect(ctrl.getSnapshot().parakeetDownloaded).toBe(false);

    await ctrl.downloadParakeet();
    expect(ctrl.getSnapshot().parakeetDownloaded).toBe(true);
    expect(ctrl.getSnapshot().resolvedEngine).toBe('parakeet');

    await ctrl.deleteParakeet();
    expect(ctrl.getSnapshot().parakeetDownloaded).toBe(false);
    expect(ctrl.getSnapshot().resolvedEngine).toBe('apple');
    ctrl.dispose();
  });
});

describe('v3.0.0 DictationDeck UI & SessionScreen.css safety', () => {
  const proc = (
    globalThis as {
      process?: {
        getBuiltinModule?: (id: string) => {
          readFileSync: (path: URL, encoding: 'utf8') => string;
        };
      };
    }
  ).process;
  const fs = proc?.getBuiltinModule?.('node:fs');
  if (!fs) throw new Error('Expected Node >= 22 runtime for CSS contract test');
  const css = fs.readFileSync(new URL('./SessionScreen.css', import.meta.url), 'utf8');

  it('renders full-width 3-row icon-free transcript (Green committed, Orange refining, Gray spoken) without tick marks', () => {
    const renderDeck = (snap: DictationSnapshot) =>
      renderToStaticMarkup(
        <DictationDeck
          snapshot={snap}
          connected
          viewOnly={false}
          onToggleMic={noop}
          onEngineChange={noop}
          onCommitModeChange={noop}
          onDeliveryChange={noop}
          onAutoEnterChange={noop}
        />,
      );

    // 1. Live listening with Green committed + Orange refining + Gray spoken text; zero side icons & zero tick mark.
    const liveHtml = renderDeck(
      makeSnapshot({
        listening: true,
        state: 'listening',
        rms: 0.72,
        committedText: 'First sentence pushed.',
        pendingStable: 'Refining second clause,',
        pendingVolatile: 'still speaking',
        parakeetSupported: true,
        parakeetDownloaded: false,
      }),
    );
    expect(liveHtml).toContain('omg-dictdeck__transcript--live');
    expect(liveHtml).toContain('data-action="dictate-viewport"');
    expect(liveHtml).toContain('First sentence pushed.');
    expect(liveHtml).toContain('omg-dictdeck__committed');
    expect(liveHtml).toContain('omg-dictdeck__stable');
    expect(liveHtml).toContain('omg-dictdeck__volatile');
    expect(liveHtml).not.toContain('✓');
    expect(liveHtml).not.toContain('data-action="dictate-mic"');
    expect(liveHtml).not.toContain('data-action="dictate-send"');
    expect(liveHtml).not.toContain('data-action="dictate-clear"');
    expect(liveHtml).not.toContain('data-action="dictate-download-parakeet"');
    expect(liveHtml).not.toContain('data-action="dictate-delete-parakeet"');

    // 2. When Parakeet IS downloaded via Settings, the Deck offers a clean Apple ↔ Parakeet toggle (no delete icon).
    const readyHtml = renderDeck(
      makeSnapshot({
        parakeetSupported: true,
        parakeetDownloaded: true,
        engineChoice: 'parakeet',
        resolvedEngine: 'parakeet',
      }),
    );
    expect(readyHtml).toContain('Parakeet (Hex)');
    expect(readyHtml).toContain('data-action="dictate-engine"');
    expect(readyHtml).not.toContain('data-action="dictate-delete-parakeet"');
  });

  it('SessionScreen.css contains ZERO visibility: visible rules and styles Gray-Orange-Green 3-row viewport', () => {
    const cssWithoutComments = css.replace(/\/\*[\s\S]*?\*\//g, '');
    expect(cssWithoutComments.match(/visibility\s*:\s*visible/i)).toBeNull();
    expect(css).toContain('.omg-dictdeck');
    expect(css).toContain('color: #34d399;');
    expect(css).toContain('color: #f59e0b;');
    expect(css).toContain('.omg-live-dictation-pill');
    expect(css).toContain('.omg-duo-rail__btn--live');
  });
});
