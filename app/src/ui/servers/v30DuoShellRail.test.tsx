import { isValidElement, type ReactElement, type ReactNode } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';
import appSrc from '../../App.tsx?raw';
import duoShellRailSrc from './DuoShellRail.tsx?raw';
import { LaunchContext, type LaunchApi } from '../launch/LaunchContext.ts';
import { NavContext, type NavApi } from '../nav/NavContext.ts';
import { initialNavState } from '../nav/navigation.ts';
import type { AppServices } from '../services/AppServices.ts';
import { ProfilesVersionContext, ServicesContext, SettingsContext } from '../services/context.ts';
import { SessionsContext, type SessionsApi } from '../sessions/SessionsContext.ts';
import { DEFAULT_APP_SETTINGS, type AppSettings } from '../settings/settingsModel.ts';
import { setActiveLocale, strings } from '../strings.ts';
import {
  DuoShellRail,
  detectDuoShellRailSide,
  resolveDuoShellRailSide,
  type DuoShellRailProps,
} from './DuoShellRail.tsx';
import { ServersScreen } from './ServersScreen.tsx';

const proc = (
  globalThis as {
    process?: {
      getBuiltinModule?: (id: string) => {
        readFileSync: (path: URL, encoding: 'utf8') => string;
      };
    };
  }
).process;
const nodeFs = proc?.getBuiltinModule?.('node:fs');
if (!nodeFs) throw new Error('Expected Node >= 22 runtime for CSS contract test');
const indexCssSrc = nodeFs.readFileSync(new URL('../../index.css', import.meta.url), 'utf8');

vi.mock('./useServers.ts', async (importOriginal) => {
  const actual = await importOriginal<typeof import('./useServers.ts')>();
  return {
    ...actual,
    useSavedProfiles: () => ({ profiles: [], reload: () => undefined }),
    useShareProfiles: () => [],
  };
});

interface ButtonElementProps {
  readonly 'data-rail-action'?: string;
  readonly 'aria-label'?: string;
  readonly 'aria-pressed'?: boolean;
  readonly title?: string;
  readonly onClick?: () => void;
  readonly children?: ReactNode;
}

function collectButtons(
  node: ReactNode,
  out: ReactElement<ButtonElementProps>[] = [],
): ReactElement<ButtonElementProps>[] {
  if (Array.isArray(node)) {
    for (const child of node) collectButtons(child, out);
    return out;
  }
  if (!isValidElement(node)) return out;
  const el = node as ReactElement<ButtonElementProps>;
  if (el.type === 'button') out.push(el);
  if (el.props.children !== undefined) collectButtons(el.props.children, out);
  return out;
}

function renderServersScreen({
  hideGlobalActions,
  theme = 'light',
}: {
  hideGlobalActions?: boolean;
  theme?: AppSettings['theme'];
}): string {
  const services = {
    profiles: {
      list: async () => [],
      listRecents: async () => [],
      getThumbnail: async () => undefined,
      move: async () => undefined,
    },
    kv: {
      get: async () => null,
      set: async () => undefined,
      remove: async () => undefined,
    },
    shares: {
      list: () => [],
      onChange: () => () => undefined,
      remove: () => undefined,
    },
    auth: {
      logout: async () => undefined,
    },
    lock: {
      isLocked: () => false,
    },
    tls: {},
    devServer: null,
  } as unknown as AppServices;

  const nav = {
    state: initialNavState(),
    push: () => undefined,
    back: () => undefined,
    replace: () => undefined,
    open: () => undefined,
    reset: () => undefined,
    addBackInterceptor: () => () => undefined,
  } as unknown as NavApi;

  const sessions = {
    state: { sessions: [], activeId: null },
    open: () => undefined,
    closeServer: () => undefined,
  } as unknown as SessionsApi;

  const launch = {
    request: () => undefined,
    take: () => undefined,
    peek: () => undefined,
  } as unknown as LaunchApi;

  const settings: AppSettings = { ...DEFAULT_APP_SETTINGS, theme };

  return renderToStaticMarkup(
    <ServicesContext.Provider value={services}>
      <SettingsContext.Provider value={{ settings, update: () => undefined }}>
        <ProfilesVersionContext.Provider value={{ version: 0, bump: () => undefined }}>
          <LaunchContext.Provider value={launch}>
            <SessionsContext.Provider value={sessions}>
              <NavContext.Provider value={nav}>
                <ServersScreen
                  {...(hideGlobalActions !== undefined ? { hideGlobalActions } : {})}
                />
              </NavContext.Provider>
            </SessionsContext.Provider>
          </LaunchContext.Provider>
        </ProfilesVersionContext.Provider>
      </SettingsContext.Provider>
    </ServicesContext.Provider>,
  );
}

describe('v3.0.0 Duo shell rail detection (resolveDuoShellRailSide & detectDuoShellRailSide)', () => {
  it('activates on iPhone Duo unfolded inner display with wide asymmetric right or left system column', () => {
    expect(resolveDuoShellRailSide('duo-inner', { left: 0, right: 86 })).toBe('right');
    expect(resolveDuoShellRailSide('duo-inner', { left: 86, right: 0 })).toBe('left');
    // Boundary at DUO_RAIL_MIN_INSET (40px).
    expect(resolveDuoShellRailSide('duo-inner', { left: 0, right: 40 })).toBe('right');
    expect(resolveDuoShellRailSide('duo-inner', { left: 0, right: 39 })).toBe('none');

    // Full detection: Duo inner landscape (951x669) and portrait (669x951).
    expect(
      detectDuoShellRailSide(
        { width: 951, height: 669 },
        'inner',
        { width: 951, height: 669 },
        { left: 0, right: 86 },
      ),
    ).toBe('right');
    expect(
      detectDuoShellRailSide(
        { width: 951, height: 669 },
        'inner',
        { width: 951, height: 669 },
        { left: 86, right: 0 },
      ),
    ).toBe('left');
    expect(
      detectDuoShellRailSide(
        { width: 669, height: 951 },
        'inner',
        { width: 669, height: 951 },
        { left: 0, right: 86 },
      ),
    ).toBe('right');
    // Geometric fallback before native bridge initializes ('unknown').
    expect(
      detectDuoShellRailSide(
        { width: 951, height: 669 },
        'unknown',
        { width: 951, height: 669 },
        { left: 0, right: 86 },
      ),
    ).toBe('right');
  });

  it('never activates on iPhone Duo outer cover screen, standard iPhones, iPads, or Android devices', () => {
    // Duo outer cover screen must stay 100% unchanged even when it has a side system column.
    expect(resolveDuoShellRailSide('duo-outer', { left: 0, right: 86 })).toBe('none');
    expect(
      detectDuoShellRailSide(
        { width: 466, height: 678 },
        'outer',
        { width: 466, height: 678 },
        { left: 0, right: 86 },
      ),
    ).toBe('none');

    // Standard iPhone portrait & landscape (symmetric safe areas).
    expect(
      detectDuoShellRailSide(
        { width: 393, height: 852 },
        'none',
        { width: 393, height: 852 },
        { left: 0, right: 0 },
      ),
    ).toBe('none');
    expect(
      detectDuoShellRailSide(
        { width: 852, height: 393 },
        'none',
        { width: 852, height: 393 },
        { left: 59, right: 59 },
      ),
    ).toBe('none');

    // iPad full-screen & 50/50 Split View (native 'none' or physical tablet screen >= 740).
    expect(
      detectDuoShellRailSide(
        { width: 1366, height: 1024 },
        'none',
        { width: 1366, height: 1024 },
        { left: 0, right: 86 },
      ),
    ).toBe('none');
    expect(
      detectDuoShellRailSide(
        { width: 678, height: 1024 },
        'unknown',
        { width: 1366, height: 1024 },
        { left: 0, right: 86 },
      ),
    ).toBe('none');

    // Android tablet / book foldable without wide asymmetric side system inset.
    expect(
      detectDuoShellRailSide(
        { width: 1280, height: 800 },
        'unknown',
        { width: 1280, height: 800 },
        { left: 0, right: 0 },
      ),
    ).toBe('none');
    expect(
      detectDuoShellRailSide(
        { width: 951, height: 669 },
        'inner',
        { width: 951, height: 669 },
        { left: 0, right: 0 },
      ),
    ).toBe('none');
  });
});

describe('v3.0.0 DuoShellRail component rendering, handlers & styling', () => {
  function makeProps(overrides: Partial<DuoShellRailProps> = {}): DuoShellRailProps {
    return {
      side: 'right',
      dark: false,
      onOpenDirectVnc: vi.fn(),
      onOpenShareLink: vi.fn(),
      onToggleTheme: vi.fn(),
      onOpenSettings: vi.fn(),
      onAddServer: vi.fn(),
      ...overrides,
    };
  }

  it('renders all 5 global shell buttons with accessible labels, titles, and pressed states', () => {
    const html = renderToStaticMarkup(
      <DuoShellRail
        {...makeProps({
          side: 'right',
          dark: false,
          settingsActive: true,
        })}
      />,
    );

    expect(html).toContain('class="duo-shell-rail duo-shell-rail--right"');
    expect(html).toContain('data-duo-shell-rail="right"');
    expect(html).toContain('data-rail-action="direct-vnc"');
    expect(html).toContain(`aria-label="${strings.servers.directVnc}"`);
    expect(html).toContain(`title="${strings.servers.directVnc}"`);
    expect(html).toContain('data-rail-action="share-link"');
    expect(html).toContain(`aria-label="${strings.servers.openShareLink}"`);
    expect(html).toContain('data-rail-action="theme"');
    expect(html).toContain(`aria-label="${strings.common.darkMode}"`);
    expect(html).toContain('data-rail-action="settings"');
    expect(html).toContain(`aria-label="${strings.common.settings}"`);
    expect(html).toContain('data-rail-action="add-server"');
    expect(html).toContain(`aria-label="${strings.servers.add}"`);
    expect(html).toMatch(/data-rail-action="settings"[^>]*aria-pressed="true"/);

    // Dark mode flips theme button label to "Switch to light mode" and respects left rail side.
    const darkLeftHtml = renderToStaticMarkup(
      <DuoShellRail {...makeProps({ side: 'left', dark: true, addServerActive: true })} />,
    );
    expect(darkLeftHtml).toContain('class="duo-shell-rail duo-shell-rail--left"');
    expect(darkLeftHtml).toContain(`aria-label="${strings.common.lightMode}"`);
    expect(darkLeftHtml).toMatch(/data-rail-action="add-server"[^>]*aria-pressed="true"/);

    // Localizes Direct VNC rail label via strings.servers.directVnc (Spanish check).
    try {
      setActiveLocale('es');
      const esHtml = renderToStaticMarkup(<DuoShellRail {...makeProps()} />);
      expect(esHtml).toContain('aria-label="VNC directo (LAN)"');
      expect(esHtml).toContain('title="VNC directo (LAN)"');
    } finally {
      setActiveLocale('en');
    }
  });

  it('invokes the exact matching handler when each of the 5 rail buttons is clicked', () => {
    const props = makeProps();
    const tree = DuoShellRail(props);
    const buttons = collectButtons(tree);
    expect(buttons).toHaveLength(5);

    const byAction = new Map(buttons.map((b) => [b.props['data-rail-action'], b]));
    byAction.get('direct-vnc')?.props.onClick?.();
    byAction.get('share-link')?.props.onClick?.();
    byAction.get('theme')?.props.onClick?.();
    byAction.get('settings')?.props.onClick?.();
    byAction.get('add-server')?.props.onClick?.();

    expect(props.onOpenDirectVnc).toHaveBeenCalledTimes(1);
    expect(props.onOpenShareLink).toHaveBeenCalledTimes(1);
    expect(props.onToggleTheme).toHaveBeenCalledTimes(1);
    expect(props.onOpenSettings).toHaveBeenCalledTimes(1);
    expect(props.onAddServer).toHaveBeenCalledTimes(1);
  });

  it('uses normal app surface styling and never applies forced #000 AMOLED session rail classes', () => {
    const html = renderToStaticMarkup(<DuoShellRail {...makeProps()} />);
    expect(html).not.toContain('omg-duo-rail');
    expect(html).not.toContain('#000');

    // Verify CSS contract in app/src/index.css: normal --omg-bg / --omg-surface / --omg-border,
    // 210px top clearance below Apple's top-right cluster, 44x44 (--omg-touch) buttons,
    // no forced #000 black background, and minimized-session dock clearance.
    const railBlock = indexCssSrc.slice(indexCssSrc.indexOf('.duo-shell-rail {'));
    expect(railBlock).toContain('background: var(--omg-bg);');
    expect(railBlock).toContain('border-left: 1px solid var(--omg-border);');
    expect(railBlock).toContain('border-right: 1px solid var(--omg-border);');
    expect(railBlock).toContain('calc(var(--safe-top) + 210px)');
    expect(railBlock).toContain('width: var(--omg-touch);');
    expect(railBlock).toContain('height: var(--omg-touch);');
    expect(railBlock).toContain('background: var(--omg-surface);');
    expect(railBlock).not.toMatch(/\.duo-shell-rail[^}]*background:\s*#000/i);
    expect(indexCssSrc).toContain('body:has(.sessions-indicator) .duo-shell-rail');
    // Detail & list panes zero out side safe-area padding on the rail edge so they never double-count
    // or sit underneath Apple's top-right status cluster.
    expect(indexCssSrc).toContain(".shell[data-duo-shell-rail='right'] .pane-detail .screen");
    expect(indexCssSrc).toContain(".shell[data-duo-shell-rail='left'] .pane-detail .screen");
  });
});

describe('v3.0.0 ServersScreen header deduplication & App Shell integration', () => {
  it('hides the 5 global buttons from the Servers header when Duo shell rail is active', () => {
    const html = renderServersScreen({ hideGlobalActions: true, theme: 'light' });
    const headerMatch = html.match(/<header class="screen-header">([\s\S]*?)<\/header>/);
    expect(headerMatch).not.toBeNull();
    const headerHtml = headerMatch?.[1] ?? '';

    expect(headerHtml).toContain(`>${strings.servers.title}<`);
    expect(headerHtml).not.toContain('Direct VNC (LAN)');
    expect(headerHtml).not.toContain(strings.servers.openShareLink);
    expect(headerHtml).not.toContain(strings.common.darkMode);
    expect(headerHtml).not.toContain(strings.common.lightMode);
    expect(headerHtml).not.toContain(strings.common.settings);
    expect(headerHtml).not.toContain(strings.servers.add);
    expect(html).not.toContain('duo-shell-rail');
  });

  it('keeps all 5 global buttons in the Servers header on standard devices & Duo outer cover screen', () => {
    const html = renderServersScreen({ hideGlobalActions: false, theme: 'light' });
    const headerMatch = html.match(/<header class="screen-header">([\s\S]*?)<\/header>/);
    expect(headerMatch).not.toBeNull();
    const headerHtml = headerMatch?.[1] ?? '';

    expect(headerHtml).toContain('aria-label="Direct VNC (LAN)"');
    expect(headerHtml).toContain(`aria-label="${strings.servers.openShareLink}"`);
    expect(headerHtml).toContain(`aria-label="${strings.common.darkMode}"`);
    expect(headerHtml).toContain(`aria-label="${strings.common.settings}"`);
    expect(headerHtml).toContain(`aria-label="${strings.servers.add}"`);
    expect(html).not.toContain('duo-shell-rail');
  });

  it('wires DuoShellRailHost into Shell and hoists DirectVncDialog / ShareLinkDialog above conditional mounts so 180° rotation preserves open dialogs', () => {
    expect(appSrc).toContain('useDuoShellRailSide(safeProbeRef)');
    expect(appSrc).toContain('data-duo-shell-rail={duoRailSide}');
    expect(appSrc).toContain("duoRailSide === 'left' ? (");
    expect(appSrc).toContain("duoRailSide === 'right' ? (");
    expect(appSrc).toContain('<DuoShellRailHost');
    expect(appSrc).toContain('<ServersScreen hideGlobalActions={hideGlobalActions} />');

    // Hoisted modal state in App.tsx survives left <-> right rail swap on 180° rotation.
    expect(appSrc).toContain('const [directVncOpen, setDirectVncOpen] = useState(false);');
    expect(appSrc).toContain('const [shareOpen, setShareOpen] = useState(false);');
    expect(appSrc).toContain('<DirectVncDialog');
    expect(appSrc).toContain('<ShareLinkDialog');
    const railCode = duoShellRailSrc.replace(/\/\/[^\n]*/g, '').replace(/\/\*[\s\S]*?\*\//g, '');
    expect(railCode).not.toContain('DirectVncDialog');
    expect(railCode).not.toContain('ShareLinkDialog');
    expect(railCode).toContain('label: s.directVnc');
  });
});
