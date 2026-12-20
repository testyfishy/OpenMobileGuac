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

const PIN_BOTTOM_THRESHOLD_PX = 16;
const DRAG_IGNORE_PX = 8;

function nextDeliveryMode(mode: DictationDeliveryMode): DictationDeliveryMode {
  if (mode === 'hybrid') return 'paste';
  if (mode === 'paste') return 'type';
  return 'hybrid';
}

/**
 * Compact full-width Live Dictation Deck (~88–94 pt total) that swaps into the bottom `Keys`
 * slot with zero side-icon clutter:
 * - Row 1: Full-width 3-row live scrolling transcript viewport (tap to start/stop listening):
 *   - Gray: freshly spoken words (`pendingVolatile`)
 *   - Orange: accumulated clauses being refined with context (`pendingStable`)
 *   - Green: delivered to the remote host (`committedText`), scrolling smoothly upward
 * - Row 2: Slim settings pills (`Apple`/`Parakeet (Hex)` when downloaded in Settings,
 *   or 1-tap `Switch to Apple` recovery if Parakeet is selected without a model,
 *   `Clause`/`On stop`, `Hybrid`/`Paste`/`Type`, `↵ Auto`).
 */
export function DictationDeck(props: DictationDeckProps) {
  const { snapshot: s, connected, viewOnly } = props;
  const t = sessionStrings.dictation;
  const transcriptRef = useRef<HTMLDivElement>(null);
  const pinnedToBottomRef = useRef(true);
  const pointerDownRef = useRef<{ readonly x: number; readonly y: number } | null>(null);
  const draggedRef = useRef(false);

  const hasCommitted = s.committedText.length > 0;
  const hasPending = s.pendingStable.length > 0 || s.pendingVolatile.length > 0;
  const hasAnyText = hasCommitted || hasPending;
  const canDictate = connected && !viewOnly && s.supported;
  const parakeetMissing = s.engineChoice === 'parakeet' && !s.parakeetDownloaded;

  useEffect(() => {
    const el = transcriptRef.current;
    if (!el || !pinnedToBottomRef.current) return;
    el.scrollTop = el.scrollHeight;
  }, [s.committedText, s.pendingStable, s.pendingVolatile, s.error]);

  const toggleCommitMode = () => {
    props.onCommitModeChange(s.commitMode === 'clause' ? 'stop' : 'clause');
  };

  const cycleDelivery = () => {
    props.onDeliveryChange(nextDeliveryMode(s.deliveryMode));
  };

  const deliveryLabel =
    s.deliveryMode === 'hybrid'
      ? t.deliveryHybrid
      : s.deliveryMode === 'paste'
        ? t.deliveryPaste
        : t.deliveryType;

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
      {/* Row 1: Full-width 3-row live text viewport (no aria-live so VoiceOver never feeds back into the mic) */}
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
        data-action="dictate-viewport"
        onScroll={(e) => {
          const el = e.currentTarget;
          pinnedToBottomRef.current =
            el.scrollHeight - el.scrollTop - el.clientHeight <= PIN_BOTTOM_THRESHOLD_PX;
        }}
        onPointerDown={(e) => {
          pointerDownRef.current = { x: e.clientX, y: e.clientY };
          draggedRef.current = false;
        }}
        onPointerMove={(e) => {
          const down = pointerDownRef.current;
          if (!down || draggedRef.current) return;
          if (Math.hypot(e.clientX - down.x, e.clientY - down.y) >= DRAG_IGNORE_PX) {
            draggedRef.current = true;
          }
        }}
        onPointerUp={(e) => {
          const down = pointerDownRef.current;
          if (down && !draggedRef.current) {
            if (Math.hypot(e.clientX - down.x, e.clientY - down.y) >= DRAG_IGNORE_PX) {
              draggedRef.current = true;
            }
          }
          pointerDownRef.current = null;
        }}
        onPointerCancel={() => {
          pointerDownRef.current = null;
          draggedRef.current = true;
        }}
        onClick={() => {
          if (draggedRef.current) {
            draggedRef.current = false;
            return;
          }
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
          <span className="omg-dictdeck__error" role="alert">
            {s.error}
          </span>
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

      {/* Row 2: Compact scrollable settings pills (engine selection & Parakeet live in Settings) */}
      <div className="omg-dictdeck__row2">
        {parakeetMissing && (
          <ChromeButton
            className="omg-dictdeck__pill omg-dictdeck__pill--recover"
            data-action="dictate-switch-apple"
            onClick={() => props.onEngineChange('apple')}
          >
            {t.switchToApple}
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
            s.deliveryMode !== 'type'
              ? 'omg-dictdeck__pill omg-dictdeck__pill--on'
              : 'omg-dictdeck__pill'
          }
          data-action="dictate-delivery"
          data-delivery={s.deliveryMode}
          onClick={cycleDelivery}
        >
          {deliveryLabel}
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
