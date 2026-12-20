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
    activeEngine: null,
    engineChoice: 'auto',
    commitMode: 'clause',
    deliveryMode: 'hybrid',
    pasteShortcut: 'auto',
    removeFillers: true,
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
    expect(liveHtml).toMatch(/omg-tool omg-tool--live[^>]*data-action="dictate"/);
    expect(liveHtml).toContain('omg-tool__live-dot');
    expect(liveHtml).toContain('Transcript');
    expect(buildSessionActions(makeActionContext({ dictationListening: true })).dictate.live).toBe(
      true,
    );
    expect(buildSessionActions(makeActionContext({ dictationListening: true })).dictate.label).toBe(
      'Transcript',
    );
  });

  it('wires Duo Right AMOLED Rail Mic quick-toggle with ZERO floating live-transcript overlay and isolated clipboard history', () => {
    expect(sessionScreenSrc).toContain('data-action="duo-dictate"');
    expect(sessionScreenSrc).toContain('onClick={toggleDuoRailMic}');
    expect(sessionScreenSrc).toContain("toggleBottomDeck(s, 'dictate', keyBarVisible)");
    expect(sessionScreenSrc).toContain("toggleBottomDeck(s, 'keys', keyBarVisible)");

    // Floating live-transcript overlay is completely removed in v3.2.0, and the bottom Transcript
    // button purely opens/closes the transcript deck without auto-starting the microphone.
    expect(sessionScreenSrc).not.toContain('omg-live-dictation-pill');
    expect(sessionScreenSrc).not.toContain('showLiveDictationPill');
    expect(sessionScreenSrc).not.toContain('live-pill-expand');
    expect(sessionScreenSrc).not.toContain('live-pill-stop');
    const toggleDictStart = sessionScreenSrc.indexOf('onToggleDictation: () => {');
    const toggleDictEnd = sessionScreenSrc.indexOf('onPaste:', toggleDictStart);
    expect(toggleDictStart).toBeGreaterThan(-1);
    const toggleDictBody = sessionScreenSrc.slice(toggleDictStart, toggleDictEnd);
    expect(toggleDictBody).not.toContain('dictation.start(');
    expect(toggleDictBody).not.toContain('dictation.stop(');

    // Dictation host bridge writes remote clipboard directly without polluting ClipboardHistory.
    const hostStart = sessionScreenSrc.indexOf('dictation.setHost({');
    const hostEnd = sessionScreenSrc.indexOf('});', hostStart);
    expect(hostStart).toBeGreaterThan(-1);
    const hostCode = sessionScreenSrc
      .slice(hostStart, hostEnd)
      .replace(/\/\/[^\n]*/g, '')
      .replace(/\/\*[\s\S]*?\*\//g, '');
    expect(hostCode).toContain('sendClipboard: (text) => controller.sendClipboard(text)');
    expect(hostCode).not.toContain('clipDispatch');
    expect(hostCode).not.toContain('onClipboardSent');
    expect(hostCode).not.toContain('sendClipboardWithHistory');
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
  const indexCss = fs.readFileSync(new URL('../../index.css', import.meta.url), 'utf8');

  it('renders full-width 3-row VoiceOver-safe transcript, Parakeet recovery pill, truthful active engine, and Hybrid/Paste/Type cycle', () => {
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

    // 1. Live listening with Green committed + Orange refining + Gray spoken text; NO aria-live on viewport.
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
    expect(liveHtml).not.toContain('aria-live');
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

    // Errors render in role="alert" without putting aria-live on the scrollable transcript.
    const errorHtml = renderDeck(makeSnapshot({ error: 'Microphone unavailable' }));
    expect(errorHtml).toContain('role="alert"');
    expect(errorHtml).toContain('Microphone unavailable');
    expect(errorHtml).not.toContain('aria-live');

    // 2. Dead-end Parakeet recovery: selecting Parakeet without a downloaded model shows 1-tap Switch to Apple.
    const missingParakeetHtml = renderDeck(
      makeSnapshot({
        parakeetSupported: true,
        parakeetDownloaded: false,
        engineChoice: 'parakeet',
        resolvedEngine: 'parakeet',
      }),
    );
    expect(missingParakeetHtml).toContain('data-action="dictate-switch-apple"');
    expect(missingParakeetHtml).toContain('Switch to Apple');

    // 3. No manual Apple vs Parakeet switcher clutter in Row 2 when Parakeet is downloaded
    // (Auto mode automatically uses live Parakeet TDT v3 once downloaded in Settings).
    const readyHtml = renderDeck(
      makeSnapshot({
        parakeetSupported: true,
        parakeetDownloaded: true,
        engineChoice: 'auto',
        resolvedEngine: 'parakeet',
        activeEngine: 'parakeet',
      }),
    );
    expect(readyHtml).not.toContain('data-action="dictate-engine"');
    expect(readyHtml).not.toContain('data-action="dictate-switch-apple"');

    // 4. Delivery pill renders Hybrid, Paste, and Type cleanly.
    const hybridHtml = renderDeck(makeSnapshot({ deliveryMode: 'hybrid' }));
    expect(hybridHtml).toContain('data-delivery="hybrid"');
    expect(hybridHtml).toContain('>Hybrid<');
    const pasteHtml = renderDeck(makeSnapshot({ deliveryMode: 'paste' }));
    expect(pasteHtml).toContain('data-delivery="paste"');
    expect(pasteHtml).toContain('>Paste<');
    const typeHtml = renderDeck(makeSnapshot({ deliveryMode: 'type' }));
    expect(typeHtml).toContain('data-delivery="type"');
    expect(typeHtml).toContain('>Type<');
  });

  it('SessionScreen.css contains ZERO visibility: visible rules, ZERO floating pill rules, and uses theme-aware WCAG AA tokens', () => {
    const cssWithoutComments = css.replace(/\/\*[\s\S]*?\*\//g, '');
    expect(cssWithoutComments.match(/visibility\s*:\s*visible/i)).toBeNull();
    expect(css).toContain('.omg-dictdeck');
    expect(css).toContain('var(--omg-dict-committed');
    expect(css).toContain('var(--omg-dict-stable');
    expect(css).toContain('.omg-duo-rail__btn--live');

    // Floating live-transcript pill & dead v3.0.0 CSS must be pruned completely.
    expect(css).not.toContain('.omg-live-dictation-pill');
    expect(css).not.toContain('.omg-dictdeck__mic');
    expect(css).not.toContain('.omg-dictdeck__meter');
    expect(css).not.toContain('.omg-dictdeck__actions');
    expect(css).not.toContain('.omg-dictdeck__icon-btn');
    expect(css).not.toContain('.omg-dictdeck__dl-inline');
    expect(css).not.toContain('.omg-dictdeck__engine-group');

    // Theme tokens in index.css provide WCAG AA contrast in both light and dark themes.
    expect(indexCss).toContain('--omg-dict-committed: #047857;');
    expect(indexCss).toContain('--omg-dict-stable: #9a3412;');
    expect(indexCss).toContain('--omg-dict-committed: #34d399;');
    expect(indexCss).toContain('--omg-dict-stable: #fbbf24;');
  });
});
