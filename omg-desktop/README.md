# OpenMobileGuac Desktop (Windows ARM64 & x64)

An ultra-lightweight, zero-install, single-file C++20 native Windows remote desktop client for **Apache Guacamole** and **Direct VNC (RFB 3.8)** — built specifically for fast laptop-to-workstation sessions (such as remoting from a Windows on ARM Surface into a home workstation).

## Why a Native Portable `.exe`?

- **Zero install, zero dependencies:** Single ~500 KB–1 MB standalone `.exe` compiled with static CRT (`/MT`) using only inbox Windows 10/11 APIs (`Direct3D 11`, `WIC`, `WinHTTP`, `WinSock2`, `DPAPI`). No Qt, no Electron, no Chromium, no VC++ redistributable.
- **Native Windows on ARM64 + x64:** Built in parallel for both **ARM64** (Surface Pro / Surface Laptop Snapdragon) and **x64** (Intel/AMD).
- **Razor-sharp text on HiDPI 3:2 displays:** Direct3D 11 flip-model renderer with partial dirty-rect GPU texture uploads and an embedded **AMD FidelityFX CAS (Contrast-Adaptive Sharpening)** pixel shader (`Off` / `Crisp` / `Max`).
- **True keyboard capture:** Optional `WH_KEYBOARD_LL` **Keys: Captured** mode forwards `Alt+Tab`, `Win`, `Ctrl+W`, `Ctrl+T`, and `PrtSc` directly to your remote PC instead of the local OS/browser (`Ctrl+Alt+Pause` or `Ctrl+Alt+ScrollLock` escapes anytime).
- **Both protocols in one binary:**
  - **Apache Guacamole:** Auto-discovers `/guacamole/`, authenticates via `/api/tokens`, lists your connection tree, streams over WinHTTP WebSocket with priority input queues, mouse coalescing, and `SyncGovernor` latency pacing.
  - **Direct VNC (RFB 3.8):** Native `TCP_NODELAY` engine supporting None & VNCAuth DES, Tight (Fill, WIC hardware JPEG, Copy/Palette/Gradient + 4 zlib streams), ZRLE, CopyRect, Raw, RichCursor, ContinuousUpdates, Fence RTT probing, ExtendedClipboard, and **Lossless Text Settle**.
- **Portable encrypted config:** Saves profiles, preferences, and SHA-256 TLS certificate pins in `omg-desktop.json` right next to the `.exe` with passwords encrypted via **Windows DPAPI** (automatically falls back to `%LOCALAPPDATA%\OpenMobileGuac` if run from a read-only folder).

## Quick Start

1. Download **`OMG-Desktop-win-arm64.exe`** (Windows on ARM / Surface) or **`OMG-Desktop-win-x64.exe`** (Intel/AMD) from the [GitHub Releases](https://github.com/testyfishy/OpenMobileGuac/releases) page.
2. Put it in any folder (e.g. `Desktop` or `Documents\OMG`) and double-click — no installation required.
3. Click **`+ Guacamole`** (enter your server URL, username, password → **Sign In**, then double-click your PC) or **`+ Direct VNC`** (enter `host:5900` → **Connect VNC**).

## Session Controls

- **Mode: Speed / Quality:** One-click switch between low-latency streaming and maximum fidelity.
- **CAS: Crisp / Max / Off:** Cycles GPU Contrast-Adaptive Sharpening for text clarity.
- **Keys: Normal / Captured:** Toggles OS shortcut capture (`Alt+Tab`, `Win`, etc.). Press **`Ctrl+Alt+Pause`** to release anytime.
- **Scale: Fit / 1:1:** Switches aspect-preserving fit vs. native 1:1 pixels.
- **F11:** Fullscreen mode (press **`F11`** or **`Ctrl+Alt+Shift`** to restore the toolbar).

## Building Locally (Visual Studio 2022 + CMake)

```powershell
# Native x64 + unit tests
cmake -S omg-desktop -B omg-desktop/build-x64 -G "Visual Studio 17 2022" -A x64
cmake --build omg-desktop/build-x64 --config Release --parallel
ctest --test-dir omg-desktop/build-x64 -C Release --output-on-failure

# Native Windows on ARM64 (cross-compiled from x64 or native on ARM64)
cmake -S omg-desktop -B omg-desktop/build-arm64 -G "Visual Studio 17 2022" -A ARM64 -DOMG_DESKTOP_BUILD_TESTS=OFF
cmake --build omg-desktop/build-arm64 --config Release --parallel
```
