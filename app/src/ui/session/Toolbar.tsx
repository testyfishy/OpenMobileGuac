import { forwardRef, useEffect, useRef, useState } from 'react';
import { ChromeButton } from './ChromeButton.tsx';
import { IconChevronDown, IconMenu, IconMore } from './icons.tsx';
import {
  buildSessionActions,
  type SessionAction,
  type SessionActionContext,
  type SessionActionId,
} from './sessionActions.tsx';
import { scrollHint } from './scrollHint.ts';
import { sessionStrings } from './sessionStrings.ts';
import { resolveToolbarItems, type ToolbarStyle } from './toolbarItems.ts';

export interface ToolbarProps {
  /** Effective style (side docks already resolved for the orientation). */
  readonly style: ToolbarStyle;
  readonly labels: 'auto' | 'always' | 'never';
  /** Floating only: expanded row or the small handle. */
  readonly expanded: boolean;
  readonly onExpandedChange: (expanded: boolean) => void;
  /** Immersive: the collapsed handle becomes a thin edge grip. */
  readonly immersive?: boolean;
  /** State and commands of every action. */
  readonly context: SessionActionContext;
  /** The user's row (`toolbarItems`), null = built-in. */
  readonly items: readonly string[] | null;
  readonly onOpenMore: () => void;
  /** Whether the More sheet (or one of its sub-sheets) is currently open. */
  readonly moreActive?: boolean;
  /** Small count on the More button (running transfers). */
  readonly moreBadge?: number;
  /** Omit the trailing More button (e.g. when the Duo system rail provides More). */
  readonly hideMore?: boolean;
  /** Action ids omitted from the toolbar row (e.g. View when shown on the Duo system rail). */
  readonly hiddenIds?: ReadonlySet<string> | undefined;
  /** Interaction anywhere in the toolbar (resets the auto-hide timer). */
  readonly onActivity: () => void;
}

const LONG_PRESS_MS = 500;
const CONFIRM_MS = 3000;

/**
 * Session toolbar. Floating: one compact row over the bottom of the desktop that collapses
 * to a handle on the right edge. Docked (top / bottom / left / right): a static row that
 * the desktop is laid out around (see `setReservedInsets`). Buttons never take focus from
 * the hidden field. "More" is always the last button.
 */
export const Toolbar = forwardRef<HTMLDivElement, ToolbarProps>(function Toolbar(props, ref) {
  const { style, expanded, onExpandedChange, onActivity } = props;
  const t = sessionStrings.toolbar;
  const floating = style === 'floating';
  const badge = props.moreBadge ?? 0;
  const actions = buildSessionActions(props.context);
  const ids: SessionActionId[] = resolveToolbarItems(props.items);
  // Built-in default toolbar includes live voice Dictate right after Keys.
  if (props.items === null && !ids.includes('dictate')) {
    const keysIdx = ids.indexOf('extra-keys');
    if (keysIdx >= 0) ids.splice(keysIdx + 1, 0, 'dictate');
    else ids.push('dictate');
  } else if (props.items?.includes('dictate') && !ids.includes('dictate')) {
    ids.push('dictate');
  }
  // Touch pass-through sends pinches to the remote: offer zoom buttons unless already there.
  if (
    props.context.pointerMode === 'touch' &&
    !ids.includes('zoom-in') &&
    !ids.includes('zoom-out')
  ) {
    ids.splice(ids.indexOf('pointer') + 1, 0, 'zoom-in', 'zoom-out');
  }
  const hidden = props.hiddenIds;
  const row = ids
    .filter((id) => !hidden?.has(id))
    .map((id) => actions[id])
    .filter((a) => a.available);

  if (floating && !expanded) {
    return (
      <div ref={ref} className="omg-toolbar omg-toolbar--collapsed">
        <ChromeButton
          className={props.immersive ? 'omg-handle omg-handle--grip' : 'omg-handle'}
          aria-label={t.show}
          aria-expanded={false}
          onClick={() => onExpandedChange(true)}
        >
          <IconMenu />
          {badge > 0 && <span className="omg-badge-dot" aria-hidden="true" />}
        </ChromeButton>
      </div>
    );
  }

  const cls = [
    'omg-toolbar',
    floating ? 'omg-toolbar--floating' : `omg-toolbar--dock omg-toolbar--${style}`,
  ].join(' ');
  return (
    <div
      ref={ref}
      className={cls}
      role="toolbar"
      aria-label={t.label}
      aria-orientation={style === 'dock-left' || style === 'dock-right' ? 'vertical' : undefined}
      data-labels={props.labels}
      onPointerDownCapture={onActivity}
      onKeyDownCapture={onActivity}
    >
      <div ref={scrollHint} className="omg-toolbar__scroll omg-scrollhint">
        {row.map((a) => (
          <ToolButton key={a.id} action={a} />
        ))}
      </div>
      {!props.hideMore && (
        <ChromeButton
          className={
            props.moreActive ? 'omg-tool omg-tool--more omg-tool--on' : 'omg-tool omg-tool--more'
          }
          aria-label={badge > 0 ? t.moreActionsRunning(badge) : t.moreActions}
          aria-pressed={props.moreActive ?? false}
          aria-haspopup="dialog"
          onClick={props.onOpenMore}
        >
          <IconMore />
          <span className="omg-tool__label">{t.more}</span>
          {badge > 0 && (
            <span className="omg-tool__badge" aria-hidden="true">
              {badge}
            </span>
          )}
        </ChromeButton>
      )}
      {floating && (
        <ChromeButton
          className="omg-tool omg-tool--collapse"
          aria-label={t.hide}
          aria-expanded={true}
          onClick={() => onExpandedChange(false)}
        >
          <IconChevronDown />
        </ChromeButton>
      )}
    </div>
  );
});

function ToolButton({ action: a }: { action: SessionAction }) {
  const pressStart = useRef<number | null>(null);
  const longPressed = useRef(false);
  const [confirm, setConfirm] = useState(false);
  useEffect(() => {
    if (!confirm) return;
    const id = setTimeout(() => setConfirm(false), CONFIRM_MS);
    return () => clearTimeout(id);
  }, [confirm]);
  const t = sessionStrings.toolbar;

  const cls = [
    'omg-tool',
    a.pressed ? 'omg-tool--on' : '',
    a.live ? 'omg-tool--live' : '',
    a.danger ? 'omg-tool--danger' : '',
    confirm ? 'omg-tool--confirm' : '',
  ]
    .filter(Boolean)
    .join(' ');
  const label = confirm ? t.tapAgain : a.label;
  const name = confirm ? t.disconnectConfirm : a.name;
  // Every on/off action says its state; Pointer cycles modes and names the current one.
  const pressable = a.pressed !== undefined && a.id !== 'pointer';
  return (
    <ChromeButton
      className={cls}
      aria-label={name}
      aria-pressed={pressable ? (a.pressed ?? false) : undefined}
      aria-haspopup={a.opensSheet ? 'dialog' : undefined}
      data-action={a.id}
      onPointerDown={
        a.onLongPress
          ? () => {
              pressStart.current = performance.now();
              longPressed.current = false;
            }
          : undefined
      }
      onPointerUp={
        a.onLongPress
          ? () => {
              const start = pressStart.current;
              pressStart.current = null;
              if (start !== null && performance.now() - start >= LONG_PRESS_MS) {
                longPressed.current = true;
                a.onLongPress?.();
              }
            }
          : undefined
      }
      onPointerCancel={() => {
        pressStart.current = null;
      }}
      onContextMenu={a.onLongPress ? (e) => e.preventDefault() : undefined}
      onClick={() => {
        if (longPressed.current) {
          longPressed.current = false;
          return;
        }
        if (a.danger && !confirm) {
          setConfirm(true);
          return;
        }
        setConfirm(false);
        a.onRun();
      }}
    >
      <span className="omg-tool__icon">
        {a.icon}
        {a.live && <span className="omg-tool__live-dot" aria-hidden="true" />}
      </span>
      <span className="omg-tool__label">{label}</span>
      {(a.badge ?? 0) > 0 && (
        <span className="omg-tool__badge" aria-hidden="true">
          {a.badge}
        </span>
      )}
    </ChromeButton>
  );
}
