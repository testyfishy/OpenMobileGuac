#!/usr/bin/env bash
set -euo pipefail

# Installs idempotent KDE Plasma 6 KWin window rules so DuoGuac's top display
# window stays borderless/fullscreen on screen 0 and the bottom control deck
# stays maximized (keeping Plasma's bottom taskbar visible for duo-osk) on screen 1.

KWRITE="${KWRITE_BIN:-$(command -v kwriteconfig6 || command -v kwriteconfig5 || true)}"
if [[ -z "${KWRITE}" ]]; then
  echo "Error: neither kwriteconfig6 nor kwriteconfig5 was found on PATH." >&2
  exit 1
fi
KREAD="${KREAD_BIN:-$(command -v kreadconfig6 || command -v kreadconfig5 || true)}"

RULES_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/kwinrulesrc"
TOP_RULE_ID="duo-guac-display"
BOTTOM_RULE_ID="duo-guac-controls"

write_top_rule() {
  local rule_id="$1"
  local description="$2"
  local title="$3"
  local screen_idx="$4"

  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key Description "${description}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclass "duoguac"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclasscomplete false
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclassmatch 1
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key title "${title}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key titlematch 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key types 1
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key typesrule --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key screen "${screen_idx}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key screenrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key fullscreen true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key fullscreenrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizehoriz --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizehorizrule --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizevert --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizevertrule --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key noborder true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key noborderrule 2
}

write_bottom_rule() {
  local rule_id="$1"
  local description="$2"
  local title="$3"
  local screen_idx="$4"

  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key Description "${description}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclass "duoguac"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclasscomplete false
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key wmclassmatch 1
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key title "${title}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key titlematch 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key types 1
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key typesrule --delete || true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key screen "${screen_idx}"
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key screenrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key fullscreen false
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key fullscreenrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizehoriz true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizehorizrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizevert true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key maximizevertrule 2
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key noborder true
  "${KWRITE}" --file "${RULES_FILE}" --group "${rule_id}" --key noborderrule 2
}

write_top_rule "${TOP_RULE_ID}" "DuoGuac Top Remote Display" "DuoGuac Display" 0
write_bottom_rule "${BOTTOM_RULE_ID}" "DuoGuac Bottom Control Deck" "DuoGuac Controls" 1

EXISTING_RULES=""
if [[ -n "${KREAD}" ]]; then
  EXISTING_RULES="$("${KREAD}" --file "${RULES_FILE}" --group General --key rules --default "")"
elif [[ -f "${RULES_FILE}" ]]; then
  EXISTING_RULES="$(awk -F= '/^\[General\]/{g=1;next} /^\[/{g=0} g && $1=="rules"{print $2; exit}' "${RULES_FILE}")"
fi

declare -a MERGED_RULES=()
IFS=',' read -ra RAW_ITEMS <<< "${EXISTING_RULES}"
for item in "${RAW_ITEMS[@]}"; do
  item="${item#"${item%%[![:space:]]*}"}"
  item="${item%"${item##*[![:space:]]}"}"
  if [[ -n "${item}" ]]; then
    MERGED_RULES+=("${item}")
  fi
done

append_if_missing() {
  local target="$1"
  local existing
  for existing in "${MERGED_RULES[@]:-}"; do
    if [[ "${existing}" == "${target}" ]]; then
      return
    fi
  done
  MERGED_RULES+=("${target}")
}

append_if_missing "${TOP_RULE_ID}"
append_if_missing "${BOTTOM_RULE_ID}"

JOINED_RULES="$(IFS=','; echo "${MERGED_RULES[*]}")"
RULE_COUNT="${#MERGED_RULES[@]}"

"${KWRITE}" --file "${RULES_FILE}" --group General --key rules "${JOINED_RULES}"
"${KWRITE}" --file "${RULES_FILE}" --group General --key count "${RULE_COUNT}"

QDBUS="${QDBUS_BIN:-$(command -v qdbus6 || command -v qdbus || true)}"
if [[ -n "${QDBUS}" ]]; then
  "${QDBUS}" org.kde.KWin /KWin reconfigure || true
fi

echo "Installed KWin dual-screen rules (${TOP_RULE_ID}, ${BOTTOM_RULE_ID}) into ${RULES_FILE}."
