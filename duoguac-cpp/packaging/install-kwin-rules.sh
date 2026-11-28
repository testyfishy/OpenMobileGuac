#!/usr/bin/env bash
set -euo pipefail

# Installs KDE KWin window rules so DuoGuac's top display window stays
# borderless/fullscreen on screen 0 and the bottom control deck stays on screen 1.

KWRITE="${KWRITE_BIN:-$(command -v kwriteconfig6 || command -v kwriteconfig5 || true)}"
if [[ -z "${KWRITE}" ]]; then
  echo "Error: neither kwriteconfig6 nor kwriteconfig5 was found on PATH." >&2
  exit 1
fi

RULES_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/kwinrulesrc"
EXISTING_COUNT="$("${KWRITE}" --file "${RULES_FILE}" --group General --key count --default 0)"
NEXT_TOP=$((EXISTING_COUNT + 1))
NEXT_BOTTOM=$((EXISTING_COUNT + 2))

"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key Description "DuoGuac Top Remote Display"
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key title "DuoGuac Display"
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key titlematch 1
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key screen 0
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key screenrule 2
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key fullscreen true
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key fullscreenrule 2
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key noborder true
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_TOP}" --key noborderrule 2

"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key Description "DuoGuac Bottom Control Deck"
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key title "DuoGuac Controls"
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key titlematch 1
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key screen 1
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key screenrule 2
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key fullscreen true
"${KWRITE}" --file "${RULES_FILE}" --group "${NEXT_BOTTOM}" --key fullscreenrule 2

"${KWRITE}" --file "${RULES_FILE}" --group General --key count "${NEXT_BOTTOM}"

QDBUS="${QDBUS_BIN:-$(command -v qdbus6 || command -v qdbus || true)}"
if [[ -n "${QDBUS}" ]]; then
  "${QDBUS}" org.kde.KWin /KWin reconfigure || true
fi

echo "Installed KWin dual-screen rules into ${RULES_FILE}."
