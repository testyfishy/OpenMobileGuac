import { useEffect, useRef, useState } from 'react';
import {
  getNativeDictationPlugin,
  hasNativeDictation,
  type DictationEvent,
  type DictationModelPhase,
  type DictationStatus,
} from '../../core/dictation/plugin.ts';
import { sessionStrings } from '../session/sessionStrings.ts';

export interface ParakeetModelSettingProps {
  /** Called after Parakeet finishes downloading so Settings can optionally select it. */
  readonly onDownloaded?: () => void;
  /** Called after Parakeet is deleted so Settings can fall back from `'parakeet'` to `'apple'`. */
  readonly onDeleted?: () => void;
  /** Optional toast callback for download/delete feedback and errors. */
  readonly onNotify?: (message: string) => void;
}

/**
 * Manages the optional Hex / FluidAudio NVIDIA Parakeet TDT v3 CoreML model (~600 MB,
 * excluded from iCloud backup) from **Settings › Keyboard › Live dictation**, keeping the
 * in-session live dictation bar compact and free of download clutter.
 */
export function ParakeetModelSetting(props: ParakeetModelSettingProps) {
  const { onDownloaded, onDeleted, onNotify } = props;
  const t = sessionStrings.dictation;

  const mountedRef = useRef(true);
  const [status, setStatus] = useState<DictationStatus | null>(null);
  const [busyDelete, setBusyDelete] = useState(false);

  useEffect(() => {
    mountedRef.current = true;
    return () => {
      mountedRef.current = false;
    };
  }, []);

  useEffect(() => {
    if (!hasNativeDictation()) return undefined;
    const plugin = getNativeDictationPlugin();
    let live = true;

    void plugin
      .getStatus()
      .then((next) => {
        if (live && mountedRef.current) setStatus(next);
      })
      .catch(() => undefined);

    const handlePromise = plugin
      .addListener('dictation', (ev: DictationEvent) => {
        if (!live || !mountedRef.current) return;
        if (ev.type === 'downloadProgress') {
          setStatus((prev) =>
            prev
              ? {
                  ...prev,
                  parakeetDownloading: ev.phase !== 'ready',
                  parakeetDownloaded: ev.phase === 'ready' ? true : prev.parakeetDownloaded,
                  parakeetProgress: ev.progress,
                  parakeetPhase: ev.phase,
                }
              : prev,
          );
        } else if (ev.type === 'modelState') {
          setStatus((prev) =>
            prev
              ? {
                  ...prev,
                  parakeetDownloaded: ev.downloaded,
                  parakeetDownloading: ev.downloading,
                  parakeetProgress: ev.downloaded ? 1 : ev.downloading ? prev.parakeetProgress : 0,
                  parakeetPhase: ev.downloaded
                    ? 'ready'
                    : ev.downloading
                      ? prev.parakeetPhase
                      : undefined,
                  ...(ev.sizeMb !== undefined ? { parakeetSizeMb: ev.sizeMb } : {}),
                }
              : prev,
          );
        } else if (ev.type === 'error') {
          // Re-fetch authoritative native status on any error so UI never sticks at "Downloading XX%".
          void plugin
            .getStatus()
            .then((next) => {
              if (live && mountedRef.current) setStatus(next);
            })
            .catch(() => {
              if (!live || !mountedRef.current) return;
              setStatus((prev) =>
                prev
                  ? {
                      ...prev,
                      parakeetDownloading: false,
                      parakeetPhase: undefined,
                    }
                  : prev,
              );
            });
        }
      })
      .catch(() => null);

    return () => {
      live = false;
      void handlePromise.then((h) => h?.remove());
    };
  }, []);

  // Only shown on iOS 17+ where FluidAudio CoreML Parakeet is available.
  if (!status || !status.parakeetSupported) {
    return (
      <div className="list-setting" data-setting-control="parakeet-model">
        <span className="toggle-label">
          <span>{t.parakeetModelTitle}</span>
          <span className="toggle-hint">{t.parakeetIosOnlyHint}</span>
        </span>
      </div>
    );
  }

  const sizeMb = status.parakeetSizeMb ?? 600;
  const pct = Math.round(Math.max(0, Math.min(1, status.parakeetProgress)) * 100);
  const phase: DictationModelPhase | undefined = status.parakeetPhase;

  const startDownload = () => {
    const plugin = getNativeDictationPlugin();
    setStatus((prev) =>
      prev
        ? {
            ...prev,
            parakeetDownloading: true,
            parakeetPhase: 'listing',
            parakeetProgress: 0,
          }
        : prev,
    );
    void plugin
      .prepareModel({ engine: 'parakeet' })
      .then((next) => {
        if (!mountedRef.current) return;
        setStatus(next);
        if (next.parakeetDownloaded) {
          onDownloaded?.();
          onNotify?.(t.parakeetReadyNotice);
        }
      })
      .catch((err: unknown) => {
        if (!mountedRef.current) return;
        setStatus((prev) =>
          prev ? { ...prev, parakeetDownloading: false, parakeetPhase: undefined } : prev,
        );
        const msg = err instanceof Error ? err.message : String(err);
        onNotify?.(msg);
      });
  };

  const cancelDownload = () => {
    const plugin = getNativeDictationPlugin();
    setBusyDelete(true);
    void plugin
      .deleteModel({ engine: 'parakeet' })
      .then((next) => {
        if (!mountedRef.current) return;
        setStatus(next);
        if (!next.parakeetDownloading && !next.parakeetDownloaded) {
          onNotify?.(t.parakeetCancelledNotice);
        }
      })
      .catch((err: unknown) => {
        if (!mountedRef.current) return;
        const msg = err instanceof Error ? err.message : String(err);
        onNotify?.(msg);
      })
      .finally(() => {
        if (mountedRef.current) setBusyDelete(false);
      });
  };

  const removeModel = () => {
    const plugin = getNativeDictationPlugin();
    setBusyDelete(true);
    void plugin
      .deleteModel({ engine: 'parakeet' })
      .then((next) => {
        if (!mountedRef.current) return;
        setStatus(next);
        if (!next.parakeetDownloaded) {
          onDeleted?.();
          onNotify?.(t.parakeetDeletedNotice);
        }
      })
      .catch((err: unknown) => {
        if (!mountedRef.current) return;
        const msg = err instanceof Error ? err.message : String(err);
        onNotify?.(msg);
      })
      .finally(() => {
        if (mountedRef.current) setBusyDelete(false);
      });
  };

  return (
    <div className="list-setting" data-setting-control="parakeet-model">
      <span className="toggle-label">
        <span>{t.parakeetModelTitle}</span>
        <span className="toggle-hint">
          {status.parakeetDownloading
            ? phase === 'compiling'
              ? t.compilingParakeet
              : t.downloadingParakeet(pct)
            : status.parakeetDownloaded
              ? t.parakeetDownloadedHint(sizeMb)
              : t.parakeetModelHint(sizeMb)}
        </span>
        {status.parakeetDownloading ? (
          <progress
            className="omg-dictdeck__progress"
            value={phase === 'compiling' ? 100 : pct}
            max={100}
          />
        ) : null}
      </span>

      {status.parakeetDownloading ? (
        <button
          type="button"
          className="btn btn-small btn-danger-ghost"
          data-action="settings-cancel-parakeet"
          disabled={busyDelete}
          onClick={cancelDownload}
        >
          {t.parakeetCancelButton}
        </button>
      ) : status.parakeetDownloaded ? (
        <button
          type="button"
          className="btn btn-small btn-danger-ghost"
          data-action="settings-delete-parakeet"
          disabled={busyDelete}
          onClick={removeModel}
        >
          {t.parakeetDeleteButton}
        </button>
      ) : (
        <button
          type="button"
          className="btn btn-small"
          data-action="settings-download-parakeet"
          disabled={busyDelete}
          onClick={startDownload}
        >
          {t.downloadParakeet(sizeMb)}
        </button>
      )}
    </div>
  );
}
