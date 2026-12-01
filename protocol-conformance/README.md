# OpenMobileGuac Cross-Client Protocol Conformance & Benchmark Corpus

Language-neutral conformance vectors and recorded Apache Guacamole 1.6.0 wire traces shared by both OpenMobileGuac clients:

- **Mobile TypeScript + React (`app/`)** — consumed by Vitest suites
- **Native C++20 / Qt6 (`duoguac-cpp/`)** — consumed by Qt Test / C++20 suites

Every vector file is versioned (`schemaVersion: 1`), UTF-8 JSON with deterministic expected outputs so both implementations guarantee identical semantics across all five architectural redesign pillars while preserving 100% stock Apache Guacamole 1.5.x / 1.6.0 wire compatibility.

---

## Corpus Inventory

| File | Module / Pillar | Count / Size | Key Invariants Tested |
| --- | --- | --- | --- |
| `vectors/parser.json` | `GuacParser` | 28 vectors | Code-point length counting (BMP + astral emoji), mid-length / mid-UTF-8 / mid-UTF-16 surrogate splits, `nest`, 6 KB Base64 `blob` integrity, strict error rejection |
| `vectors/input_coalescer.json` | `InputCoalescer` | 14 vectors | 120/240 Hz move coalescing (1/tick), duplicate suppression, immediate button/wheel/key edge flush preceded by pending move, rapid drag-click-drag |
| `vectors/sync_governor.json` | `SyncGovernor` & `LinkQualityEstimator` | 12 vectors | Jacobson/Karels EWMA RTT + jitter, 0 ms normal ACK delay, gesture-burst pacing strictly `<= 200 ms`, immediate flush on settle, liveness probe `< 3000 ms` + zombie detection |
| `vectors/cursor_classifier.json` | `CursorClassifier` | 14 vectors | 16x16 & 24x24 geometric alpha-mask classification (`IBeam`, `ResizeH`, `ResizeV`, `Hand`, `Arrow`, `Unknown`), confidence floor, `0.5x` magnetic micro-precision gain (`< 4 px`) |
| `vectors/damage_tracker.json` | `DamageTracker` (Smart Viewport Follow) | 12 vectors | Localized `< 200 px` damage within `<= 350 ms` of key input -> union centroid; full-screen/scattered damage ignored; `3000 ms` user-pan cooldown |
| `vectors/predictive_echo.json` | `PredictiveEcho` | 14 vectors | Active strictly when `rttMs > 60` on printable chars; hard-suppressed on password mode or `Ctrl`/`Alt`/`Esc`/`Tab`/`Enter`/click; retires on localized `sync` or `1500 ms` timeout; zero masked-input leakage |
| `traces/desktop_burst.guac` | E2E / Benchmark Wire Trace | 211 instructions (53.9 KB) | Valid Guacamole 1.6.0 session burst: `name`, `size`, multi-layer `move`, `rect`, `cfill`, 30 valid RGBA PNG `img`+`blob`+`end` streams (incl. multi-blob), `cursor`, `mouse`, `dispose`, 21 `sync` frames |

---

## Module Contracts & JSON Schemas

### 1. `GuacParser` (`vectors/parser.json`)

**Wire Grammar:** `<len>.<element>[,<len>.<element>]*;`

- `<len>` is a non-negative base-10 integer counting **Unicode code points** (NOT UTF-8 bytes and NOT UTF-16 code units).
  - Example: `🚀` (U+1F680) is 4 UTF-8 bytes and 2 UTF-16 code units (`0xD83D 0xDE80`), and counts as **1** Guacamole code point.
  - ZWJ sequences (e.g. `👩\u200D💻`) count each scalar code point individually (3 code points).
- **Strict Length Validation:**
  - Empty length (`.abc;`) -> error (`EMPTY_LENGTH`).
  - Any non-ASCII-digit (`'0'..'9'`) in length (`abc.foo;`, `3x.foo;`, `-3.foo;`) -> error (`NON_NUMERIC_LENGTH`).
  - Length exceeding `maxLengthDigits` (`10` digits) or `maxElementCodePoints` (`16,777,216`) -> error (`OVERFLOW_LENGTH`).
  - Element terminator other than `,` or `;` -> error (`INVALID_TERMINATOR`).
  - On error, parser MUST halt and ignore subsequent bytes/chunks until `reset()` is called. Valid instructions emitted *before* the error MUST still be delivered.
- **Chunk Split Variants:**
  - `chunks`: array of valid UTF-8 strings (every parser MUST run all vectors using `chunks`).
  - `chunksHex` (optional, `encoding: "utf8-hex"`): raw UTF-8 byte chunks split mid-codepoint (2-, 3-, and 4-byte UTF-8 sequences). Byte-oriented UTF-8 parsers MUST feed decoded bytes from `chunksHex`.
  - `chunksUtf16Hex` (optional, `encoding: "utf16-hex"`): space-separated big-endian 16-bit hex code units split directly between high (`0xD800..0xDBFF`) and low (`0xDC00..0xDFFF`) surrogates. UTF-16 parsers (`QStringView` / JS `string`) MUST feed code units from `chunksUtf16Hex`.
- **`nest` Instructions:**
  - Outer parser emits `{ opcode: "nest", args: [streamIndex, innerWireFragment] }`.
  - Vectors with `expectedNested` map each `streamIndex` to the instructions produced by feeding all `nest` fragments for that index into an independent nested `GuacParser`.

---

### 2. `InputCoalescer` (`vectors/input_coalescer.json`)

**State:**
- `lastSentMouse: { x: int, y: int, buttonMask: int } | null = null`
- `pendingMove: { x: int, y: int, buttonMask: int } | null = null`

**Button Mask Bits (Guacamole standard):** `left=1`, `middle=2`, `right=4`, `wheelUp=8`, `wheelDown=16`.

**Operations:**
1. `flushPendingMove()`:
   - If `pendingMove != null`:
     - If `lastSentMouse == null` or `pendingMove != lastSentMouse`, emit `mouse(pendingMove.x, pendingMove.y, pendingMove.buttonMask)` and set `lastSentMouse = pendingMove`.
     - Set `pendingMove = null`.
2. `enqueueMouse(x, y, buttonMask)` (`event.type == "mouse"`):
   - Let `currentMask = lastSentMouse ? lastSentMouse.buttonMask : 0`.
   - **Pure move** (`buttonMask == currentMask`, whether hovering with mask `0` or dragging with mask `!= 0`):
     - If `pendingMove == null && lastSentMouse == (x, y, buttonMask)`: suppress duplicate.
     - Otherwise store `pendingMove = { x, y, buttonMask }` (overwriting any older un-flushed move).
   - **Button / wheel edge** (`buttonMask != currentMask`):
     - Call `flushPendingMove()` first (so hover/drag reaches target coordinates before press/release/wheel).
     - Emit `mouse(x, y, buttonMask)` immediately and set `lastSentMouse = { x, y, buttonMask }`.
3. `enqueueKey(keysym, pressed)` (`event.type == "key"`):
   - Call `flushPendingMove()` first.
   - Emit `key(keysym, pressed)` immediately. Never deduplicate repeated keys (preserves OS key-repeat).
4. `flushTick()` (`event.type == "tick"`, called once per VSync / 16 ms frame tick):
   - Call `flushPendingMove()`.
5. `reset()` (`event.type == "reset"`):
   - Clear `lastSentMouse = null` and `pendingMove = null`.

---

### 3. `SyncGovernor` & `LinkQualityEstimator` (`vectors/sync_governor.json`)

**Default Configuration:**
```json
{
  "ewmaAlpha": 0.25,
  "jitterBeta": 0.25,
  "minGestureAckDelayMs": 80,
  "maxGestureAckDelayMs": 200,
  "defaultGestureAckDelayMs": 100,
  "probeIdleThresholdMs": 2500,
  "probeResponseTimeoutMs": 2500
}
```

**Contracts:**
1. **EWMA RTT & Jitter (`op: "rttSample"`):**
   - Clamp `sample = max(0, rttMs)`.
   - If `sampleCount == 0`: `srttMs = sample`, `jitterMs = 0`.
   - Else (Jacobson/Karels update order — compute `delta` against **previous** `srttMs` before updating `srttMs`):
     - `delta = |sample - srttMs|`
     - `jitterMs = (1 - jitterBeta) * jitterMs + jitterBeta * delta`
     - `srttMs = (1 - ewmaAlpha) * srttMs + ewmaAlpha * sample`
   - `sampleCount += 1`.
   - **Health Tiers:**
     - `unknown`: `sampleCount == 0`
     - `good`: `srttMs < 60 && jitterMs < 20`
     - `fair`: `srttMs < 150 && jitterMs < 50` (and not `good`)
     - `poor`: otherwise
   - Floating-point comparison tolerance: `epsilon = 1e-4`.
2. **Presentation-Gated & Gesture-Paced Sync ACK (`op: "syncPresented"`, `op: "setGestureActive"`, `op: "poll"`):**
   - Any `syncPresented` also records inbound activity (`lastInboundMs = nowMs`, clears `probeSentAtMs`).
   - When `gestureActive == false`: return `{ action: "ack_now", timestamp, delayMs: 0 }` immediately.
   - When `gestureActive == true`:
     - Compute `delay = sampleCount == 0 ? clamp(defaultGestureAckDelayMs, min, max) : clamp(floor(srttMs + 2 * jitterMs + 0.5), minGestureAckDelayMs, maxGestureAckDelayMs)`.
     - Anchor `firstDeferredAtMs` to the first deferred `sync` in the current burst; enforce hard ceiling `ceilingAt = firstDeferredAtMs + maxGestureAckDelayMs` (`<= 200 ms`, never threatening `guacd`'s 15 s timeout).
     - `scheduledAtMs = min(nowMs + delay, ceilingAt)`. Coalesce `pendingSyncTs = timestamp`.
     - If `nowMs >= ceilingAt`, flush immediately (`ack_now`); else return `{ action: "defer", timestamp, delayMs: scheduledAtMs - nowMs, scheduledAtMs }`.
   - On `setGestureActive(false, nowMs)`: if `pendingSyncTs != null`, flush immediately (`{ action: "ack_now", timestamp: pendingSyncTs, delayMs: 0 }`) and clear deferred state.
   - On `poll(nowMs)`: if `pendingSyncTs != null && nowMs >= scheduledAtMs`, return `ackTimestamp = pendingSyncTs` and clear deferred state.
3. **Zombie-Tunnel Liveness Probe (`op: "inboundActivity"`, `op: "poll"`):**
   - `inboundActivity(nowMs)` sets `lastInboundMs = nowMs`, clears `probeSentAtMs = null`.
   - In `poll(nowMs)`:
     - If `probeSentAtMs != null`: if `nowMs - probeSentAtMs >= probeResponseTimeoutMs` -> `liveness = "zombie"`, else `liveness = "probing"`, `shouldProbe = false`.
     - Else if `lastInboundMs != null && (nowMs - lastInboundMs) >= probeIdleThresholdMs` (`2500 ms < 3000 ms`): set `probeSentAtMs = nowMs`, return `liveness = "probing"`, `shouldProbe = true` (emit one `nop` keepalive probe).
     - Else: `liveness = "alive"`, `shouldProbe = false`.

---

### 4. `CursorClassifier` (`vectors/cursor_classifier.json`)

**Input:** `width x height` bitmap (`alphaGrid` where `.` = alpha `0`, `#` = alpha `255`; real runtime bitmaps binarize via `alpha >= 128`), `hotspotX`, `hotspotY`, and pointer movement magnitude `moveDeltaPx`.

**Classes:** `IBeam`, `ResizeH`, `ResizeV`, `Hand`, `Arrow`, `Unknown`.

**Pure-Geometry Classification Algorithm:**
1. Compute tight opaque bounding box `[minX..maxX] x [minY..maxY]` with `bw = maxX - minX + 1`, `bh = maxY - minY + 1`, and `opaqueCount`.
   - If `opaqueCount < 8` or `bw < 2` or `bh < 2` or `max(bw, bh) < 6` -> `("Unknown", 0.0)`.
2. Compute descriptors on the bounding box:
   - `aspect = bw / bh`, `fillRatio = opaqueCount / (bw * bh)`
   - `symH`, `symV`: opaque-pixel IoU (`matches / union`) against horizontal / vertical reflection inside the bounding box.
   - Normalized hotspot `hx = clamp((hotspotX - minX) / max(1, bw - 1), 0, 1)`, `hy = clamp((hotspotY - minY) / max(1, bh - 1), 0, 1)`.
   - Per-row widths `rowW[0..bh-1]` and per-column heights `colH[0..bw-1]`:
     - `midRowMean`: mean of `rowW[floor(0.30*bh) .. max(start+1, ceil(0.70*bh)) - 1]`
     - `topBandMax`: max of `rowW[0 .. max(1, ceil(0.35*bh)) - 1]`
     - `botBandMax`: max of `rowW[min(bh-1, floor(0.65*bh)) .. bh-1]`
     - `midColMean`: mean of `colH[floor(0.30*bw) .. max(start+1, ceil(0.70*bw)) - 1]`
     - `leftBandMax`: max of `colH[0 .. max(1, ceil(0.35*bw)) - 1]`
     - `rightBandMax`: max of `colH[min(bw-1, floor(0.65*bw)) .. bw-1]`
3. Decision order (first match wins):
   - **`ResizeH`**: `aspect >= 1.25`, `symH >= 0.75`, `symV >= 0.75`, `leftBandMax >= 1.6 * midColMean`, `rightBandMax >= 1.6 * midColMean`, tapered tips `colH[0] <= 0.55 * leftBandMax` and `colH[bw-1] <= 0.55 * rightBandMax`. Confidence: `min(0.99, 0.50 + 0.25*symH + 0.24*symV)`.
   - **`ResizeV`**: `aspect <= 0.80`, `symH >= 0.75`, `symV >= 0.75`, `topBandMax >= 1.6 * midRowMean`, `botBandMax >= 1.6 * midRowMean`, tapered tips `rowW[0] <= 0.55 * topBandMax` and `rowW[bh-1] <= 0.55 * botBandMax`. Confidence: `min(0.99, 0.50 + 0.25*symH + 0.24*symV)`.
   - **`IBeam`**: `aspect <= 0.70`, `symH >= 0.75`, `symV >= 0.75`, AND either flat-serif (`topBandMax >= 1.6 * midRowMean`, `botBandMax >= 1.6 * midRowMean`, `rowW[0] >= 0.60 * topBandMax`, `rowW[bh-1] >= 0.60 * botBandMax`) OR thin bar (`aspect <= 0.35`, `max(rowW) <= 4`, `fillRatio >= 0.55`). Confidence: `min(0.99, 0.50 + 0.25*symH + 0.24*symV)`.
   - **`Arrow`**: `hx <= 0.25`, `hy <= 0.25`, `symH < 0.70`, `symV < 0.70`, `rowW[0] <= 3`, `midRowMean >= 1.5 * rowW[0]`, and `leftStraightness >= 0.75` (fraction of top `max(3, floor(0.60*bh))` rows whose first opaque pixel is at column `<= 1`). Confidence: `min(0.98, 0.55 + 0.35*leftStraightness + 0.08*(1 - symH))`.
   - **`Hand`**: `0.18 <= hx <= 0.70`, `hy <= 0.25`, `symV < 0.70`, top finger (`rows[0 .. max(2, floor(0.35*bh))-1]`) mean width `<= 0.42 * bw`, lower palm (`rows[floor(0.45*bh) .. floor(0.85*bh)-1]`) mean width `>= 1.75 * fingerMean` and `>= 0.55 * bw`. Confidence: `min(0.97, 0.65 + 0.25*min(1, (palmMean/max(1, fingerMean) - 1.5)/2) + 0.07*(1 - symV))`.
   - **`Unknown`**: fallback with confidence `0.0`.

**Magnetic Micro-Precision Gain:**
- `magneticGain(cursorClass, moveDeltaPx)`:
  - Returns `0.5` when `cursorClass ∈ { ResizeH, ResizeV, Hand }` AND `moveDeltaPx < 4.0`.
  - Returns `1.0` otherwise.

---

### 5. `DamageTracker` (`vectors/damage_tracker.json`)

**Default Configuration:**
```json
{
  "maxLocalizedWidthPx": 200,
  "maxLocalizedHeightPx": 200,
  "maxClusterSpreadPx": 200,
  "keyCorrelationWindowMs": 350,
  "userPanCooldownMs": 3000
}
```

**Evaluation Order on `frameDamage(timeMs, rects)`:**
1. Filter `rects` to positive-area rects (`w > 0 && h > 0`). If none -> `{ shouldFollow: false, targetX: null, targetY: null, reason: "NO_DAMAGE" }`.
2. If `lastUserPanTimeMs != null && (timeMs - lastUserPanTimeMs) < userPanCooldownMs` -> `reason: "USER_PAN_COOLDOWN"`.
3. If `lastKeyTimeMs == null || timeMs < lastKeyTimeMs || (timeMs - lastKeyTimeMs) > keyCorrelationWindowMs` -> `reason: "NO_RECENT_KEY"`.
4. If any rect has `w >= maxLocalizedWidthPx || h >= maxLocalizedHeightPx` -> `reason: "DAMAGE_TOO_LARGE"`.
5. Compute union bounding box `[minX, minY, maxX, maxY]`. If `(maxX - minX) >= maxClusterSpreadPx || (maxY - minY) >= maxClusterSpreadPx` -> `reason: "DAMAGE_SCATTERED"`.
6. Otherwise return `{ shouldFollow: true, targetX: (minX + maxX) / 2.0, targetY: (minY + maxY) / 2.0, reason: "LOCALIZED_KEY_DAMAGE" }`.

---

### 6. `PredictiveEcho` (`vectors/predictive_echo.json`)

**Default Configuration:**
```json
{
  "activationRttMs": 60,
  "retireTimeoutMs": 1500,
  "maxBufferLength": 64
}
```

**Security & Behavioral Contracts:**
1. **Activation:** Active strictly when `rttMs > activationRttMs` (i.e. `> 60 ms`, NOT `>= 60 ms`) on single-codepoint printable characters (`codePoint >= 0x20 && codePoint != 0x7F`) with no `ctrl`, `alt`, or `meta` modifier.
2. **Password Mode Hard-Suppression:**
   - `setPasswordMode(true)` MUST immediately wipe the predicted buffer and drop all subsequent input while active.
   - Disabling `passwordMode` MUST NEVER reveal previously dropped characters.
3. **Control / Focus-Change Suppression:**
   - Any `ctrl`, `alt`, `meta` key combination, `Control`/`Alt`/`Meta`/`Escape`/`Tab`/`Enter`, or pointer `click` MUST immediately clear the buffer and set `suppressedUntilSync = true` (recording `lastSuppressMs = timeMs`).
   - Suppression clears only when `onSync(timeMs, ...)` arrives with `timeMs >= lastSuppressMs`. (Protects `Tab`-into-password-field and click-to-focus races.)
4. **Backspace:** When active and not suppressed, `Backspace` pops the last entry from the predicted buffer (no-op if empty).
5. **Retirement:**
   - Timeout expiration: any entry with `(nowMs - entry.sentAtMs) >= retireTimeoutMs` is evicted on `onKey`, `onSync`, and `tick`.
   - Localized `sync` (`hasLocalizedDamage == true`): evicts all entries with `entry.sentAtMs <= (timeMs - rttMs * 0.5)`. If none match the cutoff while the buffer is non-empty (e.g. sudden RTT drop), evicts the oldest 1 entry (FIFO).
   - Non-localized `sync` (`hasLocalizedDamage == false`): clears `suppressedUntilSync` and runs timeout expiration only; does NOT prematurely retire unconfirmed characters.

---

### 7. Wire Trace (`traces/desktop_burst.guac`)

A self-contained, deterministic Apache Guacamole 1.6.0 wire capture (`211` instructions, `53,899` bytes, `21` `sync` frames) exercising:

- Default display layer `0` (`1280x720`) + child layers `1` (`640x420`) and `2` (`320x240`, animated via `move`, cleanly disposed via `dispose`) + offscreen cursor buffer `-1` (`16x16`).
- `30` strictly valid RGBA PNG image streams (`img` + `blob` + `end`), including a 3-blob multi-chunk 64x64 PNG gradient tile.
- `4` distinct cursor shapes (`Arrow` -> `IBeam` -> `ResizeH` -> `Hand` -> `IBeam`) matching the `cursor_classifier.json` geometries.
- `6` localized typing-damage frames (`9x16` glyph + `2x16` caret rects) suitable for `DamageTracker` E2E verification.
- Reproducible both as a single-buffer replay and under arbitrary chunk fragmentation for parser/display/compositor benchmarks in `app/` and `duoguac-cpp/`.
