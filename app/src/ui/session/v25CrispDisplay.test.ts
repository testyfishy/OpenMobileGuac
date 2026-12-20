import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it, vi } from 'vitest';
import {
  CrispDisplayRenderer,
  computeQuadNdc,
  computeSharpnessUniform,
  parseCssColorToRgb,
  snapDevicePixel,
} from './CrispDisplayRenderer.ts';
import sessionControllerSrc from './SessionController.ts?raw';
import sessionScreenSrc from './SessionScreen.tsx?raw';
import {
  DEFAULT_SESSION_SETTINGS,
  normalizeSessionSettings,
  sanitizeSessionSettingsPatch,
} from './settings.ts';
import { descriptorOf } from './settingsSchema.ts';
import { ViewMenu } from './ViewMenu.tsx';

interface MockGlRecord {
  readonly gl: WebGLRenderingContext;
  readonly calls: {
    texImage2D: number;
    texSubImage2D: number;
    bufferSubData: number;
    drawArrays: number;
    viewport: [number, number, number, number][];
    uniform1f: [unknown, number][];
    uniform2f: [unknown, number, number][];
    clearColor: [number, number, number, number][];
    deleteTexture: number;
    deleteBuffer: number;
    deleteProgram: number;
    deleteShader: number;
  };
}

function createMockGl(): MockGlRecord {
  const calls: MockGlRecord['calls'] = {
    texImage2D: 0,
    texSubImage2D: 0,
    bufferSubData: 0,
    drawArrays: 0,
    viewport: [],
    uniform1f: [],
    uniform2f: [],
    clearColor: [],
    deleteTexture: 0,
    deleteBuffer: 0,
    deleteProgram: 0,
    deleteShader: 0,
  };

  const gl = {
    VERTEX_SHADER: 0x8b31,
    FRAGMENT_SHADER: 0x8b30,
    COMPILE_STATUS: 0x8b81,
    LINK_STATUS: 0x8b82,
    ARRAY_BUFFER: 0x8892,
    DYNAMIC_DRAW: 0x88e8,
    TEXTURE0: 0x84c0,
    TEXTURE_2D: 0x0de1,
    TEXTURE_MIN_FILTER: 0x2801,
    TEXTURE_MAG_FILTER: 0x2800,
    TEXTURE_WRAP_S: 0x2802,
    TEXTURE_WRAP_T: 0x2803,
    LINEAR: 0x2601,
    CLAMP_TO_EDGE: 0x812f,
    UNPACK_FLIP_Y_WEBGL: 0x9240,
    RGBA: 0x1908,
    UNSIGNED_BYTE: 0x1401,
    FLOAT: 0x1406,
    COLOR_BUFFER_BIT: 0x4000,
    TRIANGLE_STRIP: 0x0005,
    createShader: vi.fn((type: number) => ({ kind: 'shader', type })),
    shaderSource: vi.fn(),
    compileShader: vi.fn(),
    getShaderParameter: vi.fn(() => true),
    deleteShader: vi.fn(() => {
      calls.deleteShader++;
    }),
    createProgram: vi.fn(() => ({ kind: 'program' })),
    attachShader: vi.fn(),
    linkProgram: vi.fn(),
    getProgramParameter: vi.fn(() => true),
    deleteProgram: vi.fn(() => {
      calls.deleteProgram++;
    }),
    createBuffer: vi.fn(() => ({ kind: 'buffer' })),
    bindBuffer: vi.fn(),
    bufferData: vi.fn(),
    bufferSubData: vi.fn(() => {
      calls.bufferSubData++;
    }),
    deleteBuffer: vi.fn(() => {
      calls.deleteBuffer++;
    }),
    createTexture: vi.fn(() => ({ kind: 'texture' })),
    activeTexture: vi.fn(),
    bindTexture: vi.fn(),
    pixelStorei: vi.fn(),
    texParameteri: vi.fn(),
    texImage2D: vi.fn(() => {
      calls.texImage2D++;
    }),
    texSubImage2D: vi.fn(() => {
      calls.texSubImage2D++;
    }),
    deleteTexture: vi.fn(() => {
      calls.deleteTexture++;
    }),
    getAttribLocation: vi.fn((_p: unknown, name: string) => (name === 'aPos' ? 0 : 1)),
    getUniformLocation: vi.fn((_p: unknown, name: string) => ({ uniform: name })),
    viewport: vi.fn((x: number, y: number, w: number, h: number) => {
      calls.viewport.push([x, y, w, h]);
    }),
    clearColor: vi.fn((r: number, g: number, b: number, a: number) => {
      calls.clearColor.push([r, g, b, a]);
    }),
    clear: vi.fn(),
    useProgram: vi.fn(),
    enableVertexAttribArray: vi.fn(),
    vertexAttribPointer: vi.fn(),
    uniform1i: vi.fn(),
    uniform1f: vi.fn((loc: unknown, val: number) => {
      calls.uniform1f.push([loc, val]);
    }),
    uniform2f: vi.fn((loc: unknown, x: number, y: number) => {
      calls.uniform2f.push([loc, x, y]);
    }),
    drawArrays: vi.fn(() => {
      calls.drawArrays++;
    }),
  } as unknown as WebGLRenderingContext;

  return { gl, calls };
}

function createFakeCanvas(getContextImpl: (type: string, opts?: unknown) => unknown): {
  canvas: HTMLCanvasElement;
  emit: (event: string, payload?: { preventDefault?: () => void }) => void;
  listenerCount: (event: string) => number;
} {
  const listeners = new Map<string, Set<(e: Event) => void>>();
  const canvas = {
    width: 0,
    height: 0,
    getContext: vi.fn(getContextImpl),
    addEventListener: vi.fn((type: string, fn: (e: Event) => void) => {
      let set = listeners.get(type);
      if (!set) {
        set = new Set();
        listeners.set(type, set);
      }
      set.add(fn);
    }),
    removeEventListener: vi.fn((type: string, fn: (e: Event) => void) => {
      listeners.get(type)?.delete(fn);
    }),
  } as unknown as HTMLCanvasElement;

  return {
    canvas,
    emit: (event, payload) => {
      const ev = { preventDefault: vi.fn(), ...payload } as unknown as Event;
      for (const fn of listeners.get(event) ?? []) fn(ev);
    },
    listenerCount: (event) => listeners.get(event)?.size ?? 0,
  };
}

describe('Opt-12 CrispDisplayRenderer pure math helpers', () => {
  it('computes mode- and scale-modulated sharpness uniforms accurately', () => {
    expect(computeSharpnessUniform('off', 1.44)).toBe(0);
    expect(computeSharpnessUniform('off', 4.0)).toBe(0);

    // Full base sharpness across [0.4, 2.5), including iPhone Duo & iPad 13" (~1.44x).
    expect(computeSharpnessUniform('subtle', 1.44)).toBeCloseTo(0.42, 6);
    expect(computeSharpnessUniform('crisp', 1.44)).toBeCloseTo(0.78, 6);
    expect(computeSharpnessUniform('crisp', 0.4)).toBeCloseTo(0.78, 6);
    expect(computeSharpnessUniform('crisp', 2.49)).toBeCloseTo(0.78, 6);

    // Deep pinch-zoom (>= 3.0) tapers smoothly down toward 0.25 * base.
    const at3 = computeSharpnessUniform('crisp', 3.0);
    const at4 = computeSharpnessUniform('crisp', 4.0);
    const at6 = computeSharpnessUniform('crisp', 6.0);
    expect(at3).toBeLessThan(0.78);
    expect(at4).toBeLessThan(at3);
    expect(at6).toBeCloseTo(0.78 * 0.25, 6);

    // Invalid scales fall back safely to full base sharpness.
    expect(computeSharpnessUniform('crisp', Number.NaN)).toBeCloseTo(0.78, 6);
    expect(computeSharpnessUniform('subtle', 0)).toBeCloseTo(0.42, 6);
  });

  it('snaps device pixels and maps top-left CSS rects cleanly into WebGL NDC', () => {
    expect(snapDevicePixel(10.3, 2)).toBe(10.5);
    expect(snapDevicePixel(10.1, 3)).toBeCloseTo(10, 6);
    expect(snapDevicePixel(-0, 2)).toBe(0);

    const full = computeQuadNdc(
      { translateX: 0, translateY: 0, scale: 0.5, remoteWidth: 1920, remoteHeight: 1080 },
      960,
      540,
      3,
    );
    expect(full.left).toBeCloseTo(-1, 6);
    expect(full.right).toBeCloseTo(1, 6);
    expect(full.top).toBeCloseTo(1, 6);
    expect(full.bottom).toBeCloseTo(-1, 6);
    expect(full.destPhysWidth).toBeCloseTo(2880, 4);
    expect(full.destPhysHeight).toBeCloseTo(1620, 4);
  });

  it('parses CSS rgb/rgba/#hex stage colours with dark slate fallback and rejects alpha 0', () => {
    const fallback = [19 / 255, 21 / 255, 26 / 255];
    expect(parseCssColorToRgb('#13151a')).toEqual(fallback);
    expect(parseCssColorToRgb('rgb(18, 21, 27)')).toEqual([18 / 255, 21 / 255, 27 / 255]);
    expect(parseCssColorToRgb('rgba(255, 0, 128, 0.9)')).toEqual([1, 0, 128 / 255]);
    expect(parseCssColorToRgb('#fff')).toEqual([1, 1, 1]);
    expect(parseCssColorToRgb('rgba(0, 0, 0, 0)')).toEqual(fallback);
    expect(parseCssColorToRgb('rgb(0 0 0 / 0%)')).toEqual(fallback);
    expect(parseCssColorToRgb('transparent')).toEqual(fallback);
    expect(parseCssColorToRgb('invalid')).toEqual(fallback);
  });
});

describe('Opt-12 CrispDisplayRenderer WebGL lifecycle & texture upload', () => {
  it('fails gracefully without throwing when WebGL is unavailable (jsdom / legacy WebView)', () => {
    const { canvas } = createFakeCanvas(() => null);
    const renderer = new CrispDisplayRenderer(canvas);
    expect(renderer.isSupported()).toBe(false);
    expect(renderer.isActive()).toBe(false);
    expect(renderer.uploadSource({ width: 1920, height: 1080 } as HTMLCanvasElement)).toBe(false);
    expect(
      renderer.render({
        translateX: 0,
        translateY: 0,
        scale: 0.5,
        remoteWidth: 1920,
        remoteHeight: 1080,
        mode: 'crisp',
      }),
    ).toBe(false);
    expect(() => renderer.dispose()).not.toThrow();
  });

  it('falls back to WebGL1 when WebGL2 is unavailable, sizes 1:1 physical pixels, and uses texSubImage2D on steady-state frames', () => {
    const mock = createMockGl();
    const { canvas } = createFakeCanvas((type) => (type === 'webgl' ? mock.gl : null));
    const renderer = new CrispDisplayRenderer(canvas, {
      clearColor: parseCssColorToRgb('#13151a'),
    });

    expect(renderer.isSupported()).toBe(true);
    expect(renderer.isActive()).toBe(false);

    // Exact 1:1 physical OLED backing store on iPhone Duo inner-landscape (3x DPR).
    renderer.resize(875, 669, 3);
    expect(canvas.width).toBe(2625);
    expect(canvas.height).toBe(2007);
    expect(mock.calls.viewport).toEqual([[0, 0, 2625, 2007]]);

    // First upload allocates texture via texImage2D; same-size frames reuse via texSubImage2D.
    const frame1920 = { width: 1920, height: 1080 } as HTMLCanvasElement;
    expect(renderer.uploadSource(frame1920)).toBe(true);
    expect(mock.calls.texImage2D).toBe(1);
    expect(mock.calls.texSubImage2D).toBe(0);
    expect(renderer.isActive()).toBe(false); // Not active until first draw succeeds!

    expect(renderer.uploadSource(frame1920)).toBe(true);
    expect(mock.calls.texImage2D).toBe(1);
    expect(mock.calls.texSubImage2D).toBe(1);

    // First render updates quad vertices and draws 4-vertex TRIANGLE_STRIP.
    expect(
      renderer.render({
        translateX: 0,
        translateY: 42.8,
        scale: 875 / 1920,
        remoteWidth: 1920,
        remoteHeight: 1080,
        mode: 'crisp',
      }),
    ).toBe(true);
    expect(renderer.isActive()).toBe(true);
    expect(mock.calls.drawArrays).toBe(1);
    expect(mock.calls.bufferSubData).toBe(1);

    // Steady-state frame with identical viewport skips redundant bufferSubData.
    expect(
      renderer.render({
        translateX: 0,
        translateY: 42.8,
        scale: 875 / 1920,
        remoteWidth: 1920,
        remoteHeight: 1080,
        mode: 'crisp',
      }),
    ).toBe(true);
    expect(mock.calls.drawArrays).toBe(2);
    expect(mock.calls.bufferSubData).toBe(1);

    // Remote desktop resolution change reallocates texture with texImage2D once.
    expect(renderer.uploadSource({ width: 2560, height: 1440 } as HTMLCanvasElement)).toBe(true);
    expect(mock.calls.texImage2D).toBe(2);
    expect(mock.calls.texSubImage2D).toBe(1);

    // Verify sharpness uniform was pushed (~0.78 for 1.37x physical scale on iPhone Duo).
    const lastSharpness = mock.calls.uniform1f[mock.calls.uniform1f.length - 1]?.[1];
    expect(lastSharpness).toBeCloseTo(0.78, 5);

    renderer.dispose();
  });

  it('invalidates stale textures across reconnects via invalidateTexture()', () => {
    const mock = createMockGl();
    const { canvas } = createFakeCanvas((type) => (type === 'webgl2' ? mock.gl : null));
    const renderer = new CrispDisplayRenderer(canvas);
    renderer.resize(800, 600, 2);

    const src = { width: 1280, height: 720 } as HTMLCanvasElement;
    expect(renderer.uploadSource(src)).toBe(true);
    expect(
      renderer.render({
        translateX: 0,
        translateY: 0,
        scale: 0.625,
        remoteWidth: 1280,
        remoteHeight: 720,
        mode: 'crisp',
      }),
    ).toBe(true);
    expect(renderer.hasUploadedTexture()).toBe(true);
    expect(renderer.isActive()).toBe(true);

    // Reconnect teardown invalidates texture: renderer refuses to draw stale GPU contents.
    renderer.invalidateTexture();
    expect(renderer.hasUploadedTexture()).toBe(false);
    expect(renderer.isActive()).toBe(false);
    expect(
      renderer.render({
        translateX: 0,
        translateY: 0,
        scale: 0.625,
        remoteWidth: 1280,
        remoteHeight: 720,
        mode: 'crisp',
      }),
    ).toBe(false);

    // Fresh upload from the new connection resumes rendering cleanly.
    expect(renderer.uploadSource(src)).toBe(true);
    expect(
      renderer.render({
        translateX: 0,
        translateY: 0,
        scale: 0.625,
        remoteWidth: 1280,
        remoteHeight: 720,
        mode: 'crisp',
      }),
    ).toBe(true);
    expect(renderer.isActive()).toBe(true);
    renderer.dispose();
  });

  it('handles webglcontextlost fallback, webglcontextrestored recovery, and clean dispose()', () => {
    const mock = createMockGl();
    const { canvas, emit, listenerCount } = createFakeCanvas((type) =>
      type === 'webgl2' ? mock.gl : null,
    );
    const onFallback = vi.fn();
    const onRestored = vi.fn();

    const renderer = new CrispDisplayRenderer(canvas, { onFallback, onRestored });
    renderer.resize(800, 600, 2);
    renderer.uploadSource({ width: 1280, height: 720 } as HTMLCanvasElement);
    renderer.render({
      translateX: 0,
      translateY: 0,
      scale: 0.625,
      remoteWidth: 1280,
      remoteHeight: 720,
      mode: 'subtle',
    });
    expect(renderer.isActive()).toBe(true);
    expect(listenerCount('webglcontextlost')).toBe(1);
    expect(listenerCount('webglcontextrestored')).toBe(1);

    // Context lost: prevents default, triggers fallback, marks context lost.
    const preventDefault = vi.fn();
    emit('webglcontextlost', { preventDefault });
    expect(preventDefault).toHaveBeenCalledTimes(1);
    expect(onFallback).toHaveBeenCalledTimes(1);
    expect(renderer.isContextLost()).toBe(true);
    expect(renderer.isSupported()).toBe(false);
    expect(renderer.isActive()).toBe(false);

    // Context restored: recompiles pipeline, restores viewport, notifies caller.
    emit('webglcontextrestored');
    expect(onRestored).toHaveBeenCalledTimes(1);
    expect(renderer.isContextLost()).toBe(false);
    expect(renderer.isSupported()).toBe(true);

    // Clean disposal deletes GPU objects, removes listeners, and zeroes canvas VRAM.
    renderer.dispose();
    expect(mock.calls.deleteTexture).toBe(1);
    expect(mock.calls.deleteBuffer).toBe(1);
    expect(mock.calls.deleteProgram).toBe(1);
    expect(mock.calls.deleteShader).toBe(2);
    expect(listenerCount('webglcontextlost')).toBe(0);
    expect(listenerCount('webglcontextrestored')).toBe(0);
    expect(canvas.width).toBe(0);
    expect(canvas.height).toBe(0);
  });
});

describe('Opt-12 crispText setting, schema, ViewMenu & SessionScreen wiring', () => {
  it('defaults crispText to crisp and normalizes / sanitizes stored values safely', () => {
    expect(DEFAULT_SESSION_SETTINGS.crispText).toBe('crisp');
    expect(normalizeSessionSettings({ crispText: 'off' }).crispText).toBe('off');
    expect(normalizeSessionSettings({ crispText: 'subtle' }).crispText).toBe('subtle');
    expect(normalizeSessionSettings({ crispText: 'crisp' }).crispText).toBe('crisp');
    expect(normalizeSessionSettings({ crispText: 'bogus' as unknown as 'crisp' }).crispText).toBe(
      'crisp',
    );
    expect(sanitizeSessionSettingsPatch({ crispText: 'subtle' })).toEqual({ crispText: 'subtle' });
    expect(sanitizeSessionSettingsPatch({ crispText: 'invalid' })).toEqual({ crispText: 'crisp' });

    const desc = descriptorOf('crispText');
    expect(desc?.section).toBe('display');
    expect(desc?.control).toBe('choice');
    if (desc?.control === 'choice') {
      expect(desc.options).toEqual(['off', 'subtle', 'crisp']);
    }
  });

  it('renders the 3-way Text sharpness segmented control in ViewMenu and wires crispCanvas in SessionScreen', () => {
    const html = renderToStaticMarkup(
      createElement(ViewMenu, {
        fitMode: 'fit-screen',
        matchDeviceSize: true,
        crispText: 'subtle',
        onCrispText: () => undefined,
        onFitMode: () => undefined,
        onResetZoom: () => undefined,
        onZoom: () => undefined,
        onMatchDeviceSize: () => undefined,
        onClose: () => undefined,
      }),
    );
    expect(html).toContain('Text sharpness');
    expect(html).toContain('GPU Contrast-Adaptive Sharpening on high-DPI displays.');
    expect(html).toContain('>Off<');
    expect(html).toContain('>Subtle<');
    expect(html).toContain('>Crisp<');
    expect(html).toMatch(/aria-checked="true"[^>]*>Subtle</);

    expect(sessionScreenSrc).toContain('className="omg-crisp-canvas"');
    expect(sessionScreenSrc).toContain('crispCanvas: crispCanvasRef.current');
    expect(sessionScreenSrc).toContain('crispText={settings.crispText}');
    expect(sessionScreenSrc).toContain(
      'onCrispText={(mode) => onSettingsChange({ crispText: mode })}',
    );
  });

  it('uses visibility: hidden/visible for .omg-crisp-canvas and enforces SessionController WebGL & modal safety contracts', () => {
    const proc = (
      globalThis as {
        process?: {
          getBuiltinModule?: (id: string) => {
            readFileSync: (path: URL, encoding: 'utf8') => string;
          };
        };
      }
    ).process;
    const fs = proc?.getBuiltinModule?.('node:fs');
    if (!fs) throw new Error('Expected Node >= 22 runtime for CSS contract test');
    const sessionScreenCss = fs.readFileSync(
      new URL('./SessionScreen.css', import.meta.url),
      'utf8',
    );

    // P1 #5 + v2.5.1: compositor GraphicsLayer stays alive on iOS WKWebView (never display: none)
    // and uses visibility: inherit (NEVER visibility: visible) so .session-slot-hidden hides the
    // WebGL canvas when pressing Back to minimize a session.
    expect(sessionScreenCss).toMatch(/\.omg-crisp-canvas\s*\{[^}]*visibility:\s*hidden;/);
    expect(sessionScreenCss).toMatch(
      /\.omg-crisp-canvas\[data-active='true'\]\s*\{[^}]*visibility:\s*inherit;/,
    );
    const cssNoComments = sessionScreenCss.replace(/\/\*[\s\S]*?\*\//g, '');
    expect(cssNoComments).not.toMatch(/visibility:\s*visible/);
    expect(sessionScreenCss).not.toMatch(/\.omg-crisp-canvas\s*\{[^}]*display:\s*none;/);

    // P1 #5: dataset['active'] = 'true' precedes renderer.render(...)
    const activeIdx = sessionControllerSrc.indexOf(
      "this.els.crispCanvas.dataset['active'] = 'true'",
    );
    const renderIdx = sessionControllerSrc.indexOf('const ok = renderer.render({');
    expect(activeIdx).toBeGreaterThan(-1);
    expect(renderIdx).toBeGreaterThan(activeIdx);

    // P1 #3 & #4 & P2 #9/#11/#12 contracts
    expect(sessionControllerSrc).toContain(
      'if (this.crispFrame !== null && (uploadIfDirty || !this.crispTextureDirty))',
    );
    expect(sessionControllerSrc).toContain('if (this.crispActive) this.renderCrispNow(true);');
    expect(sessionControllerSrc).toContain('this.crispRenderer?.invalidateTexture();');
    expect(sessionControllerSrc).toContain('document.querySelector(\'[aria-modal="true"]\')');
  });
});
