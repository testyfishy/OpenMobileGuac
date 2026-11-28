# DuoGuac (C++20 / Qt 6)

Native dual-screen Apache Guacamole 1.6.0 client for **DuoLinux** (Retroid Duo Lite running KDE Plasma), kept alongside the existing Capacitor mobile app in `app/`.

## Architecture & PR Roadmap

1. **PR #1 (`feat/duoguac-core-scaffold`) — Core Protocol & Networking** *(merged)*
   - `duoguac_core` static library (Qt6 Core, Network, WebSockets — no GUI dependency):
     - Streaming Guacamole instruction parser and serializer (`GuacParser`, `GuacInstruction`) with full UTF-16 surrogate pair / Unicode codepoint counting
     - Guacamole 1.6.0 status codes & reconnect classification (`GuacStatus`)
     - X11 keysym mapping, US Shift-state normalization for `guacd`, chord builder, and Unicode text key sequence generator (`GuacKeysyms`)
     - Server URL normalization, probe candidate generation, and WebSocket connect-query serialization (`GuacUrl`)
     - REST API client (`GuacAuthClient`) for server probing, login/TOTP/extra fields, 1.5.x/1.6.0 session validation, logout, and multi-datasource connection trees
     - `QWebSocket` tunnel with `"guacamole"` subprotocol, internal UUID/ping/keep-alive/timeout handling (`GuacTunnel`)
     - Per-host SHA-256 leaf certificate pinning (`GuacTlsPinStore`) and profile persistence (`ProfileStore`)

2. **PR #2 (`feat/duoguac-display-audio`) — Renderer, Clipboard, Audio & Streams**
   - `duoguac_session` static library (Qt6 Gui, Multimedia + `duoguac_core`):
     - Multi-layer 2D `GuacLayer` & `GuacDisplay` frame compositor (`img`, `png`, `jpeg`, `copy`, `put`, `transfer` 0x0..0xF, `rect`, `cfill`, `cstroke`, `lfill`, `lstroke`, `clip`, `push`/`pop`, `transform`, `move`, `shade`, `distort`, `cursor`, `sync`)
     - Two-way UTF-8 byte-safe clipboard bridge (handles astral characters and 6048-byte base64 chunking)
     - `Qt6::Multimedia` raw PCM audio player (`GuacAudioPlayer` for `audio/L16` and `audio/L8`) with mute support and latency capping
     - `GuacClient` protocol orchestrator with `required`/`argv` credential streaming and `nest` instruction support

3. **PR #3 (`feat/duoguac-dual-screen-ui`) — KDE Plasma Dual-Screen UI** *(planned)*
   - `DualScreenManager` enumerating both Retroid Duo Lite displays via `QGuiApplication::screens()`
   - **Top screen**: borderless remote desktop viewport (`RemoteDisplayWindow`) with fit modes, zoom/pan, and remote cursor
   - **Bottom screen**: persistent `ControlDeckWindow` with full touchscreen QWERTY + sticky modifiers + F-keys/macros, relative trackpad surface, clipboard bar, and server/connection switcher + KWin window rule helpers

## Dependencies

- CMake 3.20+
- C++20 compiler (GCC 11+, Clang 14+, or MSVC)
- Qt 6.4+ (`Core`, `Gui`, `Network`, `WebSockets`, `Multimedia`, `Test`; plus `Widgets` in PR #3)
- `qt6-image-formats-plugins` (for WebP image decoding)

### Debian / Ubuntu / KDE neon
```sh
sudo apt install cmake ninja-build g++ qt6-base-dev qt6-websockets-dev qt6-multimedia-dev qt6-image-formats-plugins
```

### Arch Linux / SteamOS / DuoLinux
```sh
sudo pacman -S cmake ninja gcc qt6-base qt6-websockets qt6-multimedia qt6-imageformats
```

### Fedora
```sh
sudo dnf install cmake ninja-build gcc-c++ qt6-qtbase-devel qt6-qtwebsockets-devel qt6-qtmultimedia-devel qt6-qtimageformats
```

## Build & Run Tests

```sh
cmake -S duoguac-cpp -B duoguac-cpp/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build duoguac-cpp/build --parallel
QT_QPA_PLATFORM=offscreen ctest --test-dir duoguac-cpp/build --output-on-failure
```

## License

GPL-3.0-or-later (matching the parent OpenMobileGuac repository).
