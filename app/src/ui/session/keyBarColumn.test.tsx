import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import { ChromeButton, TACTILE_FLASH_MS } from './ChromeButton.tsx';
import { KeyBar, type KeyBarProps } from './KeyBar.tsx';
import { ViewMenu } from './ViewMenu.tsx';
import { DEFAULT_SESSION_SETTINGS } from './settings.ts';
import { BUILTIN_KEY_SETS, ESSENTIALS_SET_ID, GENERAL_SET_ID } from '../../session/keys/KeySets.ts';
import { columnGroups, splitTabletRails } from './keyBarLayout.ts';

const noop = () => undefined;
const OFF = { Ctrl: 'off', Alt: 'off', Shift: 'off', Super: 'off', AltGr: 'off' } as const;

function render(extra: Partial<KeyBarProps> = {}): string {
  return renderToStaticMarkup(
    <KeyBar
      modifiers={OFF as KeyBarProps['modifiers']}
      layout={[
        ['Fn', 'Esc', 'Ctrl', 'Tab', 'Left'],
        ['F1', 'F2'],
      ]}
      onKey={noop}
      onModifier={noop}
      onCombo={noop}
      setName="General"
      onNextSet={noop}
      keyboardActive
      onHideKeyboard={noop}
      onSwipeDown={noop}
      {...extra}
    />,
  );
}

describe('key bar as a side column (landscape phones)', () => {
  it('renders one vertical column with the pinned buttons', () => {
    const html = render({ column: 'left' });
    expect(html).toContain('omg-keybar omg-keybar--column omg-keybar--col-left');
    expect(html).toContain('aria-orientation="vertical"');
    expect(html.match(/omg-keybar__col /g)).toHaveLength(1);
    expect(html).toContain('omg-keybar__pinned');
    expect(html).toContain('data-set-switch');
    expect(html).toContain('omg-key--hide-kb');
    // Sticky modifiers keep their state classes.
    expect(html).toContain('omg-key--mod omg-key--off');
  });

  it('stays a row without `column`', () => {
    const html = render();
    expect(html).not.toContain('omg-keybar--column');
    expect(html).toContain('aria-orientation="horizontal"');
    expect(html).not.toContain('omg-keybar__col ');
  });

  it('lists the keys in one column; with Fn on, the F keys come right after Fn', () => {
    const rows = [['Ctrl', 'Fn', 'Esc'], ['F1', 'F2'], ['F3']];
    expect(columnGroups(rows, false)).toEqual([['Ctrl', 'Fn', 'Esc']]);
    expect(columnGroups(rows, true)).toEqual([['Ctrl', 'Fn'], ['F1', 'F2'], ['F3'], ['Esc']]);
    // Fn last: nothing after the F keys.
    expect(columnGroups([['Esc', 'Fn'], ['F1']], true)).toEqual([['Esc', 'Fn'], ['F1']]);
    // No Fn: every row, in order; empty rows dropped.
    expect(columnGroups([['Esc'], [], ['Tab']], false)).toEqual([['Esc'], ['Tab']]);
    expect(columnGroups([], true)).toEqual([]);
  });
});

describe('tablet dual-rail split and rendering (iPad landscape)', () => {
  it('splits Essentials cleanly with canonical modifier order (Esc/Tab/Ctrl/Alt/Shift/Win/Alt+Tab) and primary actions', () => {
    const essentials = BUILTIN_KEY_SETS.find((s) => s.id === ESSENTIALS_SET_ID);
    const split = splitTabletRails(essentials?.rows ?? [], false);
    expect(split.left).toEqual([['Esc', 'Tab', 'Ctrl', 'Alt', 'Shift', 'Super', 'combo:Alt+Tab']]);
    expect(split.right).toEqual([
      ['combo:Ctrl+C', 'combo:Ctrl+V', 'combo:Ctrl+X', 'Enter', 'Backspace'],
    ]);
  });

  it('keeps canonical Esc/Tab/Ctrl/Alt/Shift/Win modifier order uniform across every built-in set', () => {
    for (const id of [ESSENTIALS_SET_ID, GENERAL_SET_ID, 'builtin:windows', 'builtin:mac']) {
      const set = BUILTIN_KEY_SETS.find((s) => s.id === id);
      const split = splitTabletRails(set?.rows ?? [], false);
      expect(split.left[0]?.slice(0, 6)).toEqual(['Esc', 'Tab', 'Ctrl', 'Alt', 'Shift', 'Super']);
    }
  });

  it('keeps Fn-expanded F-keys in the left rail on General without moving action keys', () => {
    const general = BUILTIN_KEY_SETS.find((s) => s.id === GENERAL_SET_ID);
    const off = splitTabletRails(general?.rows ?? [], false);
    const on = splitTabletRails(general?.rows ?? [], true);
    expect(off.left.flat()).toContain('Fn');
    expect(off.left.flat()).not.toContain('F1');
    expect(on.left.flat()).toContain('F1');
    expect(on.left.flat()).toContain('F12');
    expect(on.right.flat()).not.toContain('F1');
  });

  it('renders a multi-layered horizontal tablet bottom deck with primary actions on top and modifiers below', () => {
    const essentials = BUILTIN_KEY_SETS.find((s) => s.id === ESSENTIALS_SET_ID);
    const split = splitTabletRails(essentials?.rows ?? [], false);
    const deckHtml = render({
      tabletDeck: true,
      railGroups: [...split.right, ...split.left],
      setName: 'Essentials',
    });
    expect(deckHtml).toContain('omg-keybar--tablet-deck');
    expect(deckHtml).toContain('aria-orientation="horizontal"');
    expect(deckHtml).toContain('omg-keybar__row--deck-primary');
    expect(deckHtml).toContain('omg-keybar__row--deck-secondary');
    expect(deckHtml).toContain('omg-key--hinted');
    expect(deckHtml).toContain('>Copy<');
    expect(deckHtml).toContain('>Paste<');
    expect(deckHtml).toContain('>Cut<');
    expect(deckHtml).toContain('>Enter<');
    expect(deckHtml).toContain('>Back<');
    expect(deckHtml).toContain('data-set-switch');
    // Primary action row appears before the secondary modifier row.
    expect(deckHtml.indexOf('omg-keybar__row--deck-primary')).toBeLessThan(
      deckHtml.indexOf('omg-keybar__row--deck-secondary'),
    );
  });

  it('keeps a multi-frame 60 Hz IPS tactile flash duration and renders ChromeButton cleanly', () => {
    // At 60 Hz (16.67 ms/frame), >= 80 ms guarantees ~5 frames of visible press feedback.
    expect(TACTILE_FLASH_MS).toBeGreaterThanOrEqual(80);
    expect(TACTILE_FLASH_MS).toBeLessThanOrEqual(120);
    const html = renderToStaticMarkup(<ChromeButton className="omg-key">Ctrl+C</ChromeButton>);
    expect(html).toContain('class="omg-btn omg-key"');
    expect(html).toContain('>Ctrl+C<');
  });

  it('defaults to Speed mode and renders the 1-tap Speed | Quality toggle in ViewMenu', () => {
    expect(DEFAULT_SESSION_SETTINGS.quality).toBe('fast');
    expect(DEFAULT_SESSION_SETTINGS.tapDrag).toBe(false);
    const speedHtml = renderToStaticMarkup(
      <ViewMenu
        fitMode="fit-screen"
        matchDeviceSize
        quality="fast"
        onPerformanceMode={noop}
        onFitMode={noop}
        onResetZoom={noop}
        onZoom={noop}
        onMatchDeviceSize={noop}
        onClose={noop}
      />,
    );
    expect(speedHtml).toContain('omg-mode-card');
    expect(speedHtml).toContain('>Speed<');
    expect(speedHtml).toContain('>Quality<');
    expect(speedHtml).toContain('aria-checked="true"');
  });
});
