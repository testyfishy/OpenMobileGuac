# OpenMobileGuac

**A fast, free, open-source remote desktop client for [Apache Guacamole](https://guacamole.apache.org/) and Direct Native VNC across iOS, iPadOS, Android, Windows, and macOS.**

Built to feel native on phones, foldables, and tablets — with razor-sharp GPU text rendering, keyboard-free on-device voice dictation, zero-latency LAN VNC, and strict local-first privacy.

[![Latest Release](https://img.shields.io/github/v/release/testyfishy/OpenMobileGuac?label=Release&color=2563eb)](https://github.com/testyfishy/OpenMobileGuac/releases/latest)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/License-GPL--3.0--or--later-16a34a.svg)](LICENSE)
[![Platforms](https://img.shields.io/badge/Platforms-iOS%2017%2B%20%7C%20iPadOS%2017%2B%20%7C%20Android%208%2B%20%7C%20Windows%20%7C%20macOS-0f172a.svg)](#get-openmobileguac)

[Download Windows & macOS Portable](https://github.com/testyfishy/OpenMobileGuac/releases/latest) · [Download Android APK](https://github.com/testyfishy/OpenMobileGuac/releases/latest) · [TestFlight / iOS](#get-openmobileguac) · [Documentation](#documentation) · [Changelog](CHANGELOG.md) · [Privacy Policy](PRIVACY.md)

---

## Why OpenMobileGuac?

- **Guacamole & Direct VNC Speed Engine** — Connect to any Apache Guacamole server (VNC, RDP, SSH, Telnet, Kubernetes) or go straight to LAN VNC hosts (`vnc://` / `ws://`) with native Bonjour/mDNS discovery, Wake-on-LAN, `VeNCrypt` TLS and macOS Screen Sharing (`ARD`) auth, off-main-thread decoding and GPU painting, and a one-tap **Speed / Quality** mode.
- **Razor-Sharp Text on High-DPI Mobile Screens** — Native-resolution WebGL Catmull-Rom bicubic resampling + AMD FidelityFX CAS text sharpening (`Off | Subtle | Crisp`) for both Guacamole and Direct VNC, paired with seamless lossless text settle on Direct VNC and an optional **Live Latency & FPS HUD**.
- **Keyboard-Free On-Device Voice Dictation** — Speak full paragraphs directly into your remote computer without raising the half-screen iOS or Android keyboard. Uses Apple / Android on-device speech recognition out of the box, plus opt-in **NVIDIA Parakeet TDT v3 CoreML** on iOS (powered by [`FluidInference/FluidAudio`](https://github.com/FluidInference/FluidAudio), inspired by and tracking [`kitlangton/Hex`](https://github.com/kitlangton/Hex)) with ~450 ms real-time rolling transcription, **Gray → Orange → Green** live transcript stages, Hybrid direct-type / Smart Paste delivery, and Hex-style filler removal & custom word remappings. Zero audio leaves your device.
- **Built for Every Mobile Form Factor** — Hardware-tailored layouts for **iPhone Duo** (dedicated `#000000` AMOLED right rail, unfolded Servers shell rail, outer cover trackpad), **iPad 11" & 13"** (multi-window aware, floating keyboard support, multi-row bottom key deck with Magic Keyboard `Cmd → Ctrl` auto-remap), **Phones**, and **Android**.
- **Privacy & Security First** — Strict TLS certificate pinning with Trust-on-First-Use (TOFU) SHA-256 fingerprint verification, Face ID / biometric app lock, zero-sidecar OS-backed encrypted secret storage (iOS Keychain, Android Keystore, Windows `HKCU` DPAPI + AES-256-GCM vault, macOS Keychain Master KEK + Encrypt-then-MAC vault), no silent `https://`→`http://` or VNC `None` downgrades, password-manager clipboard filtering, redacted Diagnostics Log, zero accounts or telemetry, iCloud backup exclusion for offline AI weights, and encrypted passphrase backups.
- **Try It Offline Immediately** — Includes a built-in **Demo server** running 100% on-device (simulated desktop, text editor, input tester, and zoom target) so you can explore every gesture, key deck, and rendering mode before connecting to a host.

---

## Get OpenMobileGuac

| Platform | Distribution | Requirements | Build Provenance |
| --- | --- | --- | --- |
| **Windows Desktop (ARM64 / x64 / x86)** | Single-file portable C++20 `.exe` (`win-arm64.exe`, `win-x64.exe`, `win-x86.exe`) on [GitHub Releases](https://github.com/testyfishy/OpenMobileGuac/releases/latest) — zero install, zero DLLs, zero-sidecar DPAPI+AES-GCM vault, Guacamole `required` prompts & Diagnostics Log ([omg-desktop/README.md](omg-desktop/README.md)) | Windows 10/11 (ARM64, x64, or x86) | [`.github/workflows/omg-desktop.yml`](.github/workflows/omg-desktop.yml) & [`release.yml`](.github/workflows/release.yml) |
| **macOS Desktop (Universal)** | Portable Universal `OMG-Desktop.app` (`macos-universal.zip`, native Apple Silicon + Intel, Metal CAS, Keychain Master KEK vault, Guacamole `required` prompts & Diagnostics Log) on [GitHub Releases](https://github.com/testyfishy/OpenMobileGuac/releases/latest) ([omg-desktop/README.md](omg-desktop/README.md)) | macOS 13+ (Apple Silicon & Intel) | [`.github/workflows/omg-desktop.yml`](.github/workflows/omg-desktop.yml) & [`release.yml`](.github/workflows/release.yml) |
| **Android** | Signed release APK (`OpenMobileGuac-*.apk`) on [GitHub Releases](https://github.com/testyfishy/OpenMobileGuac/releases/latest), plus rolling debug APKs on [`nightly`](https://github.com/testyfishy/OpenMobileGuac/releases/tag/nightly) | Android 8.0+ (API 26) | [`.github/workflows/release.yml`](.github/workflows/release.yml) & [`android.yml`](.github/workflows/android.yml) |
| **iOS & iPadOS** | **TestFlight** (App Store listing in preparation), or build & sign from source ([docs/BUILDING.md](docs/BUILDING.md)) | iOS / iPadOS 17.0+ | [`.github/workflows/ios.yml`](.github/workflows/ios.yml) (each build number maps to a public CI run & commit) |
| **Desktop Browser (Dev / Demo)** | Run locally with Vite to try the Demo server or proxy a Guacamole host | Node.js 22+ | Local source |

### Quick Start (Local Dev)

```sh
cd app
npm ci
npm run dev      # Starts Vite dev server — Demo server works with zero config
npm run check    # Typecheck, ESLint, Prettier, Vitest unit suite, and production build
```

To proxy a live Guacamole server from the local dev server or build signed iOS / Android binaries yourself, see [docs/BUILDING.md](docs/BUILDING.md).

---

## Where Your Encrypted Data Lives

OpenMobileGuac is strictly local-first with zero cloud accounts or telemetry. Saved server profiles, credentials, remembered VNC/RDP/SSH passcodes, and pinned TLS certificates stay on your device inside each operating system's per-user protected storage — **never embedded inside the desktop `.exe` / `.app` binary and never dropped as stray plaintext files beside it**:

| Platform | Per-User Protected Storage Location | Encryption & Keys | How to Wipe / Reset |
| --- | --- | --- | --- |
| **Windows Desktop** | Per-user Registry: `HKEY_CURRENT_USER\Software\OpenMobileGuac\VaultV1` | **CNG AES-256-GCM** encrypted vault with key wrapped by **Windows DPAPI** (Current User + app entropy) | `reg delete HKCU\Software\OpenMobileGuac /f` |
| **macOS Desktop** | **Key:** macOS Keychain (`com.openmobileguac.desktop.vault`)<br>**Vault:** `~/Library/Preferences/com.openmobileguac.desktop.plist` (`OMGVaultV1`) | **HKDF-SHA256** separated **AES-256-CBC + HMAC-SHA256** under a 32-byte Keychain Master KEK | `defaults delete com.openmobileguac.desktop` + delete Keychain item |
| **iOS & iPadOS** | App sandbox + **iOS Keychain** (`ThisDeviceOnly`) | Hardware-backed Secure Enclave / Keychain per-device protection | Uninstall app or reset in Settings |
| **Android** | App private storage + **Android Keystore** | Hardware-backed Keystore / EncryptedSharedPreferences | Uninstall app or Clear Storage in Android Settings |

> Because desktop vaults are bound to your local Windows/macOS user account rather than written inside the executable, moving `OMG-Desktop.exe` or `OMG-Desktop.app` to another folder on the same machine keeps your settings, while copying the binary to another computer starts clean without carrying your saved passwords. See [omg-desktop/README.md](omg-desktop/README.md#where-your-saved-data-lives-zero-sidecar-files) for full details.

---

## Documentation

All architecture details, protocol notes, security audits, checklists, and maintainer guides live under `docs/`:

| Topic | Guide |
| --- | --- |
| **Desktop Clients (Windows ARM64/x64/x86 & macOS Universal)** | [omg-desktop/README.md](omg-desktop/README.md) — Zero-install portable Direct3D 11 / Metal CAS + Guacamole & Direct VNC desktop clients, controls, and build instructions |
| **On-Device Voice Dictation & Hex / FluidAudio Sync** | [docs/dictation.md](docs/dictation.md) — iOS Apple + Parakeet TDT v3 CoreML (~450 ms LocalAgreement-2), Android offline speech, `ClauseCommitter`, `HexTextCleaner`, and upstream upgrade checklist |
| **Features & Guacamole Parity** | [docs/FEATURES.md](docs/FEATURES.md) & [docs/GUACAMOLE-PARITY.md](docs/GUACAMOLE-PARITY.md) — Full feature matrix, test coverage status, and Guacamole 1.6.0 web-client comparison |
| **Building & Local Development** | [docs/BUILDING.md](docs/BUILDING.md) — Toolchain minimums, local iOS / Android signing, and dev-server Guacamole proxying |
| **Releases & CI** | [docs/release.md](docs/release.md) — GitHub Actions pipelines, nightly APKs, signing, and TestFlight automation |
| **TLS Pinning & Single Sign-On** | [docs/tls.md](docs/tls.md) & [docs/sso.md](docs/sso.md) — Self-signed / private-CA TOFU pinning and SAML / OpenID / CAS / Duo authentication |
| **Security & Privacy Audit** | [docs/AUDIT.md](docs/AUDIT.md) — Feature, security, storage, and zero-telemetry network audit |
| **Architecture & Protocol Notes** | [docs/SPEC.md](docs/SPEC.md), [docs/PLAN.md](docs/PLAN.md), & [docs/protocol-notes.md](docs/protocol-notes.md) — Specification, roadmap, and Guacamole / RFB internals |
| **On-Device Test Checklists** | [docs/checklists/README.md](docs/checklists/README.md) — Structured hardware verification order (`phase0`, `session-device`, `app-device`) |
| **Localization & Store Assets** | [docs/TRANSLATING.md](docs/TRANSLATING.md) & [docs/store/README.md](docs/store/README.md) — Adding UI languages and App Store / Play Store listing materials |
| **Policies & History** | [PRIVACY.md](PRIVACY.md), [SECURITY.md](SECURITY.md), [CHANGELOG.md](CHANGELOG.md), & [CONTRIBUTING.md](CONTRIBUTING.md) |

---

## Project Status & Feedback

- **Tested daily on iOS** via TestFlight against live Guacamole and Direct VNC hosts, backed by automated unit tests and production builds on every push (`npm run check`).
- **Android APKs** are built and signed in CI; systematic on-device checklist verification (especially Android, RDP, SSH, and file transfer) is still in progress — see [docs/FEATURES.md](docs/FEATURES.md) and [docs/checklists/README.md](docs/checklists/README.md).
- **Issues welcome:** Report bugs, device test results, or feature ideas via [GitHub Issues](https://github.com/testyfishy/OpenMobileGuac/issues). External pull requests are not accepted (see [CONTRIBUTING.md](CONTRIBUTING.md)).

---

## Credits & License

- **Apache Guacamole:** Built on the official [`guacamole-common-js`](app/src/vendor/guacamole-common-js) (1.6.0, Apache-2.0). OpenMobileGuac is an independent, unofficial project and is not affiliated with, endorsed by, or sponsored by the Apache Software Foundation. "Apache", "Apache Guacamole", and "Guacamole" are trademarks of the Apache Software Foundation.
- **On-Device Parakeet Dictation:** Powered on iOS by [`FluidInference/FluidAudio`](https://github.com/FluidInference/FluidAudio) (CoreML Neural Engine runtime for NVIDIA Parakeet TDT v3), inspired by and tracking [`kitlangton/Hex`](https://github.com/kitlangton/Hex) for clip preparation, filler removal, and custom word-remapping workflows.
- **License:** Free and open source under the [GNU General Public License v3.0 or later](LICENSE) (`GPL-3.0-or-later`), with an [additional permission for app stores](LICENSE-APP-STORE-EXCEPTION). Full third-party attributions are in [NOTICE](NOTICE). Earlier commits of this repository were published under Apache-2.0 and remain available under it.
