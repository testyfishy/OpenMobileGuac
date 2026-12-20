import { useEffect, useState, type FormEvent } from 'react';
import {
  DIRECT_VNC_SERVER_ID,
  parseDirectVncTarget,
  type DirectVncBookmark,
} from '../../core/vnc/directVncUrl.ts';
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
  readonly initialAddress?: string;
  readonly initialName?: string;
  readonly initialUsername?: string;
  readonly initialHasSavedPassword?: boolean;
  readonly onSaved?: (bookmarks: DirectVncBookmark[]) => void;
  readonly onClose: () => void;
}

/**
 * v2.2.1 Direct LAN/Tailscale VNC dialog: connects straight to a VNC server over native TCP
 * (`vnc://host:5900`, TightJPEG + ZRLE + RichCursor + VeNCrypt TLS + macOS ARD + zero-copy blit)
 * or WebSocket RFB (`ws://host:6080`) without needing Apache Guacamole (`guacd`), with optional
 * Keychain / Keystore encrypted password storage.
 */
export function DirectVncDialog({
  initialAddress = '',
  initialName = '',
  initialUsername = '',
  initialHasSavedPassword = false,
  onSaved,
  onClose,
}: DirectVncDialogProps) {
  const services = useServices();
  const sessions = useSessions();
  const canPersistSecret = services.secretStorage !== 'memory';
  const [address, setAddress] = useState(initialAddress);
  const [name, setName] = useState(initialName);
  const [username, setUsername] = useState(initialUsername);
  const [password, setPassword] = useState('');
  const [rememberPassword, setRememberPassword] = useState(
    canPersistSecret && (initialHasSavedPassword || services.secretStorage === 'secure'),
  );
  const [error, setError] = useState<string | null>(null);

  useEffect(() => {
    if (!initialAddress || !initialHasSavedPassword || services.lock.isLocked()) return;
    let alive = true;
    const parsed = parseDirectVncTarget(initialAddress);
    if (!parsed) return;
    void loadDirectVncPassword(services.secure, parsed.url).then((saved) => {
      if (alive && saved) setPassword(saved);
    });
    return () => {
      alive = false;
    };
  }, [initialAddress, initialHasSavedPassword, services.lock, services.secure]);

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
    const label = name.trim() || `${target.host}:${target.port}`;
    const trimmedUser = username.trim();
    registerDirectVncSession(target, password, trimmedUser);

    const persistPw = canPersistSecret && rememberPassword && password.length > 0;
    if (persistPw) {
      await saveDirectVncPassword(services.secure, target.url, password).catch(() => undefined);
    } else if (canPersistSecret) {
      await deleteDirectVncPassword(services.secure, target.url).catch(() => undefined);
    }

    const updated = await saveDirectVncBookmark(services.kv, {
      id: `dvnc-${Date.now()}`,
      name: label,
      address: target.url,
      ...(trimmedUser ? { username: trimmedUser } : {}),
      hasSavedPassword: persistPw,
    }).catch(() => undefined);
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
          <button type="submit" form="direct-vnc-form" className="btn btn-primary">
            Connect
          </button>
        </>
      }
    >
      <form id="direct-vnc-form" className="form" onSubmit={(e) => void submit(e)}>
        <p className="muted">
          Connect directly via RFB 3.8 (TightJPEG, ZRLE, local cursor) over native TCP (
          <code>host:5900</code>) or WebSocket RFB (<code>ws://host:6080</code>) without Guacamole.
        </p>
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
            onChange={(e) => setPassword(e.target.value)}
            placeholder="Leave blank if no password"
            autoComplete="off"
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
