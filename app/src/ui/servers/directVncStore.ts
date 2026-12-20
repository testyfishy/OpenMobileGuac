/**
 * Direct VNC LAN bookmarks (non-secret metadata persisted in `kv`), optional Keychain/Keystore
 * password persistence (`SecureStore`, gated by App Lock / Face ID), and in-memory session cache
 * cleared immediately on App Lock.
 *
 * Remote-screen thumbnails are NEVER stored in `kv` (AUDIT #12); they live exclusively in
 * `ProfileStore`'s dedicated non-backed-up thumbnail cache and are purged by `clearThumbnails()`.
 */

import type { KeyValueStore } from '../../core/storage/KeyValueStore.ts';
import type { SecureStore } from '../../core/storage/SecureStore.ts';
import type { DirectVncBookmark, DirectVncTarget } from '../../core/vnc/directVncUrl.ts';

const BOOKMARKS_KEY = 'directVncBookmarks/v1';
const PASSWORD_KEY_PREFIX = 'dvnc/pw/';
const MAX_BOOKMARKS = 12;
const SAFE_THUMBNAIL_RE = /^data:image\/(?:jpeg|png|webp);base64,[A-Za-z0-9+/=]+$/;
const MAX_THUMBNAIL_DATA_URL_LEN = 96_000;

interface ActiveDirectVncEntry {
  readonly target: DirectVncTarget;
  readonly username: string;
  readonly password: string;
}

const activeEntries = new Map<string, ActiveDirectVncEntry>();
const bookmarkListeners = new Set<(bookmarks: DirectVncBookmark[]) => void>();
const thumbnailListeners = new Set<() => void>();

export function isSafeThumbnailDataUrl(dataUrl: string): boolean {
  return dataUrl.length <= MAX_THUMBNAIL_DATA_URL_LEN && SAFE_THUMBNAIL_RE.test(dataUrl);
}

export function subscribeDirectVncBookmarks(
  listener: (bookmarks: DirectVncBookmark[]) => void,
): () => void {
  bookmarkListeners.add(listener);
  return () => {
    bookmarkListeners.delete(listener);
  };
}

export function subscribeDirectVncThumbnails(listener: () => void): () => void {
  thumbnailListeners.add(listener);
  return () => {
    thumbnailListeners.delete(listener);
  };
}

export function notifyDirectVncThumbnailChanged(): void {
  for (const fn of thumbnailListeners) fn();
}

function notifyBookmarkListeners(next: DirectVncBookmark[]): void {
  for (const fn of bookmarkListeners) fn(next);
}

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
    return parsed
      .filter(
        (x): x is DirectVncBookmark =>
          typeof x === 'object' &&
          x !== null &&
          typeof (x as DirectVncBookmark).id === 'string' &&
          typeof (x as DirectVncBookmark).name === 'string' &&
          typeof (x as DirectVncBookmark).address === 'string',
      )
      .map((b) => ({
        id: b.id,
        name: b.name,
        address: b.address,
        ...(typeof b.username === 'string' && b.username.length > 0
          ? { username: b.username }
          : {}),
        ...(typeof b.macAddress === 'string' && b.macAddress.length > 0
          ? { macAddress: b.macAddress }
          : {}),
        ...(b.hasSavedPassword ? { hasSavedPassword: true } : {}),
      }));
  } catch {
    return [];
  }
}

export async function saveDirectVncBookmark(
  kv: KeyValueStore,
  bookmark: DirectVncBookmark,
  opts?: { readonly replaceId?: string; readonly secure?: SecureStore },
): Promise<DirectVncBookmark[]> {
  const existing = await loadDirectVncBookmarks(kv);
  const replaced = opts?.replaceId ? existing.find((b) => b.id === opts.replaceId) : undefined;
  const filtered = existing.filter(
    (b) => b.address !== bookmark.address && (opts?.replaceId ? b.id !== opts.replaceId : true),
  );
  const combined = [bookmark, ...filtered];
  const next = combined.slice(0, MAX_BOOKMARKS);
  const evicted = combined.slice(MAX_BOOKMARKS);
  await kv.set(BOOKMARKS_KEY, JSON.stringify(next));

  // Clean up orphaned Keychain passwords when editing a bookmark's address or evicting the 13th bookmark.
  if (opts?.secure) {
    if (replaced && replaced.address !== bookmark.address) {
      await deleteDirectVncPassword(opts.secure, replaced.address);
      activeEntries.delete(replaced.address);
    }
    for (const old of evicted) {
      await deleteDirectVncPassword(opts.secure, old.address);
      activeEntries.delete(old.address);
    }
  }
  notifyBookmarkListeners(next);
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
  notifyBookmarkListeners(next);
  return next;
}
