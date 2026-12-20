import { useEffect, useRef } from 'react';
import { ChromeButton } from './ChromeButton.tsx';
import type {
  DictationDeliveryMode,
  DictationEngineChoice,
  DictationSnapshot,
} from './DictationController.ts';
import type { DictationCommitMode } from '../../session/dictation/ClauseCommitter.ts';
import { IconDownload, IconMic, IconTrash } from './icons.tsx';
import { sessionStrings } from './sessionStrings.ts';

export interface DictationDeckProps {
  readonly snapshot: DictationSnapshot;
  readonly connected: boolean;
  readonly viewOnly: boolean;
  readonly onToggleMic: () => void;
  readonly onSendNow: () => void;
  readonly onClear: () => void;
  readonly onEngineChange: (engine: DictationEngineChoice) => void;
  readonly onCommitModeChange: (mode: DictationCommitMode) => void;
  readonly onDeliveryChange: (mode: DictationDeliveryMode) => void;
  readonly onAutoEnterChange: (enabled: boolean) => void;
  readonly onDownloadParakeet: () => void;
  readonly onDeleteParakeet: () => void;
}

/** Crisp 1.8px stroke send-arrow icon matching OMG's session icon language. */
function IconSendSmall() {
  return (
    <svg
      viewBox="0 0 24 24"
      width="17"
      height="17"
      fill="none"
      stroke="currentColor"
      strokeWidth="1.8"
      strokeLinecap="round"
      strokeLinejoin="round"
      aria-hidden="true"
      focusable="false"
    >
      <path d="M4 12h15M13 6l6 6-6 6" />
    </svg>
  );
}

/** Quantize normalized RMS [0, 1] into 4 animated bar levels (0..5) with zero inline styles. */
function meterBarLevels(
  rms: number,
  listening: boolean,
): readonly [number, number, number, number] {
  if (!listening) return [0, 0, 0, 0];
  const base = Math.max(0.12, Math.min(1, rms));
  const q = (v: number) => Math.max(1, Math.min(5, Math.round(v * 5)));
  return [q(base * 0.65), q(base * 1.0), q(base * 0.85), q(base * 0.55)];
}

/**
 * Compact 2-row Live Dictation Deck (~86–96 pt height) that swaps cleanly into the bottom
 * `Keys` deck slot so the user can dictate full paragraphs hands-free without ever summoning
 * the half-screen system keyboard.
 */
export function DictationDeck(props: DictationDeckProps) {
  const { snapshot: s, connected, viewOnly } = props;
  const t = sessionStrings.dictation;
  const transcriptRef = useRef<HTMLDivElement>(null);

  const hasCommitted = s.committedText.length > 0;
  const hasPending = s.pendingStable.length > 0 || s.pendingVolatile.length > 0;
  const hasAnyText = hasCommitted || hasPending;
  const canDictate = connected && !viewOnly && s.supported;
  const isParakeetActive = s.resolvedEngine === 'parakeet' && s.parakeetDownloaded;
  const dlPct = Math.round(Math.max(0, Math.min(1, s.parakeetProgress)) * 100);
  const bars = meterBarLevels(s.rms, s.listening);

  useEffect(() => {
    const el = transcriptRef.current;
    if (!el) return;
    el.scrollTop = el.scrollHeight;
  }, [s.committedText, s.pendingStable, s.pendingVolatile, s.error]);

  const toggleEngine = () => {
    props.onEngineChange(isParakeetActive ? 'apple' : 'parakeet');
  };

  const toggleCommitMode = () => {
    props.onCommitModeChange(s.commitMode === 'clause' ? 'stop' : 'clause');
  };

  const toggleDelivery = () => {
    props.onDeliveryChange(s.deliveryMode === 'paste' ? 'type' : 'paste');
  };

  const statusHint = s.error
    ? null
    : viewOnly
      ? t.viewOnlyHint
      : !connected
        ? t.notConnectedHint
        : !s.supported
          ? t.unsupportedHint
          : s.state === 'finalizing'
            ? t.finalizingHint
            : s.listening
              ? t.listeningHint
              : t.idleHint;

  return (
    <div
      className="omg-dictdeck"
      role="region"
      aria-label={t.deckLabel}
      data-listening={s.listening ? 'true' : 'false'}
    >
      {/* Row 1: Mic button + live transcript stream + manual Send & Clear */}
      <div className="omg-dictdeck__row1">
        <ChromeButton
          className={
            s.listening ? 'omg-dictdeck__mic omg-dictdeck__mic--live' : 'omg-dictdeck__mic'
          }
          data-action="dictate-mic"
          aria-label={s.listening ? t.stopMic : t.startMic}
          aria-pressed={s.listening}
          disabled={!canDictate && !s.listening}
          onClick={props.onToggleMic}
        >
          <span className="omg-dictdeck__mic-icon">
            <IconMic off={false} />
          </span>
          {s.listening && (
            <span className="omg-dictdeck__meter" aria-hidden="true">
              <span className="omg-dictdeck__bar" data-lvl={bars[0]} />
              <span className="omg-dictdeck__bar" data-lvl={bars[1]} />
              <span className="omg-dictdeck__bar" data-lvl={bars[2]} />
              <span className="omg-dictdeck__bar" data-lvl={bars[3]} />
            </span>
          )}
        </ChromeButton>

        <div
          ref={transcriptRef}
          className="omg-dictdeck__transcript"
          role="status"
          aria-live="polite"
        >
          {s.error ? (
            <span className="omg-dictdeck__error">{s.error}</span>
          ) : s.parakeetDownloading ? (
            <div className="omg-dictdeck__dl-inline">
              <span className="omg-dictdeck__status">
                {s.parakeetPhase === 'compiling'
                  ? t.compilingParakeet
                  : t.downloadingParakeet(dlPct)}
              </span>
              <progress
                className="omg-dictdeck__progress"
                value={s.parakeetPhase === 'compiling' ? 100 : dlPct}
                max={100}
              />
            </div>
          ) : hasAnyText ? (
            <p className="omg-dictdeck__text">
              {hasCommitted && (
                <span className="omg-dictdeck__committed">
                  <span className="omg-dictdeck__check" aria-hidden="true">
                    ✓
                  </span>{' '}
                  {s.committedText}
                </span>
              )}
              {s.pendingStable.length > 0 && (
                <>
                  {hasCommitted && ' '}
                  <span className="omg-dictdeck__stable">{s.pendingStable}</span>
                </>
              )}
              {s.pendingVolatile.length > 0 && (
                <>
                  {(hasCommitted || s.pendingStable.length > 0) && ' '}
                  <span className="omg-dictdeck__volatile">{s.pendingVolatile}</span>
                </>
              )}
            </p>
          ) : (
            <span className="omg-dictdeck__hint">{statusHint}</span>
          )}
        </div>

        <div className="omg-dictdeck__actions">
          <ChromeButton
            className="omg-dictdeck__icon-btn omg-dictdeck__icon-btn--send"
            data-action="dictate-send"
            aria-label={t.sendNow}
            title={t.sendNow}
            disabled={!hasPending || viewOnly || !connected}
            onClick={props.onSendNow}
          >
            <IconSendSmall />
          </ChromeButton>
          <ChromeButton
            className="omg-dictdeck__icon-btn"
            data-action="dictate-clear"
            aria-label={t.clear}
            title={t.clear}
            disabled={!hasAnyText && s.error === null}
            onClick={props.onClear}
          >
            <IconTrash />
          </ChromeButton>
        </div>
      </div>

      {/* Row 2: Compact scrollable settings pills */}
      <div className="omg-dictdeck__row2">
        {s.parakeetSupported &&
          (s.parakeetDownloaded ? (
            <span className="omg-dictdeck__engine-group">
              <ChromeButton
                className={
                  isParakeetActive
                    ? 'omg-dictdeck__pill omg-dictdeck__pill--on'
                    : 'omg-dictdeck__pill'
                }
                data-action="dictate-engine"
                aria-pressed={isParakeetActive}
                onClick={toggleEngine}
              >
                {isParakeetActive ? t.engineParakeet : t.engineApple}
              </ChromeButton>
              <ChromeButton
                className="omg-dictdeck__pill omg-dictdeck__pill--icon"
                data-action="dictate-delete-parakeet"
                aria-label={t.deleteParakeet}
                title={t.deleteParakeet}
                onClick={props.onDeleteParakeet}
              >
                <IconTrash />
              </ChromeButton>
            </span>
          ) : s.parakeetDownloading ? (
            <span
              className="omg-dictdeck__pill omg-dictdeck__pill--progress"
              data-action="dictate-parakeet-progress"
            >
              <span>
                {s.parakeetPhase === 'compiling'
                  ? t.compilingParakeet
                  : t.downloadingParakeet(dlPct)}
              </span>
              <progress
                className="omg-dictdeck__progress omg-dictdeck__progress--chip"
                value={s.parakeetPhase === 'compiling' ? 100 : dlPct}
                max={100}
              />
            </span>
          ) : (
            <span className="omg-dictdeck__engine-group">
              <span className="omg-dictdeck__pill omg-dictdeck__pill--static">{t.engineApple}</span>
              <ChromeButton
                className="omg-dictdeck__pill omg-dictdeck__pill--dl"
                data-action="dictate-download-parakeet"
                onClick={props.onDownloadParakeet}
              >
                <IconDownload />
                <span>{t.downloadParakeet(s.parakeetSizeMb)}</span>
              </ChromeButton>
            </span>
          ))}

        <ChromeButton
          className={
            s.commitMode === 'clause'
              ? 'omg-dictdeck__pill omg-dictdeck__pill--on'
              : 'omg-dictdeck__pill'
          }
          data-action="dictate-commit-mode"
          aria-pressed={s.commitMode === 'clause'}
          onClick={toggleCommitMode}
        >
          {s.commitMode === 'clause' ? t.modeClause : t.modeStop}
        </ChromeButton>

        <ChromeButton
          className={
            s.deliveryMode === 'paste'
              ? 'omg-dictdeck__pill omg-dictdeck__pill--on'
              : 'omg-dictdeck__pill'
          }
          data-action="dictate-delivery"
          aria-pressed={s.deliveryMode === 'paste'}
          onClick={toggleDelivery}
        >
          {s.deliveryMode === 'paste' ? t.deliveryPaste : t.deliveryType}
        </ChromeButton>

        <ChromeButton
          className={
            s.autoEnter ? 'omg-dictdeck__pill omg-dictdeck__pill--on' : 'omg-dictdeck__pill'
          }
          data-action="dictate-auto-enter"
          aria-label={t.autoEnterLabel}
          aria-pressed={s.autoEnter}
          onClick={() => props.onAutoEnterChange(!s.autoEnter)}
        >
          {t.autoEnterShort}
        </ChromeButton>
      </div>
    </div>
  );
}
