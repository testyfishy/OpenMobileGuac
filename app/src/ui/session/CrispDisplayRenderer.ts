/**
 * Opt-12: Native-Resolution WebGL Catmull-Rom Bicubic + AMD FidelityFX CAS
 * (Contrast Adaptive Sharpening) crisp text renderer.
 *
 * Renders the remote desktop framebuffer directly into a 1:1 physical-pixel WebGL canvas
 * (WebGL2 with automatic WebGL1 fallback) positioned in exact device-pixel NDC coordinates,
 * avoiding CSS `transform: scale()` bilinear blur and eliminating wasted shader pixels
 * outside the remote desktop rect.
 */

import type { CrispTextMode } from './settings.ts';

export interface CrispDisplayRendererOptions {
  /** Called if WebGL cannot be initialized or the GPU context is lost. */
  readonly onFallback?: () => void;
  /** Called after a lost WebGL context is successfully restored and recompiled. */
  readonly onRestored?: () => void;
  /** Stage clear colour in normalized linear/sRGB [0..1] RGB (default: `#13151a`). */
  readonly clearColor?: readonly [number, number, number];
}

export interface CrispRenderParams {
  /** Viewport X translation in CSS pixels (origin top-left of stage). */
  readonly translateX: number;
  /** Viewport Y translation in CSS pixels (origin top-left of stage). */
  readonly translateY: number;
  /** Viewport scale (CSS pixels per remote pixel). */
  readonly scale: number;
  /** Remote framebuffer width in pixels. */
  readonly remoteWidth: number;
  /** Remote framebuffer height in pixels. */
  readonly remoteHeight: number;
  /** User-selected sharpness mode (`'off' | 'subtle' | 'crisp'`). */
  readonly mode: CrispTextMode;
  /** When true (default), snap destination origin to physical device pixels. */
  readonly settled?: boolean;
}

export interface QuadNdc {
  readonly left: number;
  readonly right: number;
  readonly top: number;
  readonly bottom: number;
  readonly destPhysWidth: number;
  readonly destPhysHeight: number;
}

const DEFAULT_CLEAR_RGB: readonly [number, number, number] = [19 / 255, 21 / 255, 26 / 255];

const VERTEX_SHADER_SRC = `
attribute vec2 aPos;
attribute vec2 aUv;
varying vec2 vUv;

void main() {
  vUv = aUv;
  gl_Position = vec4(aPos, 0.0, 1.0);
}
`;

// WebGL1-compatible GLSL ES 1.00: works identically on WebGL2 and WebGL1 (iOS Metal, ANGLE, Mali, Adreno).
const FRAGMENT_SHADER_SRC = `
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

uniform sampler2D uTex;
uniform vec2 uTexSize;
uniform vec2 uInvTexSize;
uniform vec2 uInvDestSize;
uniform float uSharpness;

varying vec2 vUv;

// 5-tap optimized Catmull-Rom bicubic resampling (normalized cross weights).
vec3 sampleCatmullRom5(vec2 uv) {
  vec2 texPos = uv * uTexSize;
  vec2 tc1 = floor(texPos - 0.5) + 0.5;
  vec2 f = texPos - tc1;
  vec2 f2 = f * f;
  vec2 f3 = f2 * f;

  vec2 w0 = f2 - 0.5 * (f3 + f);
  vec2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
  vec2 w3 = 0.5 * (f3 - f2);
  vec2 w2 = 1.0 - w0 - w1 - w3;

  vec2 w12 = w1 + w2;
  vec2 offset12 = w2 / max(w12, vec2(1e-5));

  vec2 tc0 = (tc1 - 1.0) * uInvTexSize;
  vec2 tc3 = (tc1 + 2.0) * uInvTexSize;
  vec2 tc12 = (tc1 + offset12) * uInvTexSize;

  float wt0 = w12.x * w0.y;
  float wt1 = w0.x * w12.y;
  float wt2 = w12.x * w12.y;
  float wt3 = w3.x * w12.y;
  float wt4 = w12.x * w3.y;

  vec3 col =
    texture2D(uTex, vec2(tc12.x, tc0.y)).rgb * wt0 +
    texture2D(uTex, vec2(tc0.x, tc12.y)).rgb * wt1 +
    texture2D(uTex, vec2(tc12.x, tc12.y)).rgb * wt2 +
    texture2D(uTex, vec2(tc3.x, tc12.y)).rgb * wt3 +
    texture2D(uTex, vec2(tc12.x, tc3.y)).rgb * wt4;

  return clamp(col / (wt0 + wt1 + wt2 + wt3 + wt4), 0.0, 1.0);
}

void main() {
  vec3 c = sampleCatmullRom5(vUv);
  if (uSharpness <= 0.001) {
    gl_FragColor = vec4(c, 1.0);
    return;
  }

  vec2 stepUv = max(uInvTexSize, uInvDestSize);
  vec3 a = texture2D(uTex, vUv + vec2(0.0, -stepUv.y)).rgb;
  vec3 b = texture2D(uTex, vUv + vec2(-stepUv.x, 0.0)).rgb;
  vec3 d = texture2D(uTex, vUv + vec2(stepUv.x, 0.0)).rgb;
  vec3 e = texture2D(uTex, vUv + vec2(0.0, stepUv.y)).rgb;

  // AMD FidelityFX CAS (Contrast Adaptive Sharpening): halo-free adaptive cross pass.
  vec3 mn = min(min(min(a, b), min(d, e)), c);
  vec3 mx = max(max(max(a, b), max(d, e)), c);
  vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
  float peak = -1.0 / mix(8.0, 5.0, clamp(uSharpness, 0.0, 1.0));
  vec3 w = amp * peak;
  vec3 outColor = clamp((c + (a + b + d + e) * w) / (1.0 + 4.0 * w), 0.0, 1.0);

  gl_FragColor = vec4(outColor, 1.0);
}
`;

/** Snap a CSS coordinate to the physical device-pixel grid. */
export function snapDevicePixel(v: number, dpr: number): number {
  const r = Number.isFinite(dpr) && dpr > 0 ? dpr : 1;
  const snapped = Math.round(v * r) / r;
  return snapped === 0 ? 0 : snapped;
}

/**
 * Pure helper mapping user `CrispTextMode` and `effectivePhysicalScale` (`viewport.scale * dpr`)
 * to the shader's `uSharpness` uniform in `[0, 1]`.
 *
 * - `'off'` -> `0`
 * - `'subtle'` -> base `0.42`
 * - `'crisp'` -> base `0.78`
 * - For `0.4 <= effectivePhysicalScale < 2.5` (including ~1.44x on iPhone Duo & iPad 13"),
 *   applies full base sharpness.
 * - For deep pinch-zoom (`>= 2.5`, notably `>= 3.0`), smoothly tapers toward `0.25 * base`
 *   so magnified remote pixels do not look over-sharpened.
 */
export function computeSharpnessUniform(
  mode: CrispTextMode,
  effectivePhysicalScale: number,
): number {
  if (mode === 'off') return 0;
  const base = mode === 'subtle' ? 0.42 : 0.78;
  const s =
    Number.isFinite(effectivePhysicalScale) && effectivePhysicalScale > 0
      ? effectivePhysicalScale
      : 1;
  if (s >= 2.5) {
    const t = Math.min(1, (s - 2.5) / 2.5);
    const smooth = t * t * (3 - 2 * t);
    return base * (1 - 0.75 * smooth);
  }
  if (s < 0.4) {
    const t = Math.max(0, s / 0.4);
    return base * (0.5 + 0.5 * t);
  }
  return base;
}

/**
 * Computes exact WebGL NDC coordinates for the remote desktop quad inside a stage of
 * `cssWidth x cssHeight` at `dpr`, using top-left origin without `UNPACK_FLIP_Y_WEBGL`.
 */
export function computeQuadNdc(
  params: Pick<
    CrispRenderParams,
    'translateX' | 'translateY' | 'scale' | 'remoteWidth' | 'remoteHeight' | 'settled'
  >,
  cssWidth: number,
  cssHeight: number,
  dpr: number,
): QuadNdc {
  const safeDpr = Number.isFinite(dpr) && dpr > 0 ? dpr : 1;
  const safeW = Math.max(1e-3, cssWidth);
  const safeH = Math.max(1e-3, cssHeight);
  const settled = params.settled !== false;
  const x0 = settled ? snapDevicePixel(params.translateX, safeDpr) : params.translateX;
  const y0 = settled ? snapDevicePixel(params.translateY, safeDpr) : params.translateY;
  const w = params.remoteWidth * params.scale;
  const h = params.remoteHeight * params.scale;
  const x1 = x0 + w;
  const y1 = y0 + h;

  return {
    left: (x0 / safeW) * 2 - 1,
    right: (x1 / safeW) * 2 - 1,
    top: 1 - (y0 / safeH) * 2,
    bottom: 1 - (y1 / safeH) * 2,
    destPhysWidth: Math.max(1, w * safeDpr),
    destPhysHeight: Math.max(1, h * safeDpr),
  };
}

/** Parses a CSS `rgb(...)`, `rgba(...)`, or `#hex` colour into normalized `[r, g, b]` in `[0, 1]`. */
export function parseCssColorToRgb(
  color: string | null | undefined,
  fallback: readonly [number, number, number] = DEFAULT_CLEAR_RGB,
): readonly [number, number, number] {
  if (!color) return fallback;
  const trimmed = color.trim();
  const rgbMatch =
    /^rgba?\(\s*([\d.]+)\s*[,\s]\s*([\d.]+)\s*[,\s]\s*([\d.]+)(?:\s*[,/]\s*([\d.]+%?))?\s*\)$/i.exec(
      trimmed,
    );
  if (rgbMatch) {
    const alphaRaw = rgbMatch[4];
    if (alphaRaw !== undefined) {
      const alpha = alphaRaw.endsWith('%') ? Number(alphaRaw.slice(0, -1)) / 100 : Number(alphaRaw);
      if (!Number.isFinite(alpha) || alpha <= 0) return fallback;
    }
    const r = Number(rgbMatch[1]);
    const g = Number(rgbMatch[2]);
    const b = Number(rgbMatch[3]);
    if (Number.isFinite(r) && Number.isFinite(g) && Number.isFinite(b)) {
      return [
        Math.min(1, Math.max(0, r / 255)),
        Math.min(1, Math.max(0, g / 255)),
        Math.min(1, Math.max(0, b / 255)),
      ];
    }
  }
  const hex = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(trimmed);
  if (hex) {
    const h = hex[1] ?? '';
    if (h.length === 3) {
      const r = parseInt((h[0] ?? '0') + (h[0] ?? '0'), 16) / 255;
      const g = parseInt((h[1] ?? '0') + (h[1] ?? '0'), 16) / 255;
      const b = parseInt((h[2] ?? '0') + (h[2] ?? '0'), 16) / 255;
      return [r, g, b];
    }
    if (h.length === 6) {
      const r = parseInt(h.slice(0, 2), 16) / 255;
      const g = parseInt(h.slice(2, 4), 16) / 255;
      const b = parseInt(h.slice(4, 6), 16) / 255;
      return [r, g, b];
    }
  }
  return fallback;
}

type GlContext = WebGL2RenderingContext | WebGLRenderingContext;

interface UniformLocations {
  readonly uTex: WebGLUniformLocation | null;
  readonly uTexSize: WebGLUniformLocation | null;
  readonly uInvTexSize: WebGLUniformLocation | null;
  readonly uInvDestSize: WebGLUniformLocation | null;
  readonly uSharpness: WebGLUniformLocation | null;
}

export class CrispDisplayRenderer {
  private readonly canvas: HTMLCanvasElement;
  private readonly opts: CrispDisplayRendererOptions;
  private gl: GlContext | null = null;
  private program: WebGLProgram | null = null;
  private vertexShader: WebGLShader | null = null;
  private fragmentShader: WebGLShader | null = null;
  private buffer: WebGLBuffer | null = null;
  private texture: WebGLTexture | null = null;
  private uniforms: UniformLocations | null = null;
  private aPosLoc = -1;
  private aUvLoc = -1;

  private cssWidth = 0;
  private cssHeight = 0;
  private dpr = 1;
  private texWidth = 0;
  private texHeight = 0;
  private hasTexture = false;
  private hasDrawn = false;
  private contextLost = false;
  private disposed = false;
  private clearColor: readonly [number, number, number];

  // Pre-allocated vertex buffer data: 4 vertices * (x, y, u, v) for TRIANGLE_STRIP.
  private readonly quadVerts = new Float32Array([
    -1,
    1,
    0,
    0, // top-left
    1,
    1,
    1,
    0, // top-right
    -1,
    -1,
    0,
    1, // bottom-left
    1,
    -1,
    1,
    1, // bottom-right
  ]);
  private lastNdcLeft = NaN;
  private lastNdcRight = NaN;
  private lastNdcTop = NaN;
  private lastNdcBottom = NaN;

  private readonly onContextLost = (e: Event): void => {
    e.preventDefault();
    this.contextLost = true;
    this.hasTexture = false;
    this.hasDrawn = false;
    this.texWidth = 0;
    this.texHeight = 0;
    this.program = null;
    this.vertexShader = null;
    this.fragmentShader = null;
    this.buffer = null;
    this.texture = null;
    this.uniforms = null;
    this.lastNdcLeft = NaN;
    this.opts.onFallback?.();
  };

  private readonly onContextRestored = (): void => {
    if (this.disposed) return;
    this.contextLost = false;
    if (this.initResources()) {
      if (this.cssWidth > 0 && this.cssHeight > 0) {
        this.resize(this.cssWidth, this.cssHeight, this.dpr);
      }
      this.opts.onRestored?.();
    } else {
      this.opts.onFallback?.();
    }
  };

  constructor(canvas: HTMLCanvasElement, options: CrispDisplayRendererOptions = {}) {
    this.canvas = canvas;
    this.opts = options;
    this.clearColor = options.clearColor ?? DEFAULT_CLEAR_RGB;

    const glOpts: WebGLContextAttributes = {
      alpha: false,
      antialias: false,
      depth: false,
      stencil: false,
      preserveDrawingBuffer: false,
      powerPreference: 'high-performance',
    };

    try {
      const ctx =
        (canvas.getContext('webgl2', glOpts) as WebGL2RenderingContext | null) ||
        (canvas.getContext('webgl', glOpts) as WebGLRenderingContext | null);
      this.gl = ctx;
    } catch {
      this.gl = null;
    }

    if (!this.gl) return;

    canvas.addEventListener('webglcontextlost', this.onContextLost, false);
    canvas.addEventListener('webglcontextrestored', this.onContextRestored, false);

    if (!this.initResources()) {
      this.dispose();
    }
  }

  /** True when a valid WebGL context and compiled shader pipeline are ready. */
  isSupported(): boolean {
    return this.gl !== null && this.program !== null && !this.disposed && !this.contextLost;
  }

  /** True while the WebGL context is temporarily lost and awaiting `webglcontextrestored`. */
  isContextLost(): boolean {
    return this.contextLost && !this.disposed;
  }

  /** True once at least one valid remote frame texture has been uploaded and drawn. */
  isActive(): boolean {
    return this.isSupported() && this.hasTexture && this.hasDrawn;
  }

  /** True once a source frame texture has been uploaded since init or context restore. */
  hasUploadedTexture(): boolean {
    return this.hasTexture && this.texWidth > 0 && this.texHeight > 0;
  }

  /** Marks any previously uploaded GPU texture stale (e.g. across reconnects). */
  invalidateTexture(): void {
    this.hasTexture = false;
    this.hasDrawn = false;
  }

  setClearColor(rgb: readonly [number, number, number]): void {
    this.clearColor = rgb;
  }

  /** Sizes the WebGL backing store to exact 1:1 physical device pixels and updates `gl.viewport`. */
  resize(cssWidth: number, cssHeight: number, dpr: number): void {
    const safeDpr = Number.isFinite(dpr) && dpr > 0 ? dpr : 1;
    const safeW = Number.isFinite(cssWidth) && cssWidth > 0 ? cssWidth : 0;
    const safeH = Number.isFinite(cssHeight) && cssHeight > 0 ? cssHeight : 0;
    this.cssWidth = safeW;
    this.cssHeight = safeH;
    this.dpr = safeDpr;
    if (!this.isSupported() || !this.gl || safeW <= 0 || safeH <= 0) return;

    const physW = Math.max(1, Math.round(safeW * safeDpr));
    const physH = Math.max(1, Math.round(safeH * safeDpr));
    if (this.canvas.width !== physW) this.canvas.width = physW;
    if (this.canvas.height !== physH) this.canvas.height = physH;
    this.gl.viewport(0, 0, physW, physH);
  }

  /**
   * Uploads the remote framebuffer canvas/bitmap into the GPU texture.
   * Uses `texSubImage2D` when dimensions are unchanged to avoid GPU texture reallocation.
   */
  uploadSource(source: HTMLCanvasElement | ImageBitmap): boolean {
    const gl = this.gl;
    if (!this.isSupported() || !gl || !this.texture) return false;
    const w = source.width;
    const h = source.height;
    if (w <= 0 || h <= 0) return false;

    try {
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, this.texture);
      if (w === this.texWidth && h === this.texHeight) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, source);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, source);
        this.texWidth = w;
        this.texHeight = h;
      }
      this.hasTexture = true;
      return true;
    } catch {
      return false;
    }
  }

  /** Renders the sharpened remote desktop quad at exact snapped physical-pixel NDC coordinates. */
  render(params: CrispRenderParams): boolean {
    const gl = this.gl;
    const u = this.uniforms;
    if (
      !this.isSupported() ||
      !gl ||
      !this.program ||
      !this.buffer ||
      !this.texture ||
      !u ||
      !this.hasTexture ||
      this.texWidth <= 0 ||
      this.texHeight <= 0 ||
      this.cssWidth <= 0 ||
      this.cssHeight <= 0 ||
      params.remoteWidth <= 0 ||
      params.remoteHeight <= 0 ||
      !Number.isFinite(params.scale) ||
      params.scale <= 0
    ) {
      return false;
    }

    try {
      const quad = computeQuadNdc(params, this.cssWidth, this.cssHeight, this.dpr);

      gl.clearColor(this.clearColor[0], this.clearColor[1], this.clearColor[2], 1.0);
      gl.clear(gl.COLOR_BUFFER_BIT);

      gl.useProgram(this.program);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, this.texture);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);

      if (
        quad.left !== this.lastNdcLeft ||
        quad.right !== this.lastNdcRight ||
        quad.top !== this.lastNdcTop ||
        quad.bottom !== this.lastNdcBottom
      ) {
        this.quadVerts[0] = quad.left;
        this.quadVerts[1] = quad.top;
        this.quadVerts[4] = quad.right;
        this.quadVerts[5] = quad.top;
        this.quadVerts[8] = quad.left;
        this.quadVerts[9] = quad.bottom;
        this.quadVerts[12] = quad.right;
        this.quadVerts[13] = quad.bottom;
        gl.bufferSubData(gl.ARRAY_BUFFER, 0, this.quadVerts);
        this.lastNdcLeft = quad.left;
        this.lastNdcRight = quad.right;
        this.lastNdcTop = quad.top;
        this.lastNdcBottom = quad.bottom;
      }

      const stride = 4 * Float32Array.BYTES_PER_ELEMENT;
      if (this.aPosLoc >= 0) {
        gl.enableVertexAttribArray(this.aPosLoc);
        gl.vertexAttribPointer(this.aPosLoc, 2, gl.FLOAT, false, stride, 0);
      }
      if (this.aUvLoc >= 0) {
        gl.enableVertexAttribArray(this.aUvLoc);
        gl.vertexAttribPointer(
          this.aUvLoc,
          2,
          gl.FLOAT,
          false,
          stride,
          2 * Float32Array.BYTES_PER_ELEMENT,
        );
      }

      const sharpness = computeSharpnessUniform(params.mode, params.scale * this.dpr);
      gl.uniform1i(u.uTex, 0);
      gl.uniform2f(u.uTexSize, this.texWidth, this.texHeight);
      gl.uniform2f(u.uInvTexSize, 1 / this.texWidth, 1 / this.texHeight);
      gl.uniform2f(u.uInvDestSize, 1 / quad.destPhysWidth, 1 / quad.destPhysHeight);
      gl.uniform1f(u.uSharpness, sharpness);

      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
      this.hasDrawn = true;
      return true;
    } catch {
      return false;
    }
  }

  /** Releases all GPU buffers, textures, shaders, programs, listeners, and zeroes canvas VRAM. */
  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.hasTexture = false;
    this.hasDrawn = false;
    this.texWidth = 0;
    this.texHeight = 0;

    this.canvas.removeEventListener('webglcontextlost', this.onContextLost, false);
    this.canvas.removeEventListener('webglcontextrestored', this.onContextRestored, false);

    const gl = this.gl;
    if (gl && !this.contextLost) {
      try {
        if (this.texture) gl.deleteTexture(this.texture);
        if (this.buffer) gl.deleteBuffer(this.buffer);
        if (this.program) gl.deleteProgram(this.program);
        if (this.vertexShader) gl.deleteShader(this.vertexShader);
        if (this.fragmentShader) gl.deleteShader(this.fragmentShader);
      } catch {
        // Best-effort cleanup on teardown.
      }
    }

    this.texture = null;
    this.buffer = null;
    this.program = null;
    this.vertexShader = null;
    this.fragmentShader = null;
    this.uniforms = null;
    this.gl = null;

    // Release backing store GPU VRAM cleanly.
    this.canvas.width = 0;
    this.canvas.height = 0;
  }

  private initResources(): boolean {
    const gl = this.gl;
    if (!gl) return false;

    const vs = this.compileShader(gl, gl.VERTEX_SHADER, VERTEX_SHADER_SRC);
    const fs = this.compileShader(gl, gl.FRAGMENT_SHADER, FRAGMENT_SHADER_SRC);
    if (!vs || !fs) {
      if (vs) gl.deleteShader(vs);
      if (fs) gl.deleteShader(fs);
      return false;
    }

    const program = gl.createProgram();
    if (!program) {
      gl.deleteShader(vs);
      gl.deleteShader(fs);
      return false;
    }

    gl.attachShader(program, vs);
    gl.attachShader(program, fs);
    gl.linkProgram(program);

    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
      gl.deleteProgram(program);
      gl.deleteShader(vs);
      gl.deleteShader(fs);
      return false;
    }

    const buffer = gl.createBuffer();
    const texture = gl.createTexture();
    if (!buffer || !texture) {
      if (buffer) gl.deleteBuffer(buffer);
      if (texture) gl.deleteTexture(texture);
      gl.deleteProgram(program);
      gl.deleteShader(vs);
      gl.deleteShader(fs);
      return false;
    }

    gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
    gl.bufferData(gl.ARRAY_BUFFER, this.quadVerts, gl.DYNAMIC_DRAW);

    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, 0);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);

    this.vertexShader = vs;
    this.fragmentShader = fs;
    this.program = program;
    this.buffer = buffer;
    this.texture = texture;
    this.aPosLoc = gl.getAttribLocation(program, 'aPos');
    this.aUvLoc = gl.getAttribLocation(program, 'aUv');
    this.uniforms = {
      uTex: gl.getUniformLocation(program, 'uTex'),
      uTexSize: gl.getUniformLocation(program, 'uTexSize'),
      uInvTexSize: gl.getUniformLocation(program, 'uInvTexSize'),
      uInvDestSize: gl.getUniformLocation(program, 'uInvDestSize'),
      uSharpness: gl.getUniformLocation(program, 'uSharpness'),
    };
    this.lastNdcLeft = NaN;
    return true;
  }

  private compileShader(gl: GlContext, type: number, source: string): WebGLShader | null {
    const shader = gl.createShader(type);
    if (!shader) return null;
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
      gl.deleteShader(shader);
      return null;
    }
    return shader;
  }
}
