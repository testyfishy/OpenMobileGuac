# OpenMobileGuac Desktop (Windows ARM64 / x64 / x86 & macOS Universal)

An ultra-lightweight, zero-install, portable C++20 native desktop remote client for **Apache Guacamole** and **Direct VNC (RFB 3.8)** — built for fast, crisp laptop-to-workstation sessions on **every Windows architecture (ARM64, x64, x86)** and **macOS Universal (Apple Silicon + Intel)**.

## Why a Native Portable Desktop Client?

- **Zero install, zero external dependencies:**
  - **Windows (`ARM64` / `x64` / `x86`):** Single standalone `.exe` compiled with static CRT (`/MT`) using only inbox Windows 10/11 APIs (`Direct3D 11`, `WIC`, `WinHTTP`, `WinSock2`, `DPAPI`). No Qt, no Electron, no Chromium, no VC++ redistributable.
  - **macOS (`Universal arm64 + x86_64`):** Single portable `OMG-Desktop.app` using only Apple system frameworks (`Cocoa`, `Metal`, `MetalKit`, `ImageIO`, `NSURLSession`, `Security`). Runs natively on both Apple Silicon (M-series) and Intel Macs.
- **Razor-sharp text on HiDPI & Retina displays:** Direct3D 11 (Windows) and Metal (macOS) GPU renderers with partial dirty-rect texture uploads and an embedded **AMD FidelityFX CAS (Contrast-Adaptive Sharpening)** pixel shader (`Off` / `Crisp` / `Max`).
- **True keyboard control:**
  - **Windows:** Optional `WH_KEYBOARD_LL` **Keys: Captured** mode (installed only during active sessions) forwards `Alt+Tab`, `Win`, `Ctrl+W`, `Ctrl+T`, and `PrtSc` directly to your remote PC (**`Ctrl+Alt+Home`**, **`Ctrl+Alt+Shift+F11`**, or **`Ctrl+Alt+Pause`** releases anytime — works on Surface laptops without Pause/ScrollLock keys).
  - **macOS:** Built-in **`Cmd→Ctrl`** toggle maps macOS Command shortcuts naturally to Windows/Linux remote hosts, with full macOS Edit menu (`Cmd+V`, `Cmd+C`, `Cmd+A`, `Cmd+Q`).
- **Both protocols in one tiny binary:**
  - **Apache Guacamole:** Auto-discovers `/guacamole/`, authenticates via `/api/tokens`, lists your connection tree, streams over WebSocket with priority input queues, mouse coalescing, and `SyncGovernor` pacing.
  - **Direct VNC (RFB 3.8):** Native `TCP_NODELAY` engine supporting None & VNCAuth DES, Tight (Fill, hardware WIC/ImageIO JPEG, Copy/Palette/Gradient + 4 zlib streams), ZRLE, CopyRect, Raw, RichCursor, ContinuousUpdates, Fence RTT probing, ExtendedClipboard, and **Lossless Text Settle**.
- **Portable encrypted config:** Saves profiles, preferences, and SHA-256 TLS certificate pins in `omg-desktop.json` right next to the `.exe` or `.app` (with passwords encrypted via **Windows DPAPI** or **macOS Keychain/AES-256**), automatically falling back to `%LOCALAPPDATA%\OpenMobileGuac` or `~/Library/Application Support/OpenMobileGuac` if run from a read-only folder.

## Downloads

Grab the portable binary for your machine from [GitHub Releases](https://github.com/testyfishy/OpenMobileGuac/releases/latest):

| Platform | File | Notes |
| --- | --- | --- |
| **Windows on ARM64** (Surface / Snapdragon) | `OMG-Desktop-*-win-arm64.exe` | Native ARM64 single `.exe` — fastest & best battery on Surface ARM |
| **Windows x64** (Intel / AMD 64-bit) | `OMG-Desktop-*-win-x64.exe` | Native 64-bit single `.exe` |
| **Windows x86** (Universal 32-bit Windows) | `OMG-Desktop-*-win-x86.exe` | Runs everywhere (x86, x64, and ARM64) |
| **macOS Universal** (Apple Silicon + Intel) | `OMG-Desktop-*-macos-universal.zip` | Unzip and double-click `OMG-Desktop.app` (macOS 13+) |

> **First-launch notes (unsigned portable builds):**
> - **Windows:** If Microsoft Defender SmartScreen warns on an unsigned portable `.exe`, click **More info → Run anyway** (you can verify integrity via `SHA256SUMS.txt` on the release page).
> - **macOS:** Since the portable `.app` is ad-hoc signed without an Apple Developer ID notarization ticket, right-click `OMG-Desktop.app` → **Open** on first launch (or run `xattr -dr com.apple.quarantine OMG-Desktop.app`).

## Building Locally

```powershell
# Windows (auto-detects Visual Studio 2022 / 2026)
cmake -S omg-desktop -B omg-desktop/build-x64 -A x64
cmake --build omg-desktop/build-x64 --config Release --parallel
ctest --test-dir omg-desktop/build-x64 -C Release --output-on-failure

# Windows ARM64 or Win32 (x86)
cmake -S omg-desktop -B omg-desktop/build-arm64 -A ARM64 -DOMG_DESKTOP_BUILD_TESTS=OFF
cmake --build omg-desktop/build-arm64 --config Release --parallel
```

```bash
# macOS Universal (Apple Silicon + Intel)
cmake -S omg-desktop -B omg-desktop/build-macos -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0
cmake --build omg-desktop/build-macos --parallel
ctest --test-dir omg-desktop/build-macos --output-on-failure
```
