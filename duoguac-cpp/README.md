# DuoGuac (C++20 / Qt 6)

Native dual-screen Apache Guacamole 1.6.0 client built specifically for **DuoLinux** (Retroid Duo Lite running KDE Plasma), kept alongside the existing Capacitor mobile app in `app/`.

## Dual-Screen Design (Retroid Duo Lite / KDE Plasma)

- **Top Screen (`DuoGuac Display`)**: Fullscreen, zero-chrome remote desktop viewport (`RemoteDisplayWidget`) with `Fit Screen`, `Fit Width`, `Fit Height`, `1:1` pixel modes, pinch zoom/pan, direct touch/mouse input, hardware keyboard passthrough, and remote/fallback cursor rendering.
- **Bottom Screen (`DuoGuac Controls`)**: Persistent touchscreen cockpit (`ControlDeckWidget`) featuring:
  - **Keyboard**: Persistent full US QWERTY touchscreen keyboard with sticky/lockable `Ctrl`, `Alt`, `Shift`, `Super`, `Fn` (`F1–F12`), navigation keys, and 1-tap macros (`Ctrl+Alt+Del`, `Alt+Tab`, `Ctrl+Shift+Esc`).
  - **Trackpad**: Relative touch trackpad with adjustable sensitivity, 1-finger tap left-click, 2-finger tap right-click, 2-finger scroll, `Drag Lock`, and dedicated Left/Middle/Right/Scroll buttons.
  - **Split**: Compact utility/modifier pad beside the trackpad.
  - **Clipboard & Macros**: Two-way UTF-8 clipboard editor (`Send`, `Send & Paste`, `Type Keys`, `Pull System Clipboard`) plus common desktop/terminal shortcuts.
  - **Servers**: Server profile manager, TOTP / extra-credentials login, per-host SHA-256 TLS certificate fingerprint trust dialog, and searchable connection tree.

## Architecture & PR Roadmap

1. **PR #1 (`feat/duoguac-core-scaffold`) — Core Protocol & Networking** *(merged)*
   - `duoguac_core`: incremental `GuacParser`, `GuacStatus`, `GuacKeysyms`, `GuacUrl`, `GuacModels`, `ProfileStore`, `GuacTlsPinStore`, `GuacAuthClient`, `GuacTunnel`.
2. **PR #2 (`feat/duoguac-display-audio`) — Renderer, Clipboard, Audio & Streams** *(merged)*
   - `duoguac_session`: `GuacLayer`, `GuacDisplay`, `RawAudioFormat`, `GuacAudioPlayer`, `GuacClient`.
3. **PR #3 (`feat/duoguac-dual-screen-ui`) — KDE Plasma Dual-Screen UI**
   - `duoguac_ui`: `ViewportModel`, `RemoteDisplayWidget`, `TouchKeyboardWidget`, `TrackpadWidget`, `SessionManager`, `ControlDeckWidget`, `DualScreenManager`, plus KDE Plasma KWin rules & install scripts in `packaging/`.

## Dependencies

- CMake 3.20+
- C++20 compiler (GCC 11+, Clang 14+, or MSVC)
- Qt 6.4+ (`Core`, `Gui`, `Widgets`, `Network`, `WebSockets`, `Multimedia`, `Test`)
- `qt6-image-formats-plugins` (for WebP decoding)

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

## Build, Install & Run on DuoLinux

```sh
./duoguac-cpp/packaging/build-and-install.sh
./duoguac-cpp/packaging/install-kwin-rules.sh   # optional: pins top/bottom windows in KWin
duoguac
```

### CLI Options
- `--single-screen` — Force single-window vertical split mode (useful for desktop testing)
- `--swap-screens` — Swap top and bottom display assignments
- `--windowed` — Run dual windows in normal decorated windows instead of fullscreen
- `--top-screen <name>` / `--bottom-screen <name>` — Override screen selection by Qt connector name (e.g. `DSI-1`, `DP-1`)
- `--tab <name>` — Open a specific bottom-screen tab at startup (`keyboard`, `trackpad`, `split`, `clipboard`, `servers`)
- `--split-left <kind>` / `--split-right <kind>` — Set Split View left/right modules at startup (`keyboard`, `trackpad`, `macros`, `clipboard`)

### Manual Build & Tests
```sh
cmake -S duoguac-cpp -B duoguac-cpp/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build duoguac-cpp/build --parallel
QT_QPA_PLATFORM=offscreen ctest --test-dir duoguac-cpp/build --output-on-failure
```

### Cross-Build ARM64 on x86_64 Linux / WSL2
Build and run the full ARM64 Debian 13 (Trixie) Qt 6 test suite locally via Docker (`qemu-aarch64`) without using CPU/RAM on the Duo, then deploy only the finished binary:

```sh
./duoguac-cpp/packaging/cross-build-arm64.sh
./duoguac-cpp/packaging/deploy-to-duo.sh duo@duo --kwin-rules
```

## License

GPL-3.0-or-later (matching the parent OpenMobileGuac repository).
