import { useState, type FormEvent } from 'react';
import {
  DIRECT_VNC_SERVER_ID,
  parseDirectVncTarget,
  type DirectVncBookmark,
} from '../../core/vnc/directVncUrl.ts';
import { Dialog } from '../components/Dialog.tsx';
import { useServices } from '../services/context.ts';
import { useSessions } from '../sessions/SessionsContext.ts';
import { strings } from '../strings.ts';
import { registerDirectVncSession, saveDirectVncBookmark } from './directVncStore.ts';

export interface DirectVncDialogProps {
  readonly initialAddress?: string;
  readonly initialName?: string;
  readonly onSaved?: (bookmarks: DirectVncBookmark[]) => void;
  readonly onClose: () => void;
}

/**
 * v2.1 Direct LAN VNC dialog: connects straight to a VNC server over native TCP (`vnc://host:5900`)
 * or WebSocket RFB (`ws://host:6080`) without needing Apache Guacamole (`guacd`).
 */
export function DirectVncDialog({
  initialAddress = '',
  initialName = '',
  onSaved,
  onClose,
}: DirectVncDialogProps) {
  const services = useServices();
  const sessions = useSessions();
  const [address, setAddress] = useState(initialAddress);
  const [name, setName] = useState(initialName);
  const [password, setPassword] = useState('');
  const [error, setError] = useState<string | null>(null);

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
    registerDirectVncSession(target, password);
    const updated = await saveDirectVncBookmark(services.kv, {
      id: `dvnc-${Date.now()}`,
      name: label,
      address: target.url,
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
      title="Direct VNC (LAN)"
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
          Connect directly to a VNC server over native TCP (<code>host:5900</code>) or WebSocket RFB
          (<code>ws://host:6080</code>) without Apache Guacamole.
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
        {error ? (
          <p className="field-error" role="alert">
            {error}
          </p>
        ) : null}
      </form>
    </Dialog>
  );
}
