# Store listing text (drafts)

Drafts to paste into App Store Connect and the Play Console. Character counts were checked
when written; re-check after editing. Store limits named here are the ones the stores showed
at the time of writing and may change.

Naming: "Guacamole" and "Apache Guacamole" are trademarks of the Apache Software Foundation.
The text below uses them only to say what the app works with, and always says the app is
unofficial. Do not use "Guacamole" as the first word of the app name or in a way that
suggests the app comes from the Apache project.

## App name

The app is called "OpenMobileGuac" in the project. Check that the name is free in both
stores before relying on it (see the checklist in [README.md](README.md)).

## Subtitle (App Store, max 30 characters)

Three options. Pick one.

| Option | Characters |
|---|---|
| Client for Apache Guacamole | 27 |
| Touch remote desktop client | 27 |
| Remote desktop, self-hosted | 27 |

The first is the clearest about what the app needs. The other two avoid the trademark in the
subtitle; then the description must say early that a Guacamole server is required.

## Short description (Google Play, max 80 characters)

> Open-source client for your own Apache Guacamole remote desktop server

70 characters.

## Keywords (App Store, max 100 characters, comma separated)

```
remote desktop,rdp,vnc,ssh,telnet,self-hosted,homelab,remote access,open source,guacd,touch,keyboard
```

100 characters. Product names of other companies are left out on purpose. Words that are
already in the app name or subtitle do not need repeating.

## Description (both stores, max 4000 characters)

```
OpenMobileGuac is a free, open-source remote desktop client for your own Apache Guacamole server AND Direct Native VNC (RFB 3.8) hosts on your LAN or Tailscale network. It is an unofficial client: it is not made or endorsed by the Apache Software Foundation.

Connect to your self-hosted Guacamole gateway (RDP, VNC, SSH, Telnet and Kubernetes) or connect directly to VNC servers (`vnc://` / `ws://`) with zero gateway overhead. You can try every control immediately with the built-in offline Demo desktop—no server or account required.

HIGH-SPEED VNC ENGINE
- Direct Native VNC (RFB 3.8) with native TCP_NODELAY, Tight/TightJPEG, ZRLE, CopyRect, ContinuousUpdates, VeNCrypt TLS, macOS Screen Sharing (ARD), and UTF-8 ExtendedClipboard
- Off-main-thread RFB Web Worker with zero-Base64 binary streaming and OffscreenCanvas painting for fluid 120 Hz touch & trackpad responsiveness
- Dynamic mid-session TightJPEG quality adaptation, 1-tap Speed / Quality mode toggle, and an optional Live Latency & FPS Telemetry HUD
- Automatic Bonjour/mDNS LAN VNC discovery and Wake-on-LAN magic packets

TAILORED FOR iPHONE, iPHONE DUO & iPAD
- Dedicated iPhone Duo layouts: outer cover screen thumb trackpad + 2-row key deck, unfolded inner landscape edge-to-edge framing, and an AMOLED black system rail with quick toggle-to-close controls
- iPad 11" & 13" multi-layered bottom key deck, Stage Manager / Split View isolation, floating keyboard awareness, and Magic Keyboard Cmd-to-Ctrl auto-remap
- Direct touch, trackpad, or RDP multi-touch pointer modes switched with one tap
- Pinch to zoom and pan, fit to screen, fit width, or 1:1 pixel view

A KEYBOARD BUILT FOR REAL WORK
- Soft keyboard on demand, even when nothing on the remote has focus
- Editable extra-key bar & 2-row decks with Esc, Tab, Ctrl, Alt, Win, arrows, and F1–F12
- Hardware keyboard QEMU Extended Key Event scancodes + Apple Dictation support
- Switchable key sets for Windows, macOS, and Linux terminals, plus custom saved combos

CLIPBOARD, FILES & SOUND
- Two-way UTF-8 clipboard with a local session history panel
- Upload and download files through Guacamole drive or SFTP, plus RDP PDF print jobs
- Remote audio and optional RDP microphone input

PRIVATE & OPEN SOURCE
- No account, no analytics, no ads, no tracking—connects only to the servers you add
- Saved passwords and TOTP keys stay in the iOS Keychain, protected by optional Face ID / Passcode App Lock
- Self-signed HTTPS certificate pinning by SHA-256 fingerprint and passphrase-encrypted backups
- Full source code, build workflows, and privacy policy are public under GPL-3.0-or-later at github.com/testyfishy/OpenMobileGuac

Apache, Apache Guacamole and Guacamole are trademarks of the Apache Software Foundation.
```

About 2,300 characters. For Google Play, replace "Face ID or the device passcode" with
"fingerprint, face unlock or the device PIN".

Before publishing, remove any line for a feature you have not seen working on a device
(see [docs/FEATURES.md](../FEATURES.md); most rows are still "untested on device").

## What's New (v2.4.0)

```
OpenMobileGuac 2.4.0 — High-speed VNC Engine v2.4, Direct Native VNC (RFB 3.8 with TightJPEG, ZRLE, VeNCrypt TLS, macOS Screen Sharing ARD, Bonjour LAN discovery, Wake-on-LAN, off-main-thread RFB Worker & OffscreenCanvas rendering), dedicated iPhone Duo dual-display & iPad 11"/13" layouts, Live Telemetry HUD, and unified toggle-to-close menus. Free, open source, zero tracking.
```

For later versions, copy the user-facing lines of [CHANGELOG.md](../../CHANGELOG.md).

## Category

Suggested: Utilities (primary), Productivity (secondary). This is the owner's choice.

## URLs

| Field | Value |
|---|---|
| Privacy policy URL | <https://github.com/testyfishy/OpenMobileGuac/blob/main/PRIVACY.md> |
| Support URL | <https://github.com/testyfishy/OpenMobileGuac/issues> |
| Marketing URL (optional) | <https://github.com/testyfishy/OpenMobileGuac> |
| Copyright (App Store) | 2026 The OpenMobileGuac contributors |
