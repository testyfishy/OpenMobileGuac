/* eslint-disable react-refresh/only-export-components */
import { useEffect, useRef, useState, useSyncExternalStore, type RefObject } from 'react';
import type { Size } from '../../session/viewport/Viewport.ts';
import { Icon, type IconName } from '../components/Icon.tsx';
import { useNav } from '../nav/NavContext.ts';
import type { Route } from '../nav/navigation.ts';
import { useAppSettings } from '../services/context.ts';
import {
  classifyFormFactor,
  duoSystemRailSide,
  type DisplayFormFactor,
  type DuoRailSide,
  type DuoScreenKind,
} from '../session/deviceShape.ts';
import { onNativeDuoScreenChange, readNativeDuoScreen } from '../session/platform.ts';
import { strings } from '../strings.ts';
import { systemPrefersDark, watchSystemTheme } from '../theme/applyTheme.ts';
import { resolveTheme } from '../theme/theme.ts';
import { DirectVncDialog } from './DirectVncDialog.tsx';
import { ShareLinkDialog } from './ShareLinkDialog.tsx';

export interface SideInsets {
  readonly left: number;
  readonly right: number;
}

/**
 * Determine whether the app shell should render the iPhone Duo vertical rail.
 * Only activates on iPhone Duo unfolded (`duo-inner`) with Apple's wide asymmetric
 * system column (`>= 40px` on one side). Standard iPhones, iPads, Android devices,
 * and the iPhone Duo outer cover screen always return `'none'`. Pure.
 */
export function resolveDuoShellRailSide(
  formFactor: DisplayFormFactor,
  insets: SideInsets | null,
): DuoRailSide {
  if (formFactor !== 'duo-inner') return 'none';
  return duoSystemRailSide(formFactor, insets);
}

/** Full pure detection from window size, native Duo state, physical screen size, and raw side insets. */
export function detectDuoShellRailSide(
  windowSize: Size,
  nativeDuo: DuoScreenKind,
  screenSize: Size | null | undefined,
  insets: SideInsets | null,
): DuoRailSide {
  const formFactor = classifyFormFactor(windowSize, nativeDuo, screenSize);
  return resolveDuoShellRailSide(formFactor, insets);
}

/** Read raw `env(safe-area-inset-left/right)` values from an invisible fixed probe element. */
export function readSafeSideInsets(probe: HTMLElement | null): SideInsets | null {
  if (typeof window === 'undefined' || !probe) return null;
  const cs = getComputedStyle(probe);
  const px = (v: string) => (Number.isFinite(parseFloat(v)) ? parseFloat(v) : 0);
  return { left: px(cs.paddingLeft), right: px(cs.paddingRight) };
}

/**
 * React hook tracking whether the current window is an unfolded iPhone Duo displaying
 * Apple's wide asymmetric side system column (`'right'` or `'left'`).
 */
export function useDuoShellRailSide(probeRef: RefObject<HTMLElement | null>): DuoRailSide {
  const nativeDuoRef = useRef<DuoScreenKind>(readNativeDuoScreen());
  const [side, setSide] = useState<DuoRailSide>('none');

  useEffect(() => {
    if (typeof window === 'undefined') return undefined;
    let rafId: number | null = null;
    let settleTimer: ReturnType<typeof setTimeout> | null = null;

    const read = () => {
      const windowSize: Size = { width: window.innerWidth, height: window.innerHeight };
      const screenSize: Size | null =
        typeof screen !== 'undefined' ? { width: screen.width, height: screen.height } : null;
      const insets = readSafeSideInsets(probeRef.current);
      const next = detectDuoShellRailSide(windowSize, nativeDuoRef.current, screenSize, insets);
      setSide((prev) => (prev === next ? prev : next));
    };

    const readWithSettle = () => {
      read();
      if (settleTimer !== null) clearTimeout(settleTimer);
      // Some WebViews update safe-area insets a tick after rotation or fold/unfold.
      settleTimer = setTimeout(() => {
        settleTimer = null;
        read();
      }, 250);
    };

    rafId = requestAnimationFrame(() => {
      rafId = null;
      read();
    });

    const sub = onNativeDuoScreenChange((next) => {
      nativeDuoRef.current = next;
      readWithSettle();
    });

    window.addEventListener('resize', read);
    window.addEventListener('orientationchange', readWithSettle);
    const so = typeof screen !== 'undefined' ? screen.orientation : undefined;
    so?.addEventListener?.('change', readWithSettle);

    return () => {
      if (rafId !== null) cancelAnimationFrame(rafId);
      if (settleTimer !== null) clearTimeout(settleTimer);
      sub.dispose();
      window.removeEventListener('resize', read);
      window.removeEventListener('orientationchange', readWithSettle);
      so?.removeEventListener?.('change', readWithSettle);
    };
  }, [probeRef]);

  return side;
}

export interface DuoShellRailProps {
  readonly side: Exclude<DuoRailSide, 'none'>;
  readonly dark: boolean;
  readonly directVncOpen?: boolean;
  readonly shareOpen?: boolean;
  readonly settingsActive?: boolean;
  readonly addServerActive?: boolean;
  readonly onOpenDirectVnc: () => void;
  readonly onOpenShareLink: () => void;
  readonly onToggleTheme: () => void;
  readonly onOpenSettings: () => void;
  readonly onAddServer: () => void;
}

interface RailActionItem {
  readonly id: 'direct-vnc' | 'share-link' | 'theme' | 'settings' | 'add-server';
  readonly icon: IconName;
  readonly label: string;
  readonly pressed?: boolean;
  readonly onClick: () => void;
}

/**
 * Vertical global shell rail rendered in the iPhone Duo unfolded side column directly below
 * Apple's status/clock cluster, using the app's normal surface background (never forced `#000`).
 */
export function DuoShellRail({
  side,
  dark,
  directVncOpen = false,
  shareOpen = false,
  settingsActive = false,
  addServerActive = false,
  onOpenDirectVnc,
  onOpenShareLink,
  onToggleTheme,
  onOpenSettings,
  onAddServer,
}: DuoShellRailProps) {
  const s = strings.servers;
  const items: readonly RailActionItem[] = [
    {
      id: 'direct-vnc',
      icon: 'monitor',
      label: 'Direct VNC (LAN)',
      pressed: directVncOpen,
      onClick: onOpenDirectVnc,
    },
    {
      id: 'share-link',
      icon: 'link',
      label: s.openShareLink,
      pressed: shareOpen,
      onClick: onOpenShareLink,
    },
    {
      id: 'theme',
      icon: dark ? 'sun' : 'moon',
      label: dark ? strings.common.lightMode : strings.common.darkMode,
      onClick: onToggleTheme,
    },
    {
      id: 'settings',
      icon: 'gear',
      label: strings.common.settings,
      pressed: settingsActive,
      onClick: onOpenSettings,
    },
    {
      id: 'add-server',
      icon: 'plus',
      label: s.add,
      pressed: addServerActive,
      onClick: onAddServer,
    },
  ];

  return (
    <aside
      className={`duo-shell-rail duo-shell-rail--${side}`}
      data-duo-shell-rail={side}
      aria-label={s.title}
    >
      <div className="duo-shell-rail__group">
        {items.map((item) => (
          <button
            key={item.id}
            type="button"
            className="icon-btn duo-shell-rail__btn"
            data-rail-action={item.id}
            aria-label={item.label}
            title={item.label}
            aria-pressed={item.pressed}
            onClick={item.onClick}
          >
            <Icon name={item.icon} />
          </button>
        ))}
      </div>
    </aside>
  );
}

/**
 * Connected shell-level host for `DuoShellRail`: wires the 5 global actions directly to
 * navigation, theme settings, and the portaled `DirectVncDialog` / `ShareLinkDialog` modals.
 */
export function DuoShellRailHost({
  side,
  topRoute,
}: {
  readonly side: Exclude<DuoRailSide, 'none'>;
  readonly topRoute: Route | undefined;
}) {
  const nav = useNav();
  const { settings, update } = useAppSettings();
  const systemDark = useSyncExternalStore(watchSystemTheme, systemPrefersDark, () => false);
  const dark = resolveTheme(settings.theme, systemDark) === 'dark';
  const [directVncOpen, setDirectVncOpen] = useState(false);
  const [shareOpen, setShareOpen] = useState(false);

  const settingsActive = topRoute?.name === 'settings';
  const addServerActive = topRoute?.name === 'server-edit' && topRoute.serverId === undefined;

  return (
    <>
      <DuoShellRail
        side={side}
        dark={dark}
        directVncOpen={directVncOpen}
        shareOpen={shareOpen}
        settingsActive={settingsActive}
        addServerActive={addServerActive}
        onOpenDirectVnc={() => setDirectVncOpen(true)}
        onOpenShareLink={() => setShareOpen(true)}
        onToggleTheme={() => update({ ...settings, theme: dark ? 'light' : 'dark' })}
        onOpenSettings={() => {
          if (settingsActive) nav.back();
          else nav.open({ name: 'settings' });
        }}
        onAddServer={() => {
          if (addServerActive) nav.back();
          else nav.open({ name: 'server-edit' });
        }}
      />
      {shareOpen ? <ShareLinkDialog onClose={() => setShareOpen(false)} /> : null}
      {directVncOpen ? (
        <DirectVncDialog initialAddress="" initialName="" onClose={() => setDirectVncOpen(false)} />
      ) : null}
    </>
  );
}
