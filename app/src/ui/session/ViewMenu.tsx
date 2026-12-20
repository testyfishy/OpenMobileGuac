import { FIT_MODES, type FitMode } from '../../session/viewport/Viewport.ts';
import type { Quality } from '../../session/viewport/remoteSize.ts';
import { ChromeButton } from './ChromeButton.tsx';
import { sessionStrings } from './sessionStrings.ts';
import { CRISP_TEXT_MODES, type CrispTextMode } from './settings.ts';
import { Sheet } from './Sheet.tsx';

export interface ViewMenuProps {
  readonly fitMode: FitMode;
  readonly matchDeviceSize: boolean;
  readonly protocol?: string;
  readonly quality?: Quality;
  readonly onPerformanceMode?: (mode: 'speed' | 'quality') => void;
  readonly onFitMode: (mode: FitMode) => void;
  readonly onResetZoom: () => void;
  readonly onZoom: (factor: number) => void;
  readonly onMatchDeviceSize: (on: boolean) => void;
  readonly telemetryHud?: boolean;
  readonly onTelemetryHud?: (on: boolean) => void;
  readonly crispText?: CrispTextMode;
  readonly onCrispText?: (mode: CrispTextMode) => void;
  readonly onClose: () => void;
  /** The three-finger double tap resets the zoom here (shows the tip); default true. */
  readonly zoomResetGesture?: boolean;
}

/** DSP-1 view modes, quick Speed/Quality toggle, reset zoom (DSP-2) and "match device size" (DSP-4). */
export function ViewMenu({
  fitMode,
  matchDeviceSize,
  protocol,
  quality,
  onPerformanceMode,
  onFitMode,
  onResetZoom,
  onZoom,
  onMatchDeviceSize,
  telemetryHud = false,
  onTelemetryHud,
  crispText = 'crisp',
  onCrispText,
  onClose,
  zoomResetGesture = true,
}: ViewMenuProps) {
  const t = sessionStrings.view;
  const fit = sessionStrings.fitModes;
  const isSpeed = quality === 'fast' || quality === 'low';
  return (
    <Sheet title={t.title} onClose={onClose}>
      {onPerformanceMode && quality && (
        <div className="omg-mode-card">
          <div className="omg-segmented" role="radiogroup" aria-label={t.performanceMode}>
            <ChromeButton
              role="radio"
              aria-checked={isSpeed}
              className={isSpeed ? 'omg-seg omg-seg--on' : 'omg-seg'}
              onClick={() => onPerformanceMode('speed')}
            >
              {t.modeSpeed}
            </ChromeButton>
            <ChromeButton
              role="radio"
              aria-checked={!isSpeed}
              className={!isSpeed ? 'omg-seg omg-seg--on' : 'omg-seg'}
              onClick={() => onPerformanceMode('quality')}
            >
              {t.modeQuality}
            </ChromeButton>
          </div>
          <p className="omg-muted omg-mode-card__hint">
            {isSpeed ? t.modeSpeedHint : t.modeQualityHint}
          </p>
        </div>
      )}
      <div className="omg-choice-list" role="radiogroup" aria-label={t.modeGroup}>
        {FIT_MODES.map((m) => (
          <ChromeButton
            key={m}
            role="radio"
            aria-checked={m === fitMode}
            className={m === fitMode ? 'omg-choice omg-choice--on' : 'omg-choice'}
            onClick={() => onFitMode(m)}
          >
            <span className="omg-choice__label">{fit.labels[m]}</span>
            <span className="omg-choice__hint">{fit.hints[m]}</span>
          </ChromeButton>
        ))}
      </div>
      <div className="omg-sheet__actions">
        <ChromeButton
          className="omg-btn--ghost"
          onClick={() => onZoom(0.8)}
          aria-label={sessionStrings.toolbar.zoomOut}
        >
          {t.zoomOutButton}
        </ChromeButton>
        <ChromeButton
          className="omg-btn--ghost"
          onClick={() => onZoom(1.25)}
          aria-label={sessionStrings.toolbar.zoomIn}
        >
          {t.zoomInButton}
        </ChromeButton>
        <ChromeButton className="omg-btn--ghost" onClick={onResetZoom}>
          {t.resetZoom}
        </ChromeButton>
      </div>
      {zoomResetGesture && <p className="omg-muted">{t.tip}</p>}
      {onCrispText && (
        <div className="omg-mode-card omg-mode-card--sharpness">
          <span className="omg-choice__label omg-mode-card__title">{t.crispText}</span>
          <div
            className="omg-segmented omg-segmented--triple"
            role="radiogroup"
            aria-label={t.crispText}
          >
            {CRISP_TEXT_MODES.map((m) => (
              <ChromeButton
                key={m}
                role="radio"
                aria-checked={m === crispText}
                className={m === crispText ? 'omg-seg omg-seg--on' : 'omg-seg'}
                onClick={() => onCrispText(m)}
              >
                {t.crispTextModes[m]}
              </ChromeButton>
            ))}
          </div>
          <p className="omg-muted omg-mode-card__hint">{t.crispTextHint}</p>
        </div>
      )}
      <ChromeButton
        role="switch"
        aria-checked={matchDeviceSize}
        className="omg-switch-row"
        onClick={() => onMatchDeviceSize(!matchDeviceSize)}
      >
        <span>
          <span className="omg-choice__label">{t.matchDevice}</span>
          <span className="omg-choice__hint">
            {protocol === 'vnc' ? t.matchHintVnc : t.matchHint}
          </span>
        </span>
        <span
          className={matchDeviceSize ? 'omg-switch omg-switch--on' : 'omg-switch'}
          aria-hidden="true"
        />
      </ChromeButton>
      {onTelemetryHud && (
        <ChromeButton
          role="switch"
          aria-checked={telemetryHud}
          className="omg-switch-row"
          onClick={() => onTelemetryHud(!telemetryHud)}
        >
          <span>
            <span className="omg-choice__label">{t.telemetryHud}</span>
            <span className="omg-choice__hint">{t.telemetryHudHint}</span>
          </span>
          <span
            className={telemetryHud ? 'omg-switch omg-switch--on' : 'omg-switch'}
            aria-hidden="true"
          />
        </ChromeButton>
      )}
    </Sheet>
  );
}
