/**
 * Direct VNC LAN bookmarks (non-secret hostnames persisted in `kv`) and strictly
 * in-memory per-target VNC passwords (never written to plaintext storage).
 */

import type { KeyValueStore } from '../../core/storage/KeyValueStore.ts';
import type { DirectVncBookmark, DirectVncTarget } from '../../core/vnc/directVncUrl.ts';

const BOOKMARKS_KEY = 'directVncBookmarks/v1';

interface ActiveDirectVncEntry {
  readonly target: DirectVncTarget;
  readonly password: string;
}

const activeEntries = new Map<string, ActiveDirectVncEntry>();

export function registerDirectVncSession(target: DirectVncTarget, password: string): void {
  activeEntries.set(target.url, { target, password });
}

export function getDirectVncSession(url: string): ActiveDirectVncEntry | undefined {
  return activeEntries.get(url);
}

export function clearDirectVncPasswords(): void {
  activeEntries.clear();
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
): Promise<DirectVncBookmark[]> {
  const existing = await loadDirectVncBookmarks(kv);
  const next = existing.filter((b) => b.id !== id);
  await kv.set(BOOKMARKS_KEY, JSON.stringify(next));
  return next;
}
