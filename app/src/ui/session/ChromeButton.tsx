import {
  useEffect,
  useRef,
  useState,
  type ButtonHTMLAttributes,
  type MouseEvent,
  type PointerEvent,
  type ReactNode,
} from 'react';

/**
 * Minimum duration (ms) to hold the visual tactile press flash on a 60 Hz IPS display (~5–6
 * frames). Fast 15–40 ms finger taps on iPads (which have no Taptic Engine) would otherwise
 * finish between refresh cycles and show no press feedback at all.
 */
export const TACTILE_FLASH_MS = 90;

/**
 * A button for the session chrome that does not steal focus from the hidden text field:
 * `pointerdown` / `mousedown` default actions (which move focus) are prevented, and the
 * action runs on `click`. `touchstart` is deliberately left alone, since preventing it
 * would also cancel the click on mobile browsers.
 *
 * Also tracks an instantaneous pressed state (`data-pressed`) plus a minimum-frame visual
 * tactile confirmation latch (`data-tactile`) so every tap feels crisp and mechanical on
 * 60 Hz IPS screens without a vibration motor.
 */
export function ChromeButton({
  children,
  className,
  onPointerDown,
  onPointerUp,
  onPointerCancel,
  onPointerLeave,
  onMouseDown,
  type,
  ...rest
}: ButtonHTMLAttributes<HTMLButtonElement> & { children: ReactNode }) {
  const [pressed, setPressed] = useState(false);
  const [tactile, setTactile] = useState(false);
  const timerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  useEffect(
    () => () => {
      if (timerRef.current !== null) clearTimeout(timerRef.current);
    },
    [],
  );

  const armTactile = () => {
    if (timerRef.current !== null) {
      clearTimeout(timerRef.current);
      timerRef.current = null;
    }
    setPressed(true);
    setTactile(true);
  };

  const releaseTactile = () => {
    setPressed(false);
    if (timerRef.current !== null) clearTimeout(timerRef.current);
    timerRef.current = setTimeout(() => {
      timerRef.current = null;
      setTactile(false);
    }, TACTILE_FLASH_MS);
  };

  return (
    <button
      type={type ?? 'button'}
      className={className ? `omg-btn ${className}` : 'omg-btn'}
      data-pressed={pressed ? 'true' : undefined}
      data-tactile={tactile ? 'true' : undefined}
      onPointerDown={(e: PointerEvent<HTMLButtonElement>) => {
        e.preventDefault();
        armTactile();
        onPointerDown?.(e);
      }}
      onPointerUp={(e: PointerEvent<HTMLButtonElement>) => {
        releaseTactile();
        onPointerUp?.(e);
      }}
      onPointerCancel={(e: PointerEvent<HTMLButtonElement>) => {
        releaseTactile();
        onPointerCancel?.(e);
      }}
      onPointerLeave={(e: PointerEvent<HTMLButtonElement>) => {
        if (pressed) releaseTactile();
        onPointerLeave?.(e);
      }}
      onMouseDown={(e: MouseEvent<HTMLButtonElement>) => {
        e.preventDefault();
        onMouseDown?.(e);
      }}
      {...rest}
    >
      {children}
    </button>
  );
}
