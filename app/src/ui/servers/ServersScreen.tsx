import { useEffect, useRef, useState, useSyncExternalStore } from 'react';
import type { ServerProfile } from '../../core/models/ServerProfile.ts';
import {
  DIRECT_VNC_SERVER_ID,
  parseDirectVncTarget,
  type DirectVncBookmark,
} from '../../core/vnc/directVncUrl.ts';
import { EmptyState } from '../components/Feedback.tsx';
import { Icon } from '../components/Icon.tsx';
import { IconButton, Screen } from '../components/Screen.tsx';
import { useNav } from '../nav/NavContext.ts';
import { selectedServerId } from '../nav/navigation.ts';
import { useAppSettings, useServices } from '../services/context.ts';
import { demoVisible } from '../settings/settingsModel.ts';
import { strings } from '../strings.ts';
import { systemPrefersDark, watchSystemTheme } from '../theme/applyTheme.ts';
import { resolveTheme } from '../theme/theme.ts';
import { useSessions } from '../sessions/SessionsContext.ts';
import { DirectVncDialog } from './DirectVncDialog.tsx';
import {
  loadDirectVncBookmarks,
  loadDirectVncPassword,
  registerDirectVncSession,
  removeDirectVncBookmark,
  subscribeDirectVncBookmarks,
  subscribeDirectVncThumbnails,
} from './directVncStore.ts';
import { QuickConnect } from './QuickConnect.tsx';
import { hostOf, isInsecureUrl, reorderMode } from './serverForm.ts';
import { ShareLinkDialog } from './ShareLinkDialog.tsx';
import { DEMO_SERVER_ID, useSavedProfiles, useShareProfiles } from './useServers.ts';

/**
 * Server list (SRV-1): Demo, the dev server (dev builds), share-link sessions opened in this
 * run (CON-6, memory only), then saved servers in user order.
 */
export function ServersScreen({
  hideGlobalActions = false,
}: {
  readonly hideGlobalActions?: boolean;
} = {}) {
  const nav = useNav();
  const services = useServices();
  const { profiles, reload } = useSavedProfiles();
  const shares = useShareProfiles();
  const sessions = useSessions();
  const { settings, update } = useAppSettings();
  // Follows the system while open (theme "System" at sunset), so the icon and label match.
  const systemDark = useSyncExternalStore(watchSystemTheme, systemPrefersDark, () => false);
  const dark = resolveTheme(settings.theme, systemDark) === 'dark';
  const showDemo = demoVisible(settings.showDemo, profiles?.length);
  const [reordering, setReordering] = useState(false);
  const [shareOpen, setShareOpen] = useState(false);
  const [directVncDraft, setDirectVncDraft] = useState<{
    id?: string;
    address: string;
    name: string;
    username?: string;
    macAddress?: string;
    hasSavedPassword?: boolean;
  } | null>(null);
  const [directVncBookmarks, setDirectVncBookmarks] = useState<DirectVncBookmark[]>([]);
  const [directVncThumbs, setDirectVncThumbs] = useState<Readonly<Record<string, string>>>({});
  const [wolStatus, setWolStatus] = useState<string | null>(null);
  const wolTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  const showWolStatus = (msg: string) => {
    setWolStatus(msg);
    if (wolTimerRef.current !== null) clearTimeout(wolTimerRef.current);
    wolTimerRef.current = setTimeout(() => {
      wolTimerRef.current = null;
      setWolStatus(null);
    }, 4000);
  };

  useEffect(
    () => () => {
      if (wolTimerRef.current !== null) clearTimeout(wolTimerRef.current);
    },
    [],
  );
  const selected = selectedServerId(nav.state);
  const s = strings.servers;

  useEffect(() => {
    let live = true;
    const loadThumbs = async (list: readonly DirectVncBookmark[]) => {
      const entries = await Promise.all(
        list.map(async (b) => {
          const t = await services.profiles
            .getThumbnail(DIRECT_VNC_SERVER_ID, {
              dataSource: 'direct-vnc',
              identifier: b.address,
              type: 'c',
            })
            .catch(() => undefined);
          return [b.address, t?.dataUrl] as const;
        }),
      );
      if (!live) return;
      const map: Record<string, string> = {};
      for (const [addr, url] of entries) {
        if (url) map[addr] = url;
      }
      setDirectVncThumbs(map);
    };
    const refresh = () => {
      void loadDirectVncBookmarks(services.kv).then((list) => {
        if (!live) return;
        setDirectVncBookmarks(list);
        void loadThumbs(list);
      });
    };
    refresh();
    const unsubBookmarks = subscribeDirectVncBookmarks((list) => {
      if (!live) return;
      setDirectVncBookmarks(list);
      void loadThumbs(list);
    });
    const unsubThumbs = subscribeDirectVncThumbnails(() => refresh());
    return () => {
      live = false;
      unsubBookmarks();
      unsubThumbs();
    };
  }, [services.kv, services.profiles]);

  const move = async (p: ServerProfile, delta: number) => {
    if (!profiles) return;
    const index = profiles.findIndex((x) => x.id === p.id);
    await services.profiles.move(p.id, index + delta);
    reload();
  };

  const openServer = (id: string) => nav.open({ name: 'connections', serverId: id });
  const canReorder = (profiles?.length ?? 0) >= 2;
  // This list stays mounted: servers can be removed elsewhere while reordering is on, and
  // with fewer than two its Done button is gone.
  const showReorder = reorderMode(reordering, profiles?.length);

  return (
    <Screen
      title={s.title}
      focusTitle={false}
      className="servers-screen"
      actions={
        <>
          {canReorder ? (
            <IconButton
              icon={reordering ? 'close' : 'up'}
              label={reordering ? strings.common.done : s.reorder}
              pressed={reordering}
              onClick={() => setReordering((r) => !r)}
            />
          ) : null}
          {!hideGlobalActions ? (
            <>
              <IconButton
                icon="monitor"
                label="Direct VNC (LAN)"
                onClick={() => setDirectVncDraft({ address: '', name: '' })}
              />
              <IconButton icon="link" label={s.openShareLink} onClick={() => setShareOpen(true)} />
              <IconButton
                icon={dark ? 'sun' : 'moon'}
                label={dark ? strings.common.lightMode : strings.common.darkMode}
                onClick={() => update({ ...settings, theme: dark ? 'light' : 'dark' })}
              />
              <IconButton
                icon="gear"
                label={strings.common.settings}
                onClick={() => nav.open({ name: 'settings' })}
              />
              <IconButton
                icon="plus"
                label={s.add}
                onClick={() => nav.open({ name: 'server-edit' })}
              />
            </>
          ) : null}
        </>
      }
    >
      <QuickConnect />
      <h2 className="section-title">
        <Icon name="server" size="1rem" /> {s.title}
      </h2>
      <ul className="list" aria-label={s.title}>
        {showDemo ? (
          <li>
            <ServerRow
              id={DEMO_SERVER_ID}
              name={s.demoName}
              subtitle={s.demoSubtitle}
              badge={s.demoBadge}
              badgeKind="demo"
              icon="play"
              selected={selected === DEMO_SERVER_ID}
              onOpen={() => openServer(DEMO_SERVER_ID)}
            />
          </li>
        ) : null}
        {services.devServer ? (
          <li>
            <ServerRow
              id={services.devServer.profile.id}
              name={s.devName}
              subtitle={s.devSubtitle}
              badge={s.devBadge}
              badgeKind="dev"
              icon="beaker"
              selected={selected === services.devServer.profile.id}
              onOpen={() => openServer(services.devServer?.profile.id ?? '')}
            />
          </li>
        ) : null}
        {shares.map((p) => (
          <li key={p.id}>
            <ServerRow
              id={p.id}
              name={p.name}
              subtitle={strings.shareLink.subtitle(hostOf(p.baseUrl))}
              badge={strings.shareLink.badge}
              badgeKind="shared"
              icon="link"
              selected={selected === p.id}
              onOpen={() => openServer(p.id)}
              trailing={
                <IconButton
                  icon="close"
                  label={strings.shareLink.end(p.name)}
                  onClick={() => {
                    // Ends the share session: its tunnels, its key session, its entry.
                    sessions.closeServer(p.id);
                    void services.auth.logout(p.id);
                    services.shares.remove(p.id);
                    if (selected === p.id) nav.back();
                  }}
                />
              }
            />
          </li>
        ))}
        {(profiles ?? []).map((p, i, all) => (
          <li key={p.id}>
            <ServerRow
              id={p.id}
              name={p.name || hostOf(p.baseUrl)}
              subtitle={[p.username, hostOf(p.baseUrl)].filter(Boolean).join(' · ')}
              badge={isInsecureUrl(p.baseUrl) ? s.insecureBadge : undefined}
              badgeLabel={isInsecureUrl(p.baseUrl) ? s.insecureBadgeLabel : undefined}
              badgeKind="insecure"
              icon="server"
              selected={selected === p.id}
              onOpen={() => openServer(p.id)}
              trailing={
                showReorder ? (
                  <>
                    <IconButton
                      icon="up"
                      label={strings.common.moveUp(p.name)}
                      disabled={i === 0}
                      onClick={() => void move(p, -1)}
                    />
                    <IconButton
                      icon="down"
                      label={strings.common.moveDown(p.name)}
                      disabled={i === all.length - 1}
                      onClick={() => void move(p, 1)}
                    />
                  </>
                ) : (
                  <IconButton
                    icon="edit"
                    label={s.editServer(p.name)}
                    onClick={() => nav.open({ name: 'server-edit', serverId: p.id })}
                  />
                )
              }
            />
          </li>
        ))}
        {directVncBookmarks.map((b) => (
          <li key={b.id}>
            <ServerRow
              id={b.id}
              name={b.name}
              subtitle={
                wolStatus && wolStatus.startsWith(`${b.id}:`)
                  ? wolStatus.slice(b.id.length + 1)
                  : b.hasSavedPassword
                    ? `${b.address} · Saved password`
                    : b.address
              }
              badge="Direct VNC"
              badgeKind="dev"
              icon="monitor"
              thumbnailUrl={directVncThumbs[b.address]}
              selected={false}
              onOpen={() => {
                const target = parseDirectVncTarget(b.address);
                const canTcp =
                  target !== null &&
                  (target.scheme !== 'tcp' || Boolean(services.tls.nativePlugin?.openTcp));
                if (b.hasSavedPassword && target && canTcp && !services.lock.isLocked()) {
                  void loadDirectVncPassword(services.secure, target.url).then((pw) => {
                    if (pw !== null) {
                      registerDirectVncSession(target, pw, b.username ?? '');
                      sessions.open(
                        DIRECT_VNC_SERVER_ID,
                        'Direct VNC',
                        {
                          dataSource: 'direct-vnc',
                          identifier: target.url,
                          type: 'c',
                          name: b.name,
                          protocol: 'vnc',
                        },
                        { confirmed: true },
                      );
                    } else {
                      setDirectVncDraft({
                        id: b.id,
                        address: b.address,
                        name: b.name,
                        username: b.username,
                        macAddress: b.macAddress,
                        hasSavedPassword: b.hasSavedPassword,
                      });
                    }
                  });
                } else {
                  setDirectVncDraft({
                    id: b.id,
                    address: b.address,
                    name: b.name,
                    username: b.username,
                    macAddress: b.macAddress,
                    hasSavedPassword: b.hasSavedPassword,
                  });
                }
              }}
              trailing={
                <>
                  {b.macAddress && services.tls.nativePlugin?.sendWol ? (
                    <IconButton
                      icon="pulse"
                      label={`Wake ${b.name} (WoL)`}
                      onClick={() => {
                        const mac = b.macAddress;
                        if (!mac) return;
                        void services.tls.nativePlugin
                          ?.sendWol?.({ mac })
                          .then(() => showWolStatus(`${b.id}:Wake-on-LAN packet sent (${mac})`))
                          .catch(() => showWolStatus(`${b.id}:Wake-on-LAN failed`));
                      }}
                    />
                  ) : null}
                  <IconButton
                    icon="edit"
                    label={`Edit ${b.name}`}
                    onClick={() =>
                      setDirectVncDraft({
                        id: b.id,
                        address: b.address,
                        name: b.name,
                        username: b.username,
                        macAddress: b.macAddress,
                        hasSavedPassword: b.hasSavedPassword,
                      })
                    }
                  />
                  <IconButton
                    icon="trash"
                    label={`Remove ${b.name}`}
                    onClick={() => {
                      void removeDirectVncBookmark(services.kv, b.id, services.secure).then(
                        setDirectVncBookmarks,
                      );
                    }}
                  />
                </>
              }
            />
          </li>
        ))}
      </ul>
      {profiles && profiles.length === 0 ? (
        <EmptyState icon="server" title={s.empty}>
          <button
            type="button"
            className="btn btn-primary"
            onClick={() => nav.open({ name: 'server-edit' })}
          >
            <Icon name="plus" /> {s.add}
          </button>
        </EmptyState>
      ) : null}
      {shareOpen ? <ShareLinkDialog onClose={() => setShareOpen(false)} /> : null}
      {directVncDraft ? (
        <DirectVncDialog
          initialId={directVncDraft.id}
          initialAddress={directVncDraft.address}
          initialName={directVncDraft.name}
          initialUsername={directVncDraft.username}
          initialMacAddress={directVncDraft.macAddress}
          initialHasSavedPassword={directVncDraft.hasSavedPassword}
          onSaved={setDirectVncBookmarks}
          onClose={() => setDirectVncDraft(null)}
        />
      ) : null}
    </Screen>
  );
}

function ServerRow({
  id,
  name,
  subtitle,
  badge,
  badgeLabel,
  badgeKind,
  icon,
  thumbnailUrl,
  selected,
  onOpen,
  trailing,
}: {
  id: string;
  name: string;
  subtitle: string;
  badge?: string;
  badgeLabel?: string;
  badgeKind: 'demo' | 'dev' | 'shared' | 'insecure';
  icon: 'play' | 'beaker' | 'server' | 'link' | 'monitor';
  thumbnailUrl?: string;
  selected: boolean;
  onOpen: () => void;
  trailing?: React.ReactNode;
}) {
  return (
    <div className={selected ? 'row row-selected' : 'row'} data-server-id={id}>
      <button
        type="button"
        className="row-main"
        onClick={onOpen}
        aria-current={selected ? 'true' : undefined}
      >
        {thumbnailUrl ? (
          <img className="row-thumb" src={thumbnailUrl} alt="" />
        ) : (
          <span className={`row-icon row-icon-${badgeKind}`}>
            <Icon name={icon} />
          </span>
        )}
        <span className="row-text">
          <span className="row-title">
            {name}
            {badge ? (
              <span
                className={`badge badge-${badgeKind}`}
                title={badgeLabel}
                aria-label={badgeLabel}
              >
                {badge}
              </span>
            ) : null}
          </span>
          {subtitle ? <span className="row-subtitle">{subtitle}</span> : null}
        </span>
        <Icon name="chevron-right" className="row-chevron" />
      </button>
      {trailing ? <div className="row-trailing">{trailing}</div> : null}
    </div>
  );
}
