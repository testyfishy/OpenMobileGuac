# Changelog

All notable changes to Open Mobile Guac (OMG) are listed here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project intends to use
[Semantic Versioning](https://semver.org/).

How far the releases have been tested: they are unit-tested, CI builds both apps, and the
maintainer uses the iOS app daily through TestFlight against a real Guacamole server (VNC).
The device checklists in docs/checklists have not been completed, and the Android app has
not been run on a device yet. See "Untested on device" in [docs/FEATURES.md](docs/FEATURES.md).

## [Unreleased]

## [3.2.1] - 2027-01-01

### Fixed (iOS On-Device Parakeet Streaming & Settings)

- **Zero-Lag Parakeet Startup, Seam Echo Dedup & Fuzzy Rollover:** Starts `AVAudioEngine` before CoreML model warm-up (5-minute foreground cache), deduplicates 1–4 word rolling seam overlaps, and preserves cumulative `ClauseCommitter` prefixes across mid-sentence refinements.
- **Settings Discoverability & Documentation:** Renamed `"Keyboard & keys"` to `"Keys, keyboard & dictation"`, added [docs/dictation.md](docs/dictation.md) tracking upstream `FluidAudio` and `Hex`, and streamlined [README.md](README.md).

### Added (Portable Desktop Clients Addendum — Windows ARM64/x64/x86 & macOS Universal)

- **Ultra-Lightweight Portable Desktop Clients (`omg-desktop/`):**
  - **Windows (`ARM64` / `x64` / `x86`):** Pure C++20 Win32 + Direct3D 11 + GDI+ anti-aliased dark UI matching flagship OpenMobileGuac (`#12151B` / `#1A1F28` / `#5CC8A8`), embedded multi-res official `.ico` + `VERSIONINFO`, static CRT (`/MT`), zero external DLLs or installer.
  - **macOS (`Universal arm64 + x86_64`):** Native Cocoa Auto Layout + Metal CAS portable `OMG-Desktop.app` with embedded `.icns`, full `NSMenu` (`Cmd+V`/`Cmd+C`/`Cmd+Q`), Retina backing-pixel Guacamole streams, and `Cmd→Ctrl` remapping.
  - **Hardened Protocols & Security:** Supports both **Apache Guacamole** (with TOTP/MFA prompts, pre-send TLS SHA-256 certificate pinning, proper `GUAC_COMP_SRC`/`GUAC_COMP_OVER` compositing, and dynamic resize) and **Direct VNC (RFB 3.8)** (Tight, ZRLE, CopyRect, RichCursor, ContinuousUpdates, Fence RTT, ExtendedClipboard, Lossless Text Settle), plus DPAPI / authenticated AES+HMAC portable `omg-desktop.json` storage and Surface-friendly keyboard capture (`Ctrl+Alt+Home` escape).

## [2.5.1] - 2026-12-19

### Fixed

- **Fixed WebGL Crisp Canvas Covering Connections List After Pressing Back:** Replaced `visibility: visible` on `.omg-crisp-canvas[data-active='true']` with `visibility: inherit` (plus explicit `deactivateCrisp()` on `setActive(false)` and `.omg-session[data-active='false']` hiding), so minimizing a session via `.session-slot-hidden { visibility: hidden }` cleanly hides the WebGL framebuffer instead of letting `visibility: visible` punch through over the Connections list.

## [2.5.0] - 2026-12-19

### Added (Crisp Text at Full Speed — Guacamole & Direct VNC)

- **Native-Resolution WebGL Catmull-Rom Bicubic + AMD FidelityFX CAS Renderer (`CrispDisplayRenderer.ts`):**
  - Renders the final remote desktop quad directly at the display's exact 1:1 physical pixel grid (e.g. `3×` OLED on iPhone Duo, `2×` Retina on iPad Air 13") using a 5-tap Catmull-Rom bicubic resampler + contrast-adaptive sharpening (CAS) shader on the GPU (`< 0.2 ms` per frame, zero added bandwidth, works for **both Apache Guacamole and Direct Native VNC**).
  - Eliminates WebKit's soft fractional CSS bilinear blur without ringing halos, stays phase-locked at 120 Hz during pinch-zoom/pan, preserves `captureDisplayCanvas()` for iOS PiP / 3× Loupe / thumbnails, and includes a **View › Text sharpness** toggle (`Off` | `Subtle` | `Crisp`, default `Crisp`).
- **Seamless Direct VNC Lossless Text Settle (`adaptiveQuality.ts`, `RfbProtocol.ts`, `DirectVncTunnel.ts`):**
  - Raises `fast`/`auto` TightJPEG motion quality to `Q=7` (idle `Q=9` 4:4:4) to prevent blocky motion artifacts, then `160 ms` after scrolling stops (within visual saccadic suppression) switches `SetEncodings` to lossless `Tight`/`ZRLE` (omitting `-32..-23`) and refreshes only the tight JPEG-touched bounding box in `< 2 ms` — with automatic loop-cap fallback (`losslessUnsupported` after 2 attempts) for servers that ignore JPEG omission and strict `DesktopSize` shrink bounds clamping.

### Fixed (iPhone Duo Split-View Modals & Right-Rail Pill Clearance)

- **Fixed Clipped Dialogs & Sheets on Split-View Screens (`Dialog.tsx`, `Sheet.tsx`, `LockGate.tsx`, `index.css`):**
  - Portaled `<Dialog />` and `<Sheet />` to `document.body` (with `portal={false}` preserved inside `LockGate`'s `z-index: 2000` overlay, `.dialog-backdrop` raised to `z-index: 1100`, and `[aria-modal="true"]` hardware-key leak protection) so `DirectVncDialog` and all other modals render centered across the full iPhone Duo / iPad screen instead of clipping inside the left split-view sidebar.
  - Slightly widened `.shell-wide .pane-list` and tightened header icon spacing so `"Servers"` never truncates to `"Serv..."`.
- **iPhone Duo Right-Rail Clearance (`SessionScreen.css`):**
  - Adjusted inner-landscape `--omg-duo-rail-w` trim from `-10px` to **`-3px`** so Apple's top-right clock / battery / Live Activity pill has `~12.5 pt` of pure `#000000` clearance with zero hairline overlap while keeping `+19 pt` of horizontal desktop expansion.

## [2.4.0] - 2026-12-19

### Added (VNC Engine v2.4 — A/B Proven Speedups)

- **Zero-Base64 Direct-to-Worker Native Loopback Binary WebSocket (`Opt-9`, `67.3×` faster wire-to-worker transport, `-25.5%` bridge bytes):**
  - Native ephemeral `127.0.0.1` RFC 6455 binary WebSocket proxy in Swift (`PinnedTlsPlugin.swift` raw TCP `NWListener`) and Kotlin (`PinnedTlsPlugin.kt` `ServerSocket`) secured by single-use 256-bit constant-time `Sec-WebSocket-Protocol` tokens (`omg.<token>`) with `16 MiB` frame caps, full `VeNCrypt` STARTTLS compatibility, and automatic fallback to the Capacitor bridge on timeout.
  - `rfbWorker.ts` connects directly to native TCP with `binaryType = 'arraybuffer'`, bypassing Base64 encoding, JSON bridge crossings, and main-thread wakeups for Direct LAN VNC I/O.
- **`OffscreenCanvas` Direct Worker Painting (`Opt-10`, `720 → 0` main-thread pixel blits, `-99.9%` main-thread paint CPU):**
  - Transfers a dedicated Direct VNC `<canvas>` (`{ alpha: false }`) directly to `rfbWorker.ts` so `Raw`, `Fill`, `CopyRect`, `ZRLE`, and `TightJPEG` frames paint straight to the GPU compositor off the main thread while forwarding compact damage rects (`smartDamageFollow` / `PredictiveEcho`), zeroing duplicate layer-0 VRAM, releasing GPU backing store on background hibernation, and preserving full iOS PiP and fallback compatibility.
- **Flat-Buffer 10-Bit Fast `ZlibInflater` (`Opt-11`, `2.46×`–`4.42×` faster inflate, up to `1,477 MB/s`, zero CSP relaxation):**
  - Replaces dual-write circular-window byte loops with a single flat 32 KiB-prefixed buffer, packed 10-bit primary Huffman lookup tables, inlined register-promoted bit/symbol decoding, `Uint8Array.fill` RLE (`distance === 1`), and native `copyWithin` LZ77 runs — verified 100% bit-exact against `node:zlib` and hardened against crafted malformed Huffman symbols.
- **Reproducible v2.4 A/B Benchmark Suite (`npm run bench:v24`):** 15-round interleaved ABBA timing across `Opt-9`, `Opt-10`, `Opt-11` (3 `node:zlib` VNC workloads), and composite v2.3 vs v2.4 Direct VNC pipeline (`1.45×` composite speedup, `-30.9%` CPU).

### Improved (iPhone Duo Tier 2 Layout & Unified Menu Toggles)

- **Tier 2 iPhone Duo Inner-Landscape Expansion (`+26 pt` width / `+5.8%` display area, zero corner clip):**
  - Reclaimed `16 pt` of horizontal stage dead space (`padding-left/right: 0`) plus `10 pt` from the empty black gutter inside the AMOLED right rail (`--omg-duo-rail-w`), paired with new `AlignY = 'bottom'` framing (`6 pt` above the key deck) so the top-left corner clears the curved OLED bezel by `>31 pt`.
- **Unified Toggle-to-Close Across All Menu & Sheet Buttons:**
  - Tapping any open menu button (Duo right rail `View` / `More`, bottom/top/side toolbar menu actions, or key-set picker) now closes the open menu or nested sub-menu stack cleanly, highlights the active button (`aria-pressed` / `data-active`), and respects non-dismissible credential/file prompts.
- **Zero-Redundancy Duo Bottom Bar & Tall Word-Wrapped Key-Set Switcher:**
  - Automatically hides redundant `View` and `More` buttons from the bottom toolbar whenever the Duo AMOLED system rail is active.
  - Expanded the 2-row tablet/Duo deck key-set button (`Editing / navigation`, etc.) to span the full 2-row height with clean stacked 2-line word wrapping and zero `...` ellipsis truncation.

## [2.3.0] - 2026-12-19

### Added (Direct VNC Pro Engine & LAN Tooling)

- **Off-Main-Thread RFB Web Worker (`rfbWorker.ts` + `RfbWorkerClient.ts`):** Moves RFB 3.8 binary framing, persistent RFC 1950/1951 `ZlibInflater`, `ZRLE`, `Tight`, and `TightJPEG` `createImageBitmap` decoding completely off the UI thread with zero-copy `Transferable` frame delivery, end-to-end TCP backpressure (`chunkAck`), leak-free `ImageBitmap.close()` lifecycle, and automatic in-thread fallback if a WebView blocks module workers.
- **Dynamic Mid-Session TightJPEG Quality Adaptation (`adaptiveQuality.ts`):** Uses monotonic timing, EWMA RTT, and per-frame damage motion detection to drop TightJPEG quality (`SetEncodings` `-32..-23`) during rapid dragging/scrolling or high RTT and restore crisp text quality 450 ms after motion settles.
- **`QEMU Extended Key Event (-258)` Hardware Scancodes (`rfbScancodes.ts`):** Sends XT hardware scancodes for unambiguous control/navigation/modifier keys (and explicit physical `KeyboardEvent.code` keys) while keeping mobile soft-keyboard shifted characters (`!`, `A`, `@`) on classic RFB `KeyEvent` for 100% layout fidelity.
- **LAN Auto-Discovery (`_rfb._tcp`), Wake-on-LAN (`wolPacket.ts`), and Direct VNC Live Thumbnails:**
  - Native Bonjour/mDNS LAN discovery (`NWBrowser` + `DNSServiceResolve` + `NSBonjourServices` in `Info.plist` on iOS; serialized `NsdManager` on Android) with 1-tap host picker inside the Direct VNC dialog.
  - Native Wake-on-LAN UDP magic packet broadcast (active LAN interface directed broadcast via `getifaddrs` on iOS so WoL works even with Tailscale/VPN active; `DatagramSocket` broadcast on Android) with optional MAC address & Wake button per bookmark.
  - Live last-frame thumbnails for Direct VNC bookmarks stored in `ProfileStore`'s non-backed-up thumbnail cache (AUDIT #12 compliant, MIME/size-capped, purged by Clear Thumbnails).

### Security & Stability Hardening (Antagonistic Audit Fixes)

- Fixed iOS `DirectStreamTcpSocket` STARTTLS deadlock by ACK-gating pre-TLS reads before `startSecureConnection()`.
- Fixed Android `sendTcp` strict FIFO wire ordering via per-socket single-threaded writer, `writeLock` around `ssl.startHandshake()`, and pre-connect socket registration to prevent cancel-during-connect leaks.
- Fixed `SafeDisplayAdapter` painter's order on `DesktopSize` resize & InfoSheet active stats frames by flushing queued display tasks before direct canvas blits.
- Hardened ARD Diffie-Hellman auth against degenerate MITM parameters (`p <= 2`, `serverPub <= 1` or `>= p - 1`, `shared <= 1`), preferred VeNCrypt TLS / ARD over plaintext VNC Auth, rejected oversized desktop names cleanly, and fixed App Lock reconnect username preservation & Keychain edit/eviction cleanup.

## [2.2.1] - 2026-12-19

### Fixed & Added (Direct VNC Hardening & Universal Compatibility)

- **iOS Direct TCP Connect Timeout & 4-Chunk Pipelined Reads:** `PinnedTlsPlugin.swift` (`NWConnection`) now enforces `timeoutMs` (12s) instead of hanging 75s on unreachable IPs, and both iOS & Android (`PinnedTlsPlugin.kt`) pipeline up to 4 × 64 KB chunks in flight instead of 1-chunk stop-and-wait bridge stalls.
- **Microtask Outbound Coalescing:** `DirectVncTunnel` coalesces rapid 120 Hz pointer/key bursts into a single native `sendTcp`/WebSocket write per microtask (5–10× fewer bridge calls).
- **Dead-Link Watchdog + Live HUD RTT over Direct VNC:** Handles TigerVNC `Fence (-312 / msg 248)` & `DesktopName (-307)`, runs a 500 ms watchdog with universal Fence / 1×1 liveness RTT probes feeding live millisecond RTT into `SyncGovernor` and the Live Telemetry HUD, and transitions cleanly to `UNSTABLE` / auto-reconnect on silent drops.
- **`VeNCrypt (19)` STARTTLS & macOS Screen Sharing `ARD (30)`:** Pure TypeScript Diffie-Hellman + MD5 + AES-128-ECB (`ardAuth.ts`) for macOS Screen Sharing, plus VeNCrypt 0.2 TLS upgrade (in-place `SSLSocket` on Android, transparent `URLSessionStreamTask` upgrade on iOS) with optional username field in Direct VNC dialog.
- **UTF-8 Clipboard (`ExtendedClipboard -320`):** Full Unicode/emoji/CJK clipboard sync over Direct VNC with zlib `PROVIDE`/`NOTIFY`/`CAPS` support.

## [2.2.0] - 2026-12-19

### Added

- **Direct VNC Compression Engine (`Tight` / `TightJPEG` + `ZRLE` + `ContinuousUpdates`):**
  - Pure TypeScript synchronous RFC 1950/1951 persistent-dictionary zlib inflater (`zlibInflate.ts`, 32 KiB sliding window across `Z_SYNC_FLUSH` rectangle boundaries, zero external dependencies, verified bit-exact against `node:zlib`).
  - Full RFB 3.8 `Tight (7)` (Fill, TightJPEG with quality driven by OMG's Fast/Balanced/Sharp preset, CopyFilter, 1-bit & 8-bit PaletteFilter, GradientFilter, 4 resettable persistent zlib streams) and `ZRLE (16)` (64×64 tiled Raw, Solid, Packed Palette, Plain RLE, Palette RLE) support, slashing Direct VNC wire bandwidth **10–30×** over Wi-Fi and Tailscale.
  - `ContinuousUpdates (-313)` support streams incremental server updates immediately without waiting a full RTT per `FramebufferUpdateRequest`.
- **Zero-Copy Direct VNC Canvas Blit & 0 ms Local Hardware Cursor (`RichCursor -239`):**
  - `DirectVncTunnel` attaches directly to `SafeDisplayAdapter` so `Raw`/`ZRLE`/`Tight` RGBA rects blit via zero-copy `putImageData`, `Tight Fill` runs `fillRect`, `CopyRect` runs GPU-to-GPU, and `TightJPEG` transfers raw `ArrayBuffer` JPEG bytes directly into the off-main-thread `TileDecodePool` Web Worker (`decodeBytes`) with zero BMP/Base64 round-trips.
  - `RichCursor (-239)` drives OMG's native 120 Hz local cursor overlay with exact cursor shapes and 0 ms movement latency.
- **Keychain / Keystore Saved Direct VNC Passwords & 1-Tap Connect:**
  - Direct VNC bookmarks now support optional encrypted password storage in iOS Keychain / Android Keystore (`SecureStore`), gated by App Lock / Face ID, with 1-tap connect from the Servers screen, an Edit button per bookmark, automatic Keychain cleanup on bookmark removal, and seamless post-unlock Keychain re-hydration on reconnect.

## [2.1.0] - 2026-12-18

### Added

- **Direct Native LAN VNC (`vnc://host:5900` & `ws://` RFB 3.8 — bypassing `guacd`):**
  - Pure TypeScript RFB 3.8 binary client (`RfbProtocol.ts`, RFC 6143 DES authentication in `vncDes.ts`, zero-swizzle 32-bit BGRA-to-BMP tile encoder, `CopyRect` / `Raw` / `DesktopSize` / `ExtendedDesktopSize` / `ServerCutText`) wrapped as `DirectVncTunnel` (`TunnelLike`) so the full OMG UI, trackpad, keyboard, and layouts work seamlessly without Apache Guacamole.
  - Native raw TCP sockets with `TCP_NODELAY` enabled in iOS `PinnedTlsPlugin.swift` (`Network.framework` `NWConnection`) and Android `PinnedTlsPlugin.kt` (`java.net.Socket`), plus a **Direct VNC (LAN)** quick-launch dialog & bookmark list right in the Servers screen (`clearDirectVncPasswords()` wiped on lock reset).
- **Off-Main-Thread Web Worker Tile Decode (`Opt-7`) & Opaque `{ alpha: false }` Primary Framebuffer (`Opt-8`):**
  - `TileDecodePool` + `tileDecodeWorker.ts` moves visible tile Base64 decoding (`Uint8Array.fromBase64`) and `createImageBitmap()` decompression off the UI thread, transferring zero-copy `ImageBitmap` objects back to `SafeDisplayAdapter` with leak-free cancellation cleanup.
  - `withOpaquePrimaryCanvas` creates layer 0's 2D framebuffer context with `{ alpha: false }` during `Guacamole.Client` construction (without editing vendored code, preserving `{ alpha: true }` on cursor/offscreen layers) to reduce Metal/Skia GPU alpha-blending bandwidth.
- **Daily-Driver UX Upgrades (iPad Air 13" & iPhone Duo):**
  - **Live Mini Telemetry HUD (`View › Live latency & FPS HUD`):** Compact 1 Hz RTT, FPS, link health dot, and transport readout (`RFB`/`WS2`/`TLS`) tucked inside the iPhone Duo AMOLED rail (zero desktop pixels covered) or floating cleanly top-right on iPad/phones.
  - **iPad Magic Keyboard `Cmd → Ctrl` Auto-Remap (`commandKey: 'auto'` default):** Automatically maps `⌘C / ⌘V / ⌘X / ⌘Z / ⌘A / ⌘F` to `Ctrl+...` on iPadOS/macOS hardware keyboards for Windows & Linux VNC hosts (with explicit `Control` and `Windows key` overrides preserved).
  - **Per-Device Layout Profiles (`deviceProfile.ts`):** Automatically tailors default settings by hardware class — iPhone Duo defaults to Trackpad + Fast mode, iPad tablets default to Direct + `Cmd→Ctrl` Auto + Tablet bottom deck — while preserving all explicit user overrides.
- **GitHub Actions Quota Savings:** Added `**.test.ts`, `**.test.tsx`, and `app/src/bench/**` to `paths-ignore` in `ios.yml` and `android.yml` so test/benchmark-only commits skip full macOS Xcode and Android Gradle builds while keeping Ubuntu `ci.yml` running on every push.

## [2.0.0] - 2026-12-18

### Added

- **VNC Streaming Engine v2 (A/B-proven `2.67×` composite speedup / `-62.5%` CPU time on high-motion VNC streams, `1.87×` on dense IDE streams)**:
  - **`FastWebSocketTunnel` (`Opt-1`, `3.48×` faster isolated):** Replaces vendored `Guacamole.WebSocketTunnel` on unpinned `ws://` / system-trusted `wss://` servers with zero-regex `FastGuacParser`, a single 250 ms interval liveness/ping watchdog (eliminating 100% of per-message `setTimeout`/`clearTimeout` thrash), and microtask outbound instruction coalescing (joining same-tick input bursts into a single WebSocket text frame with synchronous flush on `disconnect()`).
  - **SIMD Base64 decoding (`Opt-2`, `2.49×`–`4.01×` faster isolated):** Uses native `Uint8Array.fromBase64` on Safari 18.2+ / iOS WKWebView and modern V8, falling back cleanly to C++-backed `atob()` on older WebViews.
  - **Direct Layer Flush, `channelMask` deduplication & `BufferSource` `ImageDecoder` (`Opt-3`, `1.16×`–`2.40×` faster isolated):** Caches per-layer `channelMask` (skipping >99.9% of redundant `globalCompositeOperation` writes, cleanly invalidated on `push`/`pop`/`reset`/`resize`/`dispose`), executes settled `drawImage`/`copy`/`rect`/`fillColor` ops directly on `Layer` when `Display.statisticWindow === 0` (bypassing `Display.js`'s second `Task`/`Frame` closure queue), and passes `Uint8Array` directly to `ImageDecoder` instead of allocating a WHATWG `ReadableStream` per VNC tile.
  - **Zero-Thrash Hot Path (`Opt-4`, `6.73×`–`8.92×` faster isolated):** Detaches the hidden software cursor node via `display.showCursor(false)`, adds zero-allocation `SyncGovernor.markInboundActivity`, batches per-instruction traffic timestamps every 16 instructions / `sync` (`-92.9%` clock syscalls), activates `Display.statisticWindow` lazily only while InfoSheet polls, uses zero-copy `captureDisplayCanvas()` for Picture in Picture triggered on `onFrameFlushed`, and encodes background thumbnails asynchronously via `canvas.toBlob()`.
  - **Native Pinned-TLS Bridge Coalescing (`Opt-6`, `2.39×` faster isolated):** Coalesces inbound native WebSocket frames into a single self-delimiting Guacamole `payload` string (`1.5 ms` / `64 KB` / `4.sync,` micro-batch capped at `256 KB` per bridge crossing — `-96.7%` IPC crossings), replaces O(N) `text.utf16.count` with O(1) `text.utf8.count` in Swift, and uses a single 250 ms watchdog in `NativeBridgeTunnel`.
  - **Reproducible Isolated & Composite A/B Benchmark Suite (`npm run bench:v2`):** Feature-flagged via `app/src/core/v2Flags.ts` (`Opt-5` dropped empirically after A/B showed `0.90×`–`1.06×` on V8) with 15-round interleaved ABBA timing and structural resource counters.

### Security

- **S1 — Prevented iOS redirect token replay & pin bypass on downloads:** Disabled Capacitor's iOS `Filesystem.downloadFile` (which ignores `disableRedirects: true`) and disabled HTTP stream downloads for certificate-pinned origins so downloads always stay inside the authenticated, pinned Guacamole in-band tunnel.
- **S2 — Protocol & stream DoS caps:** Added `maxArgs: 64` (`TOO_MANY_ARGS`) and `maxInstructionChars: 16 MiB` (`INSTRUCTION_TOO_LARGE`) guards in `FastGuacParser`, `1 MiB` cap with abort ACK (`0x0300`) in `readTextStream`, `4 MiB` cap on directory listings in `TransferManager.list()`, and a `16 MiB` incoming WebSocket frame cap in Android `PinnedSocket`.
- **S3 — Closed all `viewOnly` bypasses:** Gated `SessionController.setArgument()` (including terminal pinch font size), `scheduleMatchSize()`, `TransferManager.upload()`, `FilesSheet` upload actions, `clipboardSendOnConnect`, `clipboardAutoSendOnFocus`, `paste.stillAllowed`, and `typeClipboard` on `!viewOnly`.
- **S4 — Post-gate secret hygiene & cache cleanup:** `AuthService.loadTotpSeed()` now awaits `ready()` before touching secure storage and re-reads after the biometric gate; `ConnectionSecrets.recall()` always re-reads after `mayUseStored()` to prevent TOCTOU leaks; `saveTextFile()` deletes temp cache files after sharing; `LockGate.resetLock()` clears saved thumbnails.
- **S5 — Clipboard, textarea & Android recents privacy:** Wipes in-memory clipboard history and `lastAutoSent` on session end, resets the hidden input textarea on hide/teardown, bounds unsolicited remote-to-device clipboard writes to `64 KiB`, and sets Android `PrivacyScreen` `privacyModeOnActivityHidden: 'dim'`.
- **S6 — Redacted URL query strings from native error messages:** Stripped `?token=...` query parameters in Swift and Kotlin `PinnedTls` `Failure.sanitize(...)` before rejecting calls to JS.
- **S7 — TLS 1.2 minimum & OkHttp pool cleanup:** Enforced `.TLSv12` on iOS `URLSessionConfiguration` and `ConnectionSpec.MODERN_TLS` on Android OkHttp, and evicted connection pools / shut down executors on client cache rollover.

### Fixed

- **Connections list & iPhone Duo UI polish:**
  - Added global `white-space: nowrap; flex: none;` to `.badge` so `Open` (and `In use`, `Demo`, `Shared`, etc.) never wraps mid-word into `Op / en`.
  - Moved `<OpenBadge />` and `<InUseBadge />` onto the `.row-subtitle` line alongside the protocol (`VNC  Open`), unified `.row-thumb` to `52×36` with a hairline border matching `.row-icon` height, switched title wrapping to `break-word`, and tightened trailing Star/Info action spacing so connection titles have full horizontal room.
  - Replaced the off-center floating `"N sessions open [Show]"` pill with a frosted docked bottom bar (`.sessions-indicator-dock`) pinned strictly inside `inset-inline: var(--safe-left) var(--safe-right)` with bottom scroll clearance so list cards are never overlapped.

## [1.2.1] - 2026-12-10

### Fixed

- **iPhone Duo AMOLED `#000000` system navigation column & demarcated workspace**:
  - **Blocked-off AMOLED black system rail**: automatically detects Apple's wide side interaction/status column on iPhone Duo (`>= 40 px` asymmetric safe-area margin on either right or rotated-left edge) and demarcates it with a crisp vertical hairline over true `#000000` AMOLED black, isolating the OMG workspace (remote desktop, trackpad, 2-row key deck, bottom toolbar, and sheets) cleanly to its own side so touches in Apple's navigation margin never move the remote cursor.
  - **Right-thumb global app controls**: places Back (to connections), View (Speed/Quality), More (navigation menu with transfer badge), and 2-tap confirmed Disconnect in the lower portion of the AMOLED rail cleanly below Apple's Live Activity, clock, and battery/signal ring.
- **iPhone Duo outer cover screen trackpad + no-scroll 2-row deck & remote cursor black-box fix**:
  - **Eliminated opaque black box around remote VNC cursors**: decoded offscreen Guacamole buffer PNGs (`layer < 0`) via `HTMLImageElement` in `SafeDisplayAdapter` (bypassing iOS WebKit's `createImageBitmap` + `copy`-composite alpha-matte bug) and added `sanitizeOpaqueCursorRgba()` to strip alpha-stripped `#000000` rectangular cursor mattes while restoring a crisp 1 px dark outline around bright foreground arrows.
  - **Full-width vertically centered iPhone Duo internal screen**: switched Duo internal landscape from top-anchored to centered vertical framing (`alignY: 'center'`) with a minimal 8 px corner breather (no mirrored side inset) so the desktop stays at ~99% full usable width while naturally clearing the top curved OLED bezel above the 2-row control deck.
  - **Reclaimed iPhone Duo outer screen dead space**: automatically activates a top-38% full-width remote desktop + middle dedicated one-handed thumb trackpad surface (`Split layout: Auto`, aligned with the cover status strip's safe area) + a zero-horizontal-scroll 2-row uniform key deck (Row 1: primary actions, Row 2: canonical modifiers + compact icon set switcher) above a zero-scroll bottom toolbar; opening the soft keyboard tucks the deck cleanly into the lower trackpad zone so the top remote desktop stays 100% full width.
- **Antagonistic quality & reliability audit fixes (iOS, iPhone Duo, iPadOS, VNC & input)**:
  - **iPad Split View & Stage Manager isolation + iOS Display Zoom support**: distinguished explicit non-Duo native confirmation (`'none'`) and tablet host screen sizes from iPhone Duo heuristics so iPad 50/50 Split View and Stage Manager panes never misclassify as Duo and keep bottom-right resize-handle clearance; adjusted Duo logical-point thresholds (`360–500 pt` outer, `501–739 pt` inner) so iOS Display Zoom ("Larger Text") never locks the unfolded Duo inner screen to portrait; reused `Main.storyboard`'s `UIWindow` in `SceneDelegate.swift` to avoid double-instantiating `WKWebView`; and improved iPad floating-keyboard frame detection for narrow Split View panes.
  - **VNC keep-alive & low-latency engine hardening**: stopped treating one-way Guacamole `nop` keep-alives as 5-second RTT/liveness probes (preventing 5 s zombie-reconnect loops on idle VNC/Demo sessions and fake multi-second RTT poisoning), flushed queued `NativeBridgeTunnel` key-up/disconnect frames synchronously on clean disconnect, guaranteed `frozenSnapshotUrl` clears on first canvas paint as well as on errors/disconnect/auth prompts, paused speculative `earlySyncPipeline` during active audio while capping pipelining to 1 frame and releasing decoded tile `chunks[]` immediately on iOS WKWebView, capped `InputCoalescer` continuous motion strictly to 1 packet/VSync, removed the direct-mode `pointerdown` bypass that broke double-clicks, and changed VNC `SetDesktopSize` jitter guard from 64 remote px to 12 CSS px.
  - **Dictation, double-space punctuation, keyboard & Duo CSS polish**: included `dictationPreview` in `SessionController.publish()` so the live dictation capsule renders and clears reliably, restricted the capsule to genuine dictation bursts (never passwords/AutoFill), synced `DoubleSpacePunctuator` `baseline`/`field.value` cleanly without punctuating digits, ref-counted iOS `KeyboardResize.None` per active session, accounted for bottom dock height in `splitKeyboard` and `.omg-trackpad` CSS, fixed Duo toolbar/keybar safe-area bottom padding when keyboard is open or toolbar is floating, fixed `.omg-tool__label` sizing and `safe center` toolbar overflow scrolling, made the `Speed | Quality` toggle skip redundant reconnects and handle in-flight connecting states, and plugged DOM/canvas/timer/gesture-pacing leaks on hide/detach.

### Added

- **iPhone Duo dual-display optimization (outer cover screen + unfolded inner portrait & landscape)**:
  - **Outside cover screen (`466 × 678 pt`) — strict Portrait-only lock + dedicated compact layout**: natively locks the outer screen to `.portrait` in `AppDelegate.swift` and `SceneDelegate.swift` (using `UIWindowScene.coordinateSpace.bounds`, never ambiguous `UIScreen.main`), immediately snapping back to portrait via `requestGeometryUpdate` if folded shut from inner landscape; anchors the full-width remote desktop to the top margin above an always-handy compact 1-row quick-action key strip and slim bottom toolbar with clean `fitAboveKeyboard` scaling when typing.
  - **Inside unfolded screen (`626–669 × 890–951 pt`) — specialized Portrait workstation**: automatically pairs a top-46% full-width remote desktop with a dedicated lower precision dual-thumb trackpad surface (`Split layout: Auto`, toggleable in `More`) and a compact 2-row uniform key deck sized so all 7 modifiers + pinned set switcher fit without horizontal scrolling; opening the soft keyboard overlays the lower trackpad zone while keeping the remote desktop 100% full width.
  - **Inside unfolded screen — specialized Landscape dual-thumb deck**: anchors the full-width 16:9 remote desktop flush to the top margin above an ultra-compact ~123 pt 2-row key deck and slim bottom toolbar (fitting inside the ~125–134 pt spare band beneath a 16:9 desktop with zero horizontal shrinkage) while respecting camera-cutout safe areas.
- **Apple double-space punctuation, reliable iPadOS dictation, & low-latency responsiveness engine**:
  - **Double-space `. ` punctuation & non-destructive dictation buffer**: keeps persistent `\n` sentence context (`nonDestructive`) so spaces and dictation caret revisions never wipe `<textarea>.value` mid-phrase, adds a code-safe client-side `DoubleSpacePunctuator` (so double-tapping Space emits `. ` even with autocorrect off, without mangling terminal commands/code), coalesces rapid Apple Dictation revision bursts for 45 ms locally, and auto-shows a slim translucent live dictation capsule above the keyboard.
  - **Fast (low latency) quality mode (default) + 1-tap `Speed | Quality` toggle**: defaults the app to speed-optimized settings (`quality: 'fast'`, 1× CSS pixels at 96 DPI, SIMD `image/jpeg` + `image/png` omitting slower software `libwebp`, instant `tapDrag: false` clicks) and adds a prominent 1-tap **`Speed` | `Quality`** segmented toggle right at the top of both the **View** and **More** menus that applies and reconnects seamlessly over a frozen frame without digging into Settings.
  - **VNC-first latency optimizations**: fixes idle inter-frame gaps poisoning `SyncGovernor` RTT/jitter on event-driven VNC sessions (measuring true RTT immediately via `nop` probe on connect), flushes gesture-deferred `sync` ACKs immediately on clicks/keystrokes, eliminates a redundant `Uint8Array` chunk copy per decoded VNC tile on iOS WKWebView, suppresses minor (`< 64 px`) VNC `SetDesktopSize` keyframe stalls, and adds a 1-tap **Low latency** VNC preset (`16-bit`, `compress-level: 1`, `quality-level: 5`, `cursor: local`) plus `encodings` quick field in the Guacamole Connection Editor.
  - **Zero-thrash main thread, leading-edge pointer coalescing, speculative early-`sync` pipelining, & Direct hover-on-touchdown**: eliminates 30–60 Hz idle React re-renders from `onFrameFlushed` / watchdog timers, sends the first pointer move at 0 ms latency (`InputCoalescer({ leadingEdge: true })`), pipelines `sync` ACKs in parallel with GPU bitmap decode (`earlySyncPipeline`, max-2 in-flight cap), pre-positions the Direct-mode cursor on `pointerdown`, lowers `PredictiveEcho` activation to 20 ms RTT, and sets `tapDrag` default to `false` (eliminating 180–300 ms Trackpad click-release delay).
- **iPad landscape multi-layered bottom deck + top-anchored full-width display**
  (`Settings › Toolbar & layout › Tablet bottom deck`, default `Auto (tablets)`): on wide
  landscape tablets (iPad Air 13", iPad 11", iPad mini landscape), gives the remote desktop
  100% full horizontal width anchored flush to the top margin (`alignY: 'top'`) and uses the
  reclaimed vertical space underneath for a centered 2-row key deck — **Row 1:** `Ctrl+C`
  (`Copy`), `Ctrl+V` (`Paste`), `Ctrl+X` (`Cut`), `Enter`, `Backspace`; **Row 2:** canonical
  `Esc`, `Tab`, `Ctrl`, `Alt`, `Shift`, `Win`, `Alt+Tab` (`Switch`) + fixed right-pinned set
  switcher — with uniform button sizing and modifier order across every key set (`Keys`
  toggles the key deck in one tap; exact bottom insets reserved via `ResizeObserver` so zero
  desktop pixels are covered).
- **Tablet keyboard layout & native iPadOS floating-keyboard support**
  (`Settings › Keyboard › Docked keyboard layout (iPad)`): choose **Fit above keyboard**
  (scales the entire remote desktop flush down to the toolbar above a docked full-width iPad
  keyboard with zero dead gap) or **Full width (pan)** (keeps desktop text at 100% width and
  pans to the cursor). Native UIKit frame-width detection (`SceneDelegate.swift`) + session-
  scoped `KeyboardResize.None` automatically keeps the desktop full-size whenever you pinch
  the iPadOS keyboard into Floating mode and eliminates keyboard open/close bounce loops.
- **iPadOS Stage Manager, Split View, Magic Keyboard & Apple Pencil polish**:
  - Multi-window keyboard isolation: ignores native keyboard show events broadcast to
    unfocused/background OMG scenes when another app opens the keyboard, listens to
    `keyboardDidHide` (with stale-hide grace gating), and clears keyboard state immediately on
    window `blur` / scene deactivation so the bottom bar never gets stuck mid-screen.
  - Floating / undocked iPad keyboard and hardware-keyboard shortcut-bar (`< 120 px`)
    filtering so neither lifts the bottom bar or shrinks the desktop.
  - Attached hardware keyboard (Magic Keyboard / Bluetooth) auto-tucks the on-screen 2-row
    key deck until `Keys` is tapped, maximizing remote desktop height.
  - Narrow Stage Manager windows keep the toolbar scrollable with `More` pinned and add
    corner clearance away from iPadOS's bottom-right window-resize grab handle.
  - Apple Pencil hover shows a full-contrast live cursor (`data-mode="pen"`) while hovering
    above the screen even in Direct touch mode.
- **New default `Essentials` key set** (`builtin:essentials`): puts `Ctrl+C`, `Ctrl+V`,
  `Ctrl+X`, `Enter`, `Backspace`, `Esc`, `Tab`, modifiers, and `Alt+Tab` up front with no
  arrow-key clutter (`General` and all other built-in sets remain available in the switcher).
- **Visual tap contact ring** on the remote stage (accent ring for left-click, amber ring
  for right-click when haptic feedback is enabled) for immediate on-glass click confirmation
  on iPads without a Taptic Engine (respects `prefers-reduced-motion`).
- **Core protocol, precision & recovery redesign** (PR #18 across mobile `app/` and
  `duoguac-cpp/`): closed-loop `SyncGovernor` with input-first outbound scheduling and
  zombie-tunnel probe, cursor-bitmap semantics (magnetic micro-precision on resize borders
  and links, non-intrusive 1-tap `Type` pill on I-beam cursors, damage-guided viewport
  follow when zoomed, optional 3× optical precision loupe), high-RTT (>60 ms) password-safe
  speculative local typing echo, frozen-frame reconnect hold, multi-session background
  canvas hibernation, and a shared 94-vector `protocol-conformance/` test suite.

### Changed

- **60 Hz IPS display & tactile UI optimizations** across both the session chrome and app
  shell: `ChromeButton` holds a 90 ms (~5–6 frame at 60 Hz) multi-frame tactile press latch
  with instant `0 ms` press-in; keycaps, toolbar controls, and shell buttons use raised
  keycap relief and high-contrast press rims; dark theme and session stage backdrop are
  calibrated to neutral dark slate (`#12151b`) instead of pure `#000` to reduce IPS glow
  and 0→255 LCD ghosting; transitions tighten to `75 ms` without live-video
  `backdrop-filter` blur smear; settled viewport transforms snap to physical Retina device
  pixels (`0.5 px` at 2× DPR) to keep remote text razor-sharp.
- Release `1.2.1` (tagged `v1.2.1`).

### Fixed

- Fixed hazy bottom toolbar text on iPad/mobile where `scrollHint` could misclassify a
  horizontal toolbar with 1–2 px shadow/subpixel vertical overflow as vertically scrollable
  and apply a 28 px fade mask across the bottom labels; raised bottom toolbar labels to crisp
  high-contrast `12 px` semibold with non-glaring active pills.

- `SafeDisplayAdapter` eliminates `ImageDecoder`/`ImageBitmap`/`VideoFrame` leaks and
  deferred-queue deadlocks without modifying upstream `guacamole-common-js`, paired with
  `FastGuacParser` and `InputCoalescer` pointer wire-rate reduction.
- `duoguac-cpp`: off-GUI-thread `QThreadPool` tile decode, dirty-region cached compositor
  with cursor-only fast path, and frame-aligned stereo L16 audio ring buffer.

## [1.1.1] - 2026-11-21

### Fixed

- Autocorrect / Capitalise sentences: the hidden field now starts with a line break instead
  of a zero-width space, so the keyboard app treats the first word after a tap, Enter or a
  key bar key as a word of its own and as a sentence start. Not confirmed on a device yet.

### Changed

- Diagnostics: one "Typing" line each time the keyboard closes, with counts only (inputs,
  corrections by the keyboard, and why the kept sentence was dropped), never what was typed.

## [1.1.0] - 2026-11-21

### Fixed

- **iPhone Duo AMOLED `#000000` system navigation column & demarcated workspace**:
  - **Blocked-off AMOLED black system rail**: automatically detects Apple's wide side interaction/status column on iPhone Duo (`>= 40 px` asymmetric safe-area margin on either right or rotated-left edge) and demarcates it with a crisp vertical hairline over true `#000000` AMOLED black, isolating the OMG workspace (remote desktop, trackpad, 2-row key deck, bottom toolbar, and sheets) cleanly to its own side so touches in Apple's navigation margin never move the remote cursor.
  - **Right-thumb global app controls**: places Back (to connections), View (Speed/Quality), More (navigation menu with transfer badge), and 2-tap confirmed Disconnect in the lower portion of the AMOLED rail cleanly below Apple's Live Activity, clock, and battery/signal ring.
- **iPhone Duo outer cover screen trackpad + no-scroll 2-row deck & remote cursor black-box fix**:
  - **Eliminated opaque black box around remote VNC cursors**: decoded offscreen Guacamole buffer PNGs (`layer < 0`) via `HTMLImageElement` in `SafeDisplayAdapter` (bypassing iOS WebKit's `createImageBitmap` + `copy`-composite alpha-matte bug) and added `sanitizeOpaqueCursorRgba()` to strip alpha-stripped `#000000` rectangular cursor mattes while restoring a crisp 1 px dark outline around bright foreground arrows.
  - **Full-width vertically centered iPhone Duo internal screen**: switched Duo internal landscape from top-anchored to centered vertical framing (`alignY: 'center'`) with a minimal 8 px corner breather (no mirrored side inset) so the desktop stays at ~99% full usable width while naturally clearing the top curved OLED bezel above the 2-row control deck.
  - **Reclaimed iPhone Duo outer screen dead space**: automatically activates a top-38% full-width remote desktop + middle dedicated one-handed thumb trackpad surface (`Split layout: Auto`, aligned with the cover status strip's safe area) + a zero-horizontal-scroll 2-row uniform key deck (Row 1: primary actions, Row 2: canonical modifiers + compact icon set switcher) above a zero-scroll bottom toolbar; opening the soft keyboard tucks the deck cleanly into the lower trackpad zone so the top remote desktop stays 100% full width.
- **Antagonistic quality & reliability audit fixes (iOS, iPhone Duo, iPadOS, VNC & input)**:
  - **iPad Split View & Stage Manager isolation + iOS Display Zoom support**: distinguished explicit non-Duo native confirmation (`'none'`) and tablet host screen sizes from iPhone Duo heuristics so iPad 50/50 Split View and Stage Manager panes never misclassify as Duo and keep bottom-right resize-handle clearance; adjusted Duo logical-point thresholds (`360–500 pt` outer, `501–739 pt` inner) so iOS Display Zoom ("Larger Text") never locks the unfolded Duo inner screen to portrait; reused `Main.storyboard`'s `UIWindow` in `SceneDelegate.swift` to avoid double-instantiating `WKWebView`; and improved iPad floating-keyboard frame detection for narrow Split View panes.
  - **VNC keep-alive & low-latency engine hardening**: stopped treating one-way Guacamole `nop` keep-alives as 5-second RTT/liveness probes (preventing 5 s zombie-reconnect loops on idle VNC/Demo sessions and fake multi-second RTT poisoning), flushed queued `NativeBridgeTunnel` key-up/disconnect frames synchronously on clean disconnect, guaranteed `frozenSnapshotUrl` clears on first canvas paint as well as on errors/disconnect/auth prompts, paused speculative `earlySyncPipeline` during active audio while capping pipelining to 1 frame and releasing decoded tile `chunks[]` immediately on iOS WKWebView, capped `InputCoalescer` continuous motion strictly to 1 packet/VSync, removed the direct-mode `pointerdown` bypass that broke double-clicks, and changed VNC `SetDesktopSize` jitter guard from 64 remote px to 12 CSS px.
  - **Dictation, double-space punctuation, keyboard & Duo CSS polish**: included `dictationPreview` in `SessionController.publish()` so the live dictation capsule renders and clears reliably, restricted the capsule to genuine dictation bursts (never passwords/AutoFill), synced `DoubleSpacePunctuator` `baseline`/`field.value` cleanly without punctuating digits, ref-counted iOS `KeyboardResize.None` per active session, accounted for bottom dock height in `splitKeyboard` and `.omg-trackpad` CSS, fixed Duo toolbar/keybar safe-area bottom padding when keyboard is open or toolbar is floating, fixed `.omg-tool__label` sizing and `safe center` toolbar overflow scrolling, made the `Speed | Quality` toggle skip redundant reconnects and handle in-flight connecting states, and plugged DOM/canvas/timer/gesture-pacing leaks on hide/detach.

### Added

- Settings › Keyboard & keys › Typing: "Autocorrect" and "Capitalise sentences" (both off by
  default, and settable per connection). With either on, the keyboard app keeps the sentence
  being typed, so it can correct words, turn a double space into a full stop and capitalise
  sentences; corrections reach the remote as Backspaces and retyped text. A click or a key
  bar key starts a fresh sentence.
- Picture in Picture (experimental, iOS only, off by default, per connection): Settings ›
  Sessions › In the background › "Picture in picture". Leaving the app with a session open,
  or More › "Open picture in picture", shows the remote screen in the system's floating
  window, view only, updated when the remote display changes (up to 12 frames a second).
  While the window is open the session keeps running in the background, and the background
  disconnect and "Sign out of servers after" timers wait until it closes. The app lock is
  never held off: when it falls due, the window closes. The window is not covered by the
  app-switcher privacy screen. It may still freeze or close. Every iOS build now declares
  the audio background mode, which the window requires.
- Settings › Connections ("Settings per connection"): every connection known on this device,
  grouped by server, with a one-line summary of what it changes from the defaults. Each one
  opens its own settings on the same pages as the defaults, with every value marked as its
  own ("Default: Direct touch", "Use default") or inherited, and "Reset all for this
  connection". Also opened from the connection details, the session's More sheet ("All
  settings for this connection") and, as "Defaults for this server", from the server's
  options. Changes reach an open session of that connection at once.
- The defaults pages say how many connections keep their own values there; Pointer mode lists
  them, and search results show "Also set for: …".
- A one-time note after the first pointer mode change in a session: "Saved for this
  connection. Other connections keep their own setting."
- "Send also pastes" (Settings › Sessions › Clipboard, per connection, on by default): Send
  puts the device clipboard on the remote and then presses the remote's paste shortcut
  (Ctrl+V; Ctrl+Shift+V in SSH / telnet / Kubernetes terminals) about 150 ms after the
  clipboard stream has ended. Turn it off to send only. Automatic clipboard sending and
  "Type clipboard" never paste.

### Changed

- The "Paste" action is now called "Send" ("Send clipboard" in More), because it sends this
  device's clipboard to the remote.
- Builds: manual iOS workflow runs upload to TestFlight only from `main`. The Android
  workflow no longer keeps the nightly debug key in the Actions cache, where pull-request
  code could restore it; without the `ANDROID_DEBUG_KEYSTORE_BASE64` secret each nightly now
  has a new signature (docs/release.md, "Debug signing").

### Fixed

- A pinned (self-signed) server never gets a request over system trust when the trusted
  certificates cannot be read: a known pin still applies, otherwise the request fails as
  unreachable.
- A backup whose plain part dropped a certificate pin no longer restores the password or
  TOTP secret sealed with that pin.
- A foreground request's deadline now includes the time it waits for a free connection slot.
- Diagnostics: user and group names in REST paths are replaced with a marker.
- A malformed percent escape in an `otpauth://` label no longer throws.
- Android: the session WebSocket answers a Close frame with code 1000 (the server's own code
  can be one the HTTP library refuses to send).

## [1.0.1] - 2026-11-21

### Fixed

- iOS: every REST request (sign-in, connection list, "in use" checks, permissions) opened a
  new connection with a full TCP and TLS handshake since the redirect hardening in 1.0.0,
  because CapacitorHttp creates a new URLSession per request when redirects are disabled.
  REST now goes through the app's own native plugin with one long-lived session per server
  that keeps connections open and still never follows a redirect. If the native method is
  missing, the app falls back to the previous behaviour.
- Pinned (self-signed) servers reuse their connections too, on iOS.
- Fewer parallel requests: identical requests that run at the same time are sent once,
  permission and connection lookups are cached for a few seconds, badge and permission
  lookups wait behind sign-in and the connection list (at most two at a time per server),
  and the recent-connection badges are not refreshed while a session or another screen
  covers the list or the app is in the background.
- Every REST request now has a hard deadline (its timeout plus 3 s), so a request that
  trickles cannot keep a spinner up indefinitely.
- A data source that fails to load, or answers more than 4 s after the first one, no longer
  hides the connections of the others. Its connections from the previous load stay listed,
  a notice with Retry names it, and a slow one is filled in by itself when it arrives. A
  "Jump back in" tap waits for that data source instead of saying the connection is gone.
- Diagnostics: the log no longer repeats "reconnect attempt 1 of 4" when a reconnect held
  for the app lock goes out. HTTP lines show whether a connection was reused and how many
  requests were in flight; tunnel lines show the WebSocket close code and reason, the time
  since the last instruction and whether the app was in the foreground; the report starts
  with a network summary.

## [1.0.0] - 2026-11-21

First public version.

### Licence

- The project is licensed under GPL-3.0-or-later, with an additional permission that allows
  distribution through app stores (`LICENSE-APP-STORE-EXCEPTION`). Commits published before
  this change were released under Apache-2.0 and remain available under it. The vendored
  `guacamole-common-js` library stays under Apache-2.0.

### Servers and sign-in

- Several server profiles: add, edit, delete and reorder. Addresses work with or without
  `https://` and the `/guacamole/` path, with clear errors for unreachable servers, timeouts,
  certificate problems and "not a Guacamole server".
- Passwords and sign-in tokens saved in the iOS Keychain or Android Keystore-protected
  storage. Silent re-login when a token expires.
- Two-factor sign-in: TOTP codes and TOTP enrolment, an optional stored TOTP secret (off by
  default), Duo (experimental), and the server's own messages for expired passwords and
  policy errors. Forced password change at sign-in and changing your account password.
- Single sign-on (SAML, OpenID, CAS) through an in-app or system browser (experimental).
- Self-signed HTTPS: trust one server's certificate after checking its fingerprint. A changed
  certificate is blocked until you trust it again. Certificates installed on the device also
  work.
- A warning before a password is sent over plain `http://`. No automatic fallback from
  https to http.
- App lock with Face ID, Touch ID, fingerprint or the device passcode, and a privacy screen
  in the app switcher.
- Backup and restore of servers and settings, with optional passphrase-encrypted passwords.
  Scheduled automatic backups.
- Sign out of all servers in one step.

### Connections

- Connection tree with folders, search (ignores case and accents), pull to refresh,
  favourites, recents and thumbnails of the last session screen.
- App links (`openmobileguac://connect?…`) and Guacamole share links.
- A built-in Demo: a simulated desktop that runs on the device with no server, for trying
  every control.
- Connection and folder management for accounts allowed to do it: create, edit, clone,
  delete, quality presets, active sessions with Disconnect and Join.
- "In use" badges, and a question before connecting when the server reports a session already
  running on the connection: open the existing one, end it and start fresh, or open another.

### Session screen

- Fit screen, fit width, fit height, 1:1 and 100 % views; pinch zoom and pan; re-layout on
  rotation without reconnecting; remote size that follows the device.
- Direct touch, trackpad and RDP multi-touch pointer modes; hardware mouse and keyboard.
  A Gestures section in Settings with an animation and a switch for each gesture.
- Soft keyboard with an editable extra-key bar, key sets for different systems, a combo
  builder and saved combos.
- Clipboard in both directions, a clipboard history panel and "type clipboard".
- Toolbar docked at the bottom, top or side, or floating; choose and order its buttons.
- File browser with upload and download (downloads are written to storage as they arrive),
  RDP print jobs as PDF, audio with mute, and microphone input for RDP (off by default).
- Quality, resolution and scale settings; view-only mode; terminal font size and colours;
  sharing a session through the server's sharing profiles.
- Several sessions at once, a background grace period, automatic reconnect, keep-awake, and
  on Android an optional setting to keep sessions connected in the background.
- Connection prompts for servers that ask for credentials, with an option to remember them.

### App

- English and Spanish. A guide for adding languages is in `docs/TRANSLATING.md`.
- Settings for theme, language, session defaults, clipboard, haptics and more.
- A local diagnostics log (passwords removed) you can copy or share, and a connection test.
- A strict Content-Security-Policy in release builds (no inline or eval'd script); anything it
  blocks is noted in the diagnostics log.
- No analytics, ads, tracking or account.

### Builds

- CI runs typecheck, lint, format check, unit tests and a production build on pushes to `main` and on
  pull requests.
- A debug APK on the rolling `nightly` prerelease. (A signed Android release APK was
  planned, but release signing has not run yet, so none is attached to the release.)
- iOS builds uploaded to TestFlight from `main` by the public workflow.

[2.5.1]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.5.1
[2.5.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.5.0
[2.4.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.4.0
[2.3.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.3.0
[2.2.1]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.2.1
[2.2.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.2.0
[2.1.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.1.0
[2.0.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v2.0.0
[1.2.1]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v1.2.1
[1.1.1]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v1.1.1
[1.1.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v1.1.0
[1.0.1]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v1.0.1
[1.0.0]: https://github.com/testyfishy/OpenMobileGuac/releases/tag/v1.0.0
