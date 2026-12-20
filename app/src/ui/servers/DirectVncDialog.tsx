import { useEffect, useRef, useState, type FormEvent } from 'react';
import type { DiscoveredVncHost } from '../../core/tls/plugin.ts';
import {
  DIRECT_VNC_SERVER_ID,
  parseDirectVncTarget,
  type DirectVncBookmark,
} from '../../core/vnc/directVncUrl.ts';
import { formatMacAddress, parseMacAddress } from '../../core/vnc/wolPacket.ts';
import { Dialog } from '../components/Dialog.tsx';
import { useServices } from '../services/context.ts';
import { useSessions } from '../sessions/SessionsContext.ts';
import { strings } from '../strings.ts';
import {
  deleteDirectVncPassword,
  loadDirectVncPassword,
  registerDirectVncSession,
  saveDirectVncBookmark,
  saveDirectVncPassword,
} from './directVncStore.ts';

export interface DirectVncDialogProps {
  readonly initialId?: string;
  readonly initialAddress?: string;
  readonly initialName?: string;
  readonly initialUsername?: string;
  readonly initialMacAddress?: string;
  readonly initialHasSavedPassword?: boolean;
  readonly onSaved?: (bookmarks: DirectVncBookmark[]) => void;
  readonly onClose: () => void;
}

function formatHostPort(host: string, port: number): string {
  const formattedHost = host.includes(':') && !host.startsWith('[') ? `[${host}]` : host;
  return `${formattedHost}:${port}`;
}

/**
 * v2.3 Direct LAN/Tailscale VNC dialog: connects straight to a VNC server over native TCP
 * (`vnc://host:5900`, TightJPEG + ZRLE + RichCursor + VeNCrypt TLS + macOS ARD + off-main-thread
 * RFB Worker + zero-copy blit) or WebSocket RFB (`ws://host:6080`), with Keychain/Keystore
 * password persistence, Bonjour/mDNS LAN auto-discovery, and Wake-on-LAN MAC configuration.
 */
export function DirectVncDialog({
  initialId,
  initialAddress = '',
  initialName = '',
  initialUsername = '',
  initialMacAddress = '',
  initialHasSavedPassword = false,
  onSaved,
  onClose,
}: DirectVncDialogProps) {
  const services = useServices();
  const sessions = useSessions();
  const canPersistSecret = services.secretStorage !== 'memory';
  const canDiscover = typeof services.tls.nativePlugin?.discoverVncHosts === 'function';
  const [address, setAddress] = useState(initialAddress);
  const [name, setName] = useState(initialName);
  const [username, setUsername] = useState(initialUsername);
  const [macAddress, setMacAddress] = useState(initialMacAddress);
  const [password, setPassword] = useState('');
  const [loadingSavedPassword, setLoadingSavedPassword] = useState(
    Boolean(initialAddress && initialHasSavedPassword && !services.lock.isLocked()),
  );
  const [passwordEdited, setPasswordEdited] = useState(false);
  const [rememberPassword, setRememberPassword] = useState(
    canPersistSecret && (initialHasSavedPassword || services.secretStorage === 'secure'),
  );
  const [scanning, setScanning] = useState(false);
  const [discovered, setDiscovered] = useState<readonly DiscoveredVncHost[]>([]);
  const [scanNote, setScanNote] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);
  const mountedRef = useRef(true);

  useEffect(() => {
    mountedRef.current = true;
    return () => {
      mountedRef.current = false;
    };
  }, []);

  useEffect(() => {
    if (!initialAddress || !initialHasSavedPassword || services.lock.isLocked()) return;
    let alive = true;
    const parsed = parseDirectVncTarget(initialAddress);
    if (!parsed) return;
    void loadDirectVncPassword(services.secure, parsed.url)
      .then((saved) => {
        if (alive && saved) setPassword((cur) => (cur.length === 0 ? saved : cur));
      })
      .finally(() => {
        if (alive) setLoadingSavedPassword(false);
      });
    return () => {
      alive = false;
    };
  }, [initialAddress, initialHasSavedPassword, services.lock, services.secure]);

  const scanLan = async () => {
    const discover = services.tls.nativePlugin?.discoverVncHosts;
    if (!discover || scanning) return;
    setScanning(true);
    setScanNote(null);
    setError(null);
    try {
      const res = await discover({ timeoutMs: 2000 });
      if (!mountedRef.current) return;
      const hosts = res.hosts ?? [];
      setDiscovered(hosts);
      if (hosts.length === 0) {
        setScanNote('No Bonjour/mDNS (_rfb._tcp) VNC servers found on this network.');
      }
    } catch {
      if (mountedRef.current) setScanNote('LAN discovery unavailable right now.');
    } finally {
      if (mountedRef.current) setScanning(false);
    }
  };

  const submit = async (e: FormEvent) => {
    e.preventDefault();
    const target = parseDirectVncTarget(address);
    if (!target) {
      setError('Enter a valid host:port (e.g. 192.168.1.50:5900) or ws:// URL.');
      return;
    }
    if (target.scheme === 'tcp' && !services.tls.nativePlugin?.openTcp) {
      setError('Direct TCP (vnc://) requires the native iOS or Android app. Use ws:// on web.');
      return;
    }
    const rawMac = macAddress.trim();
    let formattedMac: string | undefined;
    if (rawMac.length > 0) {
      const parsedMac = parseMacAddress(rawMac);
      if (!parsedMac) {
        setError('Enter a valid MAC address (e.g. AA:BB:CC:DD:EE:FF) or leave blank.');
        return;
      }
      formattedMac = formatMacAddress(parsedMac);
    }

    const unlocked = !services.lock.isLocked();
    // If user clicked Connect before async Keychain pre-load finished, load the saved password
    // directly rather than treating empty input as a deletion!
    let effectivePassword = password;
    if (
      !passwordEdited &&
      effectivePassword.length === 0 &&
      initialHasSavedPassword &&
      unlocked &&
      target.url === parseDirectVncTarget(initialAddress)?.url
    ) {
      const saved = await loadDirectVncPassword(services.secure, target.url);
      if (saved) effectivePassword = saved;
    }

    const label = name.trim() || `${target.host}:${target.port}`;
    const trimmedUser = username.trim();
    registerDirectVncSession(target, effectivePassword, trimmedUser);

    let hasSavedPassword = Boolean(initialHasSavedPassword);
    if (canPersistSecret && unlocked) {
      const shouldPersist = rememberPassword && effectivePassword.length > 0;
      if (shouldPersist) {
        await saveDirectVncPassword(services.secure, target.url, effectivePassword).catch(
          () => undefined,
        );
        hasSavedPassword = true;
      } else if (!rememberPassword || passwordEdited) {
        await deleteDirectVncPassword(services.secure, target.url).catch(() => undefined);
        hasSavedPassword = false;
      }
    }

    const updated = await saveDirectVncBookmark(
      services.kv,
      {
        id: initialId ?? `dvnc-${Date.now()}`,
        name: label,
        address: target.url,
        ...(trimmedUser ? { username: trimmedUser } : {}),
        ...(formattedMac ? { macAddress: formattedMac } : {}),
        hasSavedPassword,
      },
      {
        ...(initialId ? { replaceId: initialId } : {}),
        ...(unlocked ? { secure: services.secure } : {}),
      },
    ).catch(() => undefined);
    if (updated) onSaved?.(updated);

    sessions.open(
      DIRECT_VNC_SERVER_ID,
      'Direct VNC',
      {
        dataSource: 'direct-vnc',
        identifier: target.url,
        type: 'c',
        name: label,
        protocol: 'vnc',
      },
      { confirmed: true },
    );
    onClose();
  };

  return (
    <Dialog
      title="Direct VNC (LAN / Tailscale)"
      onCancel={onClose}
      actions={
        <>
          <button type="button" className="btn" onClick={onClose}>
            {strings.common.cancel}
          </button>
          <button
            type="submit"
            form="direct-vnc-form"
            className="btn btn-primary"
            disabled={loadingSavedPassword}
          >
            Connect
          </button>
        </>
      }
    >
      <form id="direct-vnc-form" className="form" onSubmit={(e) => void submit(e)}>
        <p className="muted">
          Connect directly via RFB 3.8 (TightJPEG, ZRLE, local cursor, VeNCrypt TLS, macOS ARD) over
          native TCP (<code>host:5900</code>) or WebSocket RFB (<code>ws://host:6080</code>).
        </p>
        {canDiscover ? (
          <div className="field">
            <button
              type="button"
              className="btn"
              disabled={scanning}
              onClick={() => void scanLan()}
            >
              {scanning ? 'Scanning LAN…' : 'Scan LAN for VNC hosts'}
            </button>
            {discovered.length > 0 ? (
              <div className="discovered-hosts">
                {discovered.map((h) => (
                  <button
                    key={`${h.name}|${h.host}:${h.port}`}
                    type="button"
                    className="btn"
                    onClick={() => {
                      setAddress(formatHostPort(h.host, h.port));
                      if (!name.trim()) setName(h.name);
                      setError(null);
                    }}
                  >
                    {h.name} ({formatHostPort(h.host, h.port)})
                  </button>
                ))}
              </div>
            ) : null}
            {scanNote ? <p className="muted">{scanNote}</p> : null}
          </div>
        ) : null}
        <label className="field">
          <span className="field-label">Host &amp; port</span>
          <input
            type="text"
            className="input"
            value={address}
            onChange={(e) => {
              setAddress(e.target.value);
              setError(null);
            }}
            placeholder="192.168.1.50:5900"
            autoCapitalize="none"
            autoCorrect="off"
            spellCheck={false}
            required
          />
        </label>
        <label className="field">
          <span className="field-label">Name (optional)</span>
          <input
            type="text"
            className="input"
            value={name}
            onChange={(e) => setName(e.target.value)}
            placeholder="Workstation"
          />
        </label>
        <label className="field">
          <span className="field-label">Username (optional — macOS ARD / VeNCrypt)</span>
          <input
            type="text"
            className="input"
            value={username}
            onChange={(e) => setUsername(e.target.value)}
            placeholder="Leave blank for standard VNC"
            autoCapitalize="none"
            autoCorrect="off"
            spellCheck={false}
          />
        </label>
        <label className="field">
          <span className="field-label">VNC password (optional)</span>
          <input
            type="password"
            className="input"
            value={password}
            onChange={(e) => {
              setPassword(e.target.value);
              setPasswordEdited(true);
            }}
            placeholder={
              loadingSavedPassword ? 'Loading saved password…' : 'Leave blank if no password'
            }
            autoComplete="off"
          />
        </label>
        <label className="field">
          <span className="field-label">MAC address (optional — Wake-on-LAN)</span>
          <input
            type="text"
            className="input"
            value={macAddress}
            onChange={(e) => {
              setMacAddress(e.target.value);
              setError(null);
            }}
            placeholder="AA:BB:CC:DD:EE:FF"
            autoCapitalize="none"
            autoCorrect="off"
            spellCheck={false}
          />
        </label>
        {canPersistSecret ? (
          <label className="check-row">
            <input
              type="checkbox"
              checked={rememberPassword}
              onChange={(e) => setRememberPassword(e.target.checked)}
            />
            <span>
              Remember password in{' '}
              {services.secretStorage === 'secure' ? 'Keychain / Keystore' : 'local dev store'}
            </span>
          </label>
        ) : null}
        {error ? (
          <p className="field-error" role="alert">
            {error}
          </p>
        ) : null}
      </form>
    </Dialog>
  );
}
