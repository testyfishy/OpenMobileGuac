import { useEffect, useRef } from 'react';
import { ChromeButton } from './ChromeButton.tsx';
import type {
  DictationDeliveryMode,
  DictationEngineChoice,
  DictationSnapshot,
} from './DictationController.ts';
import type { DictationCommitMode } from '../../session/dictation/ClauseCommitter.ts';
import { sessionStrings } from './sessionStrings.ts';

export interface DictationDeckProps {
  readonly snapshot: DictationSnapshot;
  readonly connected: boolean;
  readonly viewOnly: boolean;
  readonly onToggleMic: () => void;
  readonly onEngineChange: (engine: DictationEngineChoice) => void;
  readonly onCommitModeChange: (mode: DictationCommitMode) => void;
  readonly onDeliveryChange: (mode: DictationDeliveryMode) => void;
  readonly onAutoEnterChange: (enabled: boolean) => void;
}

/**
 * Compact full-width Live Dictation Deck (~88–94 pt total) that swaps into the bottom `Keys`
 * slot with zero side-icon clutter:
 * - Row 1: Full-width 3-row live scrolling transcript viewport (tap to start/stop listening):
 *   - Gray: freshly spoken words (`pendingVolatile`)
 *   - Orange: accumulated clauses being refined with context (`pendingStable`)
 *   - Green: delivered to the remote host (`committedText`), scrolling smoothly upward
 * - Row 2: Slim settings pills (`Apple`/`Parakeet (Hex)` when downloaded in Settings,
 *   `Clause`/`On stop`, `Paste`/`Type`, `↵ Auto`).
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
      {/* Row 1: Full-width 3-row live text viewport (tap to toggle listening; zero side icons) */}
      <div
        ref={transcriptRef}
        className={
          s.listening
            ? 'omg-dictdeck__transcript omg-dictdeck__transcript--live'
            : 'omg-dictdeck__transcript'
        }
        role="button"
        tabIndex={canDictate || s.listening ? 0 : -1}
        aria-label={s.listening ? t.stopMic : t.startMic}
        aria-pressed={s.listening}
        aria-live="polite"
        data-action="dictate-viewport"
        onClick={() => {
          if (canDictate || s.listening) props.onToggleMic();
        }}
        onKeyDown={(e) => {
          if ((e.key === 'Enter' || e.key === ' ') && (canDictate || s.listening)) {
            e.preventDefault();
            props.onToggleMic();
          }
        }}
      >
        {s.error ? (
          <span className="omg-dictdeck__error">{s.error}</span>
        ) : hasAnyText ? (
          <p className="omg-dictdeck__text">
            {hasCommitted && <span className="omg-dictdeck__committed">{s.committedText}</span>}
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

      {/* Row 2: Compact scrollable settings pills (Parakeet download lives in Settings) */}
      <div className="omg-dictdeck__row2">
        {s.parakeetSupported && s.parakeetDownloaded && (
          <ChromeButton
            className={
              isParakeetActive ? 'omg-dictdeck__pill omg-dictdeck__pill--on' : 'omg-dictdeck__pill'
            }
            data-action="dictate-engine"
            aria-pressed={isParakeetActive}
            onClick={toggleEngine}
          >
            {isParakeetActive ? t.engineParakeet : t.engineApple}
          </ChromeButton>
        )}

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
