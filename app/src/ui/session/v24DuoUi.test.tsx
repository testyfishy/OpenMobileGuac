import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import { BUILTIN_KEY_SETS, ESSENTIALS_SET_ID } from '../../session/keys/KeySets.ts';
import { createViewport, scaleOf } from '../../session/viewport/Viewport.ts';
import { KeyBar, type KeyBarProps } from './KeyBar.tsx';
import { splitTabletRails } from './keyBarLayout.ts';
import sessionScreenSrc from './SessionScreen.tsx?raw';
import {
  DUO_RAIL_DEDUPED_IDS,
  activeMenuRootOf,
  buildSessionActions,
  isMenuNavActive,
  toggleMenuNav,
  type MenuNavState,
  type SessionActionContext,
} from './sessionActions.tsx';
import { Toolbar, type ToolbarProps } from './Toolbar.tsx';

const noop = () => undefined;
const OFF_MODS = { Ctrl: 'off', Alt: 'off', Shift: 'off', Super: 'off', AltGr: 'off' } as const;

function makeActionContext(overrides: Partial<SessionActionContext> = {}): SessionActionContext {
  return {
    pointerMode: 'direct',
    keyboardActive: false,
    keyBarVisible: true,
    audioMuted: false,
    viewOnly: false,
    showCtrlAltDel: true,
    canMinimize: true,
    pasteHint: 'Send clipboard',
    runningTransfers: 0,
    onTogglePointerMode: noop,
    onToggleKeyboard: noop,
    onToggleKeyBar: noop,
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

describe('v2.4.0 unified toggle-to-close menu navigation', () => {
  type M = 'view' | 'more' | 'toolbar' | 'input' | 'info' | 'share' | 'keypicker' | 'keysets';

  it('opens on first tap, closes on second tap, and switches directly between top-level menus', () => {
    const closed: MenuNavState<M> = { menu: null, trail: [] };
    const viewOpen = toggleMenuNav(closed, 'view');
    expect(viewOpen).toEqual({ menu: 'view', trail: [] });
    expect(isMenuNavActive(viewOpen, 'view')).toBe(true);
    expect(isMenuNavActive(viewOpen, 'more')).toBe(false);

    // Second tap on View closes it.
    expect(toggleMenuNav(viewOpen, 'view')).toEqual(closed);

    // Tapping More while View is open switches directly to More.
    const moreOpen = toggleMenuNav(viewOpen, 'more');
    expect(moreOpen).toEqual({ menu: 'more', trail: [] });
    expect(isMenuNavActive(moreOpen, 'more')).toBe(true);
    expect(isMenuNavActive(moreOpen, 'view')).toBe(false);

    // Tapping View while More is open switches directly to View.
    expect(toggleMenuNav(moreOpen, 'view')).toEqual({ menu: 'view', trail: [] });
  });

  it('closes the whole stack when tapping the root menu button from any nested sub-sheet', () => {
    for (const sub of ['toolbar', 'input', 'info', 'share'] as const) {
      const nested: MenuNavState<M> = { menu: sub, trail: ['more'] };
      expect(isMenuNavActive(nested, 'more')).toBe(true);
      expect(activeMenuRootOf(nested)).toBe('more');
      // Tapping More again closes the entire menu stack.
      expect(toggleMenuNav(nested, 'more')).toEqual({ menu: null, trail: [] });
      // Tapping View from inside More's sub-sheet switches directly to View with an empty trail.
      expect(toggleMenuNav(nested, 'view')).toEqual({ menu: 'view', trail: [] });
    }

    // Deep 2-level sub-sheet (More -> Options -> KeySets) also closes when tapping More.
    const deep: MenuNavState<M> = { menu: 'keysets', trail: ['more', 'input'] };
    expect(isMenuNavActive(deep, 'more')).toBe(true);
    expect(activeMenuRootOf(deep)).toBe('more');
    expect(toggleMenuNav(deep, 'more')).toEqual({ menu: null, trail: [] });
  });

  it('ignores menu toggles while a non-dismissible modal prompt is open (blocked=true)', () => {
    const closed: MenuNavState<M> = { menu: null, trail: [] };
    expect(toggleMenuNav(closed, 'view', true)).toBe(closed);
    expect(toggleMenuNav(closed, 'more', true)).toBe(closed);

    const open: MenuNavState<M> = { menu: 'view', trail: [] };
    expect(toggleMenuNav(open, 'more', true)).toBe(open);
    expect(toggleMenuNav(open, 'view', true)).toBe(open);
  });
});

describe('v2.4.0 Toolbar pressed states & Duo rail deduplication', () => {
  it('keeps View and More present when Duo rail is absent (phones, iPads, Android)', () => {
    const html = renderToolbar({ hideMore: false, hiddenIds: undefined });
    expect(html).toContain('data-action="pointer"');
    expect(html).toContain('data-action="keyboard"');
    expect(html).toContain('data-action="extra-keys"');
    expect(html).toContain('data-action="paste"');
    expect(html).toContain('data-action="view"');
    expect(html).toContain('omg-tool--more');
  });

  it('omits redundant View and More from the bottom toolbar when Duo rail is active', () => {
    const html = renderToolbar({ hideMore: true, hiddenIds: DUO_RAIL_DEDUPED_IDS });
    expect(html).toContain('data-action="pointer"');
    expect(html).toContain('data-action="keyboard"');
    expect(html).toContain('data-action="extra-keys"');
    expect(html).toContain('data-action="paste"');
    expect(html).not.toContain('data-action="view"');
    expect(html).not.toContain('omg-tool--more');
  });

  it('highlights active menu buttons as pressed across Toolbar and SessionActions', () => {
    const viewHtml = renderToolbar({
      context: makeActionContext({ activeMenu: 'view' }),
      moreActive: false,
    });
    expect(viewHtml).toMatch(
      /omg-tool omg-tool--on[^>]*aria-pressed="true"[^>]*data-action="view"/,
    );
    expect(viewHtml).toMatch(/class="omg-btn omg-tool omg-tool--more"[^>]*aria-pressed="false"/);

    const moreHtml = renderToolbar({
      context: makeActionContext({ activeMenu: 'more' }),
      moreActive: true,
    });
    expect(moreHtml).toMatch(
      /class="omg-btn omg-tool omg-tool--more omg-tool--on"[^>]*aria-pressed="true"/,
    );
    expect(moreHtml).toMatch(
      /class="omg-btn omg-tool"[^>]*aria-pressed="false"[^>]*data-action="view"/,
    );

    // Every sheet-opening action in buildSessionActions reflects activeMenu cleanly.
    expect(buildSessionActions(makeActionContext({ activeMenu: 'combos' })).combos.pressed).toBe(
      true,
    );
    expect(
      buildSessionActions(makeActionContext({ activeMenu: 'clipboard' })).clipboard.pressed,
    ).toBe(true);
    expect(buildSessionActions(makeActionContext({ activeMenu: 'files' })).files.pressed).toBe(
      true,
    );
    expect(buildSessionActions(makeActionContext({ activeMenu: 'input' })).options.pressed).toBe(
      true,
    );
    expect(buildSessionActions(makeActionContext({ activeMenu: 'info' })).info.pressed).toBe(true);
    expect(
      buildSessionActions(makeActionContext({ activeMenu: 'keypicker' }))['key-sets'].pressed,
    ).toBe(true);
    expect(
      buildSessionActions(makeActionContext({ activeMenu: 'keysets' }))['key-sets'].pressed,
    ).toBe(true);
  });
});

describe('v2.4.0 2-row deck key-set switcher & SessionScreen.css layout rules', () => {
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

  it('wires Duo rail View/More toggle-to-close, active state, dedupe, and inner-landscape bottom alignment in SessionScreen', () => {
    expect(sessionScreenSrc).toContain("onClick={() => toggleMenu('view')}");
    expect(sessionScreenSrc).toContain("onClick={() => toggleMenu('more')}");
    expect(sessionScreenSrc).toContain('aria-pressed={viewRailActive}');
    expect(sessionScreenSrc).toContain("data-active={viewRailActive ? 'true' : 'false'}");
    expect(sessionScreenSrc).toContain('aria-pressed={moreRailActive}');
    expect(sessionScreenSrc).toContain("data-active={moreRailActive ? 'true' : 'false'}");
    expect(sessionScreenSrc).toContain("hideMore={duoRail !== 'none'}");
    expect(sessionScreenSrc).toContain("duoPosture === 'inner-landscape'\n        ? 'bottom'");
    expect(sessionScreenSrc).toContain("onPickSet: () => toggleMenu('keypicker')");
    // P2 #12: non-dismissible CredentialSheet / IncomingFileSheet prompts guard Duo rail & toggleMenu.
    expect(sessionScreenSrc).toContain(
      'const modalPromptOpen = promptOpen || transferSnap.prompts.length > 0;',
    );
    expect(sessionScreenSrc).toContain('toggleMenuNav(nav, target, modalPromptOpen)');
    expect(sessionScreenSrc.match(/disabled=\{modalPromptOpen\}/g)).toHaveLength(2);
  });

  it('renders full "Editing / navigation" label inside the 2-row tablet/Duo deck switcher', () => {
    const essentials = BUILTIN_KEY_SETS.find((s) => s.id === ESSENTIALS_SET_ID);
    const split = splitTabletRails(essentials?.rows ?? [], false);
    const html = renderToStaticMarkup(
      <KeyBar
        modifiers={OFF_MODS as KeyBarProps['modifiers']}
        layout={essentials?.rows ?? []}
        tabletDeck
        railGroups={[...split.right, ...split.left]}
        onKey={noop}
        onModifier={noop}
        onCombo={noop}
        setName="Editing / navigation"
        onNextSet={noop}
        onPickSet={noop}
      />,
    );
    expect(html).toContain('omg-keybar--tablet-deck');
    expect(html).toContain('omg-key omg-key--set');
    expect(html).toContain('<span class="omg-key__set-name">Editing / navigation</span>');
  });

  it('styles the 2-row deck set switcher as tall, stacked, word-wrapped with zero ellipsis while keeping single-row phone bar intact', () => {
    // Base phone single-row switcher stays nowrap + ellipsis.
    expect(css).toMatch(
      /\.omg-key__set-name\s*\{[^}]*text-overflow:\s*ellipsis;[^}]*white-space:\s*nowrap;/,
    );

    // 2-row tablet/Duo deck stretches pinned switcher vertically and wraps text with zero ellipsis.
    expect(css).toMatch(
      /\.omg-keybar--tablet-deck\s+\.omg-keybar__pinned\s*\{[^}]*align-self:\s*stretch;[^}]*display:\s*flex;[^}]*align-items:\s*stretch;/,
    );
    expect(css).toMatch(
      /\.omg-keybar--tablet-deck\s+\.omg-key--set\s*\{[^}]*flex-direction:\s*column;[^}]*align-self:\s*stretch;[^}]*min-height:\s*62px;/,
    );
    expect(css).toMatch(
      /\.omg-keybar--tablet-deck\s+\.omg-key__set-name\s*\{[^}]*white-space:\s*normal;[^}]*overflow:\s*visible;[^}]*text-overflow:\s*clip;[^}]*max-width:\s*none;/,
    );

    // P1 #9: compact pinned hide-kb/collapse icon buttons in tablet/Duo decks (never eat 248px horizontally),
    // and Duo outer cover screen keeps its 36x36 icon-only switcher centered without stretching to 76px tall.
    expect(css).toMatch(
      /\.omg-keybar--tablet-deck\s+\.omg-key--hide-kb,\s*\.omg-keybar--tablet-deck\s+\.omg-key--collapse\s*\{[^}]*min-width:\s*40px;[^}]*width:\s*40px;[^}]*padding:\s*4px;/,
    );
    expect(css).toMatch(
      /\.omg-session\[data-duo-posture='outer'\]\s+\.omg-keybar--tablet-deck\s+\.omg-keybar__pinned\s*\{[^}]*flex-direction:\s*column;[^}]*align-items:\s*center;/,
    );
    expect(css).toMatch(
      /\.omg-session\[data-duo-posture='outer'\]\s+\.omg-keybar--tablet-deck\s+\.omg-key--set\s*\{[^}]*flex-direction:\s*row;[^}]*align-self:\s*center;[^}]*height:\s*36px;[^}]*min-height:\s*36px;/,
    );
  });

  it('keeps dismissible wide centered menu sheets clear of docked top/bottom toolbars and highlights active Duo rail buttons', () => {
    expect(css).toContain(".omg-duo-rail__btn[data-active='true']");
    expect(css).toMatch(
      /\.omg-session\[data-toolbar='dock-bottom'\]\[data-keyboard='closed'\]\s+\.omg-sheet-layer:not\(\.omg-sheet-layer--card\):not\(:has\(>\s*\.omg-sheet--prompt\)\)\s*\{[^}]*bottom:\s*max\(var\(--_kb\),\s*var\(--omg-dock-bottom,\s*0px\)\);/,
    );
    expect(css).toMatch(
      /\.omg-session\[data-toolbar='dock-top'\]\s+\.omg-sheet-layer:not\(\.omg-sheet-layer--card\):not\(:has\(>\s*\.omg-sheet--prompt\)\)\s*\{[^}]*top:\s*var\(--omg-dock-top,\s*0px\);/,
    );
  });

  it('applies Tier 2 iPhone Duo inner-landscape +19 pt expansion with -3px rail clearance and zero corner clip', () => {
    expect(css).toMatch(
      /\.omg-session\[data-duo-posture='inner-landscape'\]\[data-duo-rail='right'\]\s*\{[^}]*--omg-duo-rail-w:\s*max\(58px,\s*calc\(env\(safe-area-inset-right,\s*0px\)\s*-\s*3px\)\);/,
    );
    expect(css).toMatch(
      /\.omg-session\[data-duo-posture='inner-landscape'\]\[data-duo-rail='left'\]\s*\{[^}]*--omg-duo-rail-w:\s*max\(58px,\s*calc\(env\(safe-area-inset-left,\s*0px\)\s*-\s*3px\)\);/,
    );
    expect(css).toMatch(/\.omg-duo-rail--right\s*\{[^}]*width:\s*var\(--omg-duo-rail-w/);
    expect(css).toMatch(/\.omg-duo-rail--left\s*\{[^}]*width:\s*var\(--omg-duo-rail-w/);
    expect(css).toMatch(
      /\.omg-session\[data-duo-posture='inner-landscape'\]\s+\.omg-safe-probe\s*\{[^}]*padding-top:\s*0;[^}]*padding-right:\s*0;[^}]*padding-bottom:\s*6px;[^}]*padding-left:\s*0;/,
    );
    expect(css).toContain(
      ".omg-session[data-duo-rail='right']:not([data-duo-posture='inner-landscape']) .omg-safe-probe",
    );
    expect(css).toContain(
      ".omg-session[data-duo-rail='left']:not([data-duo-posture='inner-landscape']) .omg-safe-probe",
    );

    // Quantitative Tier 2 check on iPhone Duo inner-landscape (951 x 669 pt, 79 pt right safe area, 128 pt dock).
    const before = createViewport({
      remote: { width: 1920, height: 1080 },
      screen: { width: 951 - 79, height: 669 },
      insets: { top: 8, right: 8, bottom: 128, left: 8 },
      alignY: 'center',
      mode: 'fit-screen',
    });
    const after = createViewport({
      remote: { width: 1920, height: 1080 },
      screen: { width: 951 - (79 - 3), height: 669 },
      insets: { top: 0, right: 0, bottom: 128 + 6, left: 0 },
      alignY: 'bottom',
      mode: 'fit-screen',
    });
    const beforeW = before.remote.width * scaleOf(before);
    const afterW = after.remote.width * scaleOf(after);
    const areaGainPct = ((afterW * afterW) / (beforeW * beforeW) - 1) * 100;
    expect(afterW - beforeW).toBeGreaterThanOrEqual(19);
    expect(afterW - beforeW).toBeCloseTo(19, 4);
    expect(areaGainPct).toBeGreaterThan(4.4);
    // Top-left corner sits >31 pt below the curved top glass bezel with zero corner clipping.
    expect(after.offsetY).toBeGreaterThan(31);
  });
});
