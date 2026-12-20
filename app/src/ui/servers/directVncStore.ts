/**
 * Direct VNC LAN bookmarks (non-secret hostnames persisted in `kv`), optional Keychain/Keystore
 * password persistence (`SecureStore`, gated by App Lock / Face ID), and in-memory session cache
 * cleared immediately on App Lock.
 */

import type { KeyValueStore } from '../../core/storage/KeyValueStore.ts';
import type { SecureStore } from '../../core/storage/SecureStore.ts';
import type { DirectVncBookmark, DirectVncTarget } from '../../core/vnc/directVncUrl.ts';

const BOOKMARKS_KEY = 'directVncBookmarks/v1';
const PASSWORD_KEY_PREFIX = 'dvnc/pw/';

interface ActiveDirectVncEntry {
  readonly target: DirectVncTarget;
  readonly username: string;
  readonly password: string;
}

const activeEntries = new Map<string, ActiveDirectVncEntry>();

export function directVncPasswordKey(url: string): string {
  return `${PASSWORD_KEY_PREFIX}${encodeURIComponent(url)}`;
}

export function registerDirectVncSession(
  target: DirectVncTarget,
  password: string,
  username = '',
): void {
  activeEntries.set(target.url, { target, username, password });
}

export function getDirectVncSession(url: string): ActiveDirectVncEntry | undefined {
  return activeEntries.get(url);
}

export function clearDirectVncPasswords(): void {
  activeEntries.clear();
}

export async function saveDirectVncPassword(
  secure: SecureStore,
  url: string,
  password: string,
): Promise<void> {
  const key = directVncPasswordKey(url);
  if (password.length === 0) {
    await secure.remove(key);
    return;
  }
  await secure.set(key, password);
}

export async function loadDirectVncPassword(
  secure: SecureStore,
  url: string,
): Promise<string | null> {
  try {
    return await secure.get(directVncPasswordKey(url));
  } catch {
    return null;
  }
}

export async function deleteDirectVncPassword(secure: SecureStore, url: string): Promise<void> {
  try {
    await secure.remove(directVncPasswordKey(url));
  } catch {
    // ignore missing or locked keystore errors on cleanup
  }
}

export async function loadDirectVncBookmarks(kv: KeyValueStore): Promise<DirectVncBookmark[]> {
  try {
    const raw = await kv.get(BOOKMARKS_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw) as unknown;
    if (!Array.isArray(parsed)) return [];
    return parsed.filter(
      (x): x is DirectVncBookmark =>
        typeof x === 'object' &&
        x !== null &&
        typeof (x as DirectVncBookmark).id === 'string' &&
        typeof (x as DirectVncBookmark).name === 'string' &&
        typeof (x as DirectVncBookmark).address === 'string',
    );
  } catch {
    return [];
  }
}

export async function saveDirectVncBookmark(
  kv: KeyValueStore,
  bookmark: DirectVncBookmark,
): Promise<DirectVncBookmark[]> {
  const existing = await loadDirectVncBookmarks(kv);
  const next = [bookmark, ...existing.filter((b) => b.address !== bookmark.address)].slice(0, 12);
  await kv.set(BOOKMARKS_KEY, JSON.stringify(next));
  return next;
}

export async function removeDirectVncBookmark(
  kv: KeyValueStore,
  id: string,
  secure?: SecureStore,
): Promise<DirectVncBookmark[]> {
  const existing = await loadDirectVncBookmarks(kv);
  const removed = existing.find((b) => b.id === id);
  const next = existing.filter((b) => b.id !== id);
  await kv.set(BOOKMARKS_KEY, JSON.stringify(next));
  if (removed && secure) {
    await deleteDirectVncPassword(secure, removed.address);
    activeEntries.delete(removed.address);
  }
  return next;
}
