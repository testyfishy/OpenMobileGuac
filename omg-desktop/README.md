# OpenMobileGuac Desktop (Windows ARM64 / x64 / x86 & macOS Universal)

An ultra-lightweight, zero-install, portable C++20 native desktop remote client for **Apache Guacamole** and **Direct VNC (RFB 3.8)** — built for fast, crisp laptop-to-workstation sessions on **every Windows architecture (ARM64, x64, x86)** and **macOS Universal (Apple Silicon + Intel)**.

## Why a Native Portable Desktop Client?

- **Zero install, zero external dependencies, zero sidecar files:**
  - **Windows (`ARM64` / `x64` / `x86`):** Single standalone `.exe` compiled with static CRT (`/MT`) using only inbox Windows 10/11 APIs (`Direct3D 11`, `WIC`, `WinHTTP`, `WinSock2`, `DPAPI`, `CNG`). No Qt, no Electron, no Chromium, no VC++ redistributable, and no plaintext sidecar files dropped beside the `.exe`.
  - **macOS (`Universal arm64 + x86_64`):** Single portable `OMG-Desktop.app` using only Apple system frameworks (`Cocoa`, `Metal`, `MetalKit`, `ImageIO`, `NSURLSession`, `Security`). Runs natively on both Apple Silicon (M-series) and Intel Macs.
- **Razor-sharp text on HiDPI & Retina displays:** Direct3D 11 (Windows) and Metal (macOS) GPU renderers with partial dirty-rect texture uploads and an embedded **AMD FidelityFX CAS (Contrast-Adaptive Sharpening)** pixel shader (`Off` / `Crisp` / `Max`).
- **True keyboard control:**
  - **Windows:** Optional `WH_KEYBOARD_LL` **Keys: Captured** mode (installed only during active sessions) forwards `Alt+Tab`, `Win`, `Ctrl+W`, `Ctrl+T`, and `PrtSc` directly to your remote PC (**`Ctrl+Alt+Home`**, **`Ctrl+Alt+Shift+F11`**, or **`Ctrl+Alt+Pause`** releases anytime — works on Surface laptops without Pause/ScrollLock keys).
  - **macOS:** Built-in **`Cmd→Ctrl`** toggle maps macOS Command shortcuts naturally to Windows/Linux remote hosts, with full macOS Edit menu (`Cmd+V`, `Cmd+C`, `Cmd+A`, `Cmd+Q`).
- **Full Apache Guacamole & Direct VNC parity in one tiny binary:**
  - **Apache Guacamole:** Auto-discovers `/guacamole/`, authenticates via `/api/tokens` (including TOTP/MFA), lists your connection tree, streams over WebSocket with priority input queues, mouse coalescing, `SyncGovernor` pacing, and full runtime **`required` credential prompts** (VNC password, RDP username/domain/password, SSH passphrase/private key, SFTP/gateway params) with optional encrypted per-connection remember and anti-loop protection.
  - **Direct VNC (RFB 3.8):** Native `TCP_NODELAY` engine supporting None & VNCAuth DES, Tight (Fill, hardware WIC/ImageIO JPEG, Copy/Palette/Gradient + 4 zlib streams), ZRLE, CopyRect, Raw, RichCursor, ContinuousUpdates, Fence RTT probing, ExtendedClipboard, and **Lossless Text Settle**.
- **Live In-Session Status/Error Overlay & Redacted Diagnostics Log:**
  - Clear dark in-session status overlay (`Connecting`, `Waiting`, `Prompting`, `Error`) with structured Guacamole status mapping (distinguishing remote host auth failure from expired Guacamole tokens), one-click **Retry** / **Re-sign in**, and dark TLS TOFU certificate approval modals.
  - Built-in **Diagnostics Log** (500-entry ring buffer) that automatically redacts secrets (`token=`, `password=`, `Guacamole-Token:`, `Authorization:`, JSON secrets, PEM keys, JWTs) at log ingestion and supports one-click copy/export with hostnames & IPs redacted.

## Where Your Saved Data Lives (Zero Sidecar Files)

**Your credentials and settings are never stored inside the `.exe` / `.app` binary and never written as loose files next to it.** Instead, OpenMobileGuac Desktop stores everything in your operating system's built-in, per-user protected storage on the device you run it on:

| Platform | Where Protected Data & Keys Live | How It Is Encrypted | Completely Reset / Wipe All Saved Data |
| --- | --- | --- | --- |
| **Windows** (`ARM64`, `x64`, `x86`) | Per-user Windows Registry:<br>`HKEY_CURRENT_USER\Software\OpenMobileGuac\VaultV1` (`REG_BINARY`) | **CNG AES-256-GCM** (per-save random 256-bit key) wrapped by **Windows DPAPI** (Current User scope + app entropy) | Run in PowerShell / Command Prompt:<br>`reg delete HKCU\Software\OpenMobileGuac /f` |
| **macOS** (`Universal`) | **Encryption Key:** macOS Keychain item `com.openmobileguac.desktop.vault` (account `master-kek`)<br>**Encrypted Vault:** `~/Library/Preferences/com.openmobileguac.desktop.plist` (`OMGVaultV1`) | **HKDF-SHA256** separated **AES-256-CBC + HMAC-SHA256** (Encrypt-then-MAC) under a single 32-byte Keychain Master KEK | Run in Terminal:<br>`defaults delete com.openmobileguac.desktop`<br>Then delete `com.openmobileguac.desktop.vault` in **Keychain Access** |

- **What is protected inside the encrypted vault:** Saved server profiles, passwords, remembered Guacamole `required` connection passcodes, preferences, and SHA-256 TLS certificate pins (`tlsPins`).
- **Moving the app on the same computer:** You can move `OMG-Desktop.exe` or `OMG-Desktop.app` to any folder on the same machine and your saved servers/credentials stay intact with zero leftover files in `Downloads` or `Desktop`.
- **Copying the app to another computer:** Because secrets stay bound to your local OS user account (never embedded inside the binary), copying the `.exe` or `.app` to another PC or USB stick starts clean and never leaks your saved passwords.
- **Other users on the same computer:** Vault keys are bound to your signed-in OS user account; other Windows or macOS user accounts on the same machine cannot decrypt your saved data.
- **Automatic legacy cleanup:** If an older preview left an `omg-desktop.json` (or macOS `.master.key`) on disk, launching the current version automatically migrates it into the encrypted OS vault, verifies decryption, and then overwrites with zeros and deletes the old file.

## Protocol, Clipboard & Process Hardening

- **No silent protocol downgrades:** Bare hostnames probe `https://` only (unencrypted `http://` fallback requires explicit user confirmation), and Direct VNC refuses silent downgrade to `None (1)` whenever a password is configured.
- **Token revocation & memory hygiene:** Revokes active Guacamole auth tokens (`DELETE /api/tokens/<token>`) on sign-out and exit, and zeroes secrets in memory via `SecureString` / `secureWipe`.
- **Password-manager clipboard filtering:** Skips concealed/transient clipboard entries (Windows `ExcludeClipboardContentFromMonitorProcessing` / `Clipboard Viewer Ignore`; macOS `org.nspasteboard.ConcealedType` / `TransientType` / `AutoGeneratedType`), and marks remote-to-local Windows pastes to exclude Windows Clipboard History and Cloud Clipboard.
- **Windows binary & process hardening:** `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`, `SetDllDirectoryW(L"")`, DEP, High-Entropy ASLR (`/DYNAMICBASE /HIGHENTROPYVA`), `/NXCOMPAT`, Control Flow Guard (`/GUARD:CF`), `/CETCOMPAT` (x64), strict handle checks, `NoRemoteImages`, and extension-point disable.
- **macOS process & transport hardening:** Disables core dumps (`RLIMIT_CORE=0`), compiles with `-fstack-protector-strong -D_FORTIFY_SOURCE=2`, and blocks HTTP redirects (`willPerformHTTPRedirection` returns `nil`, matching Windows `WINHTTP_OPTION_REDIRECT_POLICY_NEVER`) so credentials and `Guacamole-Token` headers never leak cross-host.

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
