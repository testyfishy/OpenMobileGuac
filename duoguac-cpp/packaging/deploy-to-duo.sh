#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BIN_PATH="${REPO_DIR}/build-arm64/duoguac"
DESKTOP_PATH="${SCRIPT_DIR}/duoguac.desktop"
KWIN_SCRIPT_PATH="${SCRIPT_DIR}/install-kwin-rules.sh"

TARGET="duo@duo"
INSTALL_KWIN=0

for arg in "$@"; do
  case "${arg}" in
    --kwin-rules)
      INSTALL_KWIN=1
      ;;
    -h|--help)
      echo "Usage: $0 [user@host] [--kwin-rules]"
      exit 0
      ;;
    *)
      TARGET="${arg}"
      ;;
  esac
done

if [[ ! -x "${BIN_PATH}" && ! -f "${BIN_PATH}" ]]; then
  echo "Error: ARM64 binary not found at ${BIN_PATH}. Run ./duoguac-cpp/packaging/cross-build-arm64.sh first." >&2
  exit 1
fi

scp -o BatchMode=yes "${BIN_PATH}" "${TARGET}:/tmp/duoguac.new"
scp -o BatchMode=yes "${DESKTOP_PATH}" "${TARGET}:/tmp/duoguac.desktop.new"
ssh -o BatchMode=yes "${TARGET}" '
  set -euo pipefail
  mkdir -p "$HOME/.local/bin" "$HOME/.local/share/applications"
  install -m 0755 /tmp/duoguac.new "$HOME/.local/bin/duoguac"
  sed "s|^Exec=.*|Exec=$HOME/.local/bin/duoguac|" /tmp/duoguac.desktop.new > "$HOME/.local/share/applications/duoguac.desktop"
  chmod 0644 "$HOME/.local/share/applications/duoguac.desktop"
  rm -f /tmp/duoguac.new /tmp/duoguac.desktop.new
  if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$HOME/.local/share/applications" >/dev/null 2>&1 || true
  fi
  if command -v kbuildsycoca6 >/dev/null 2>&1; then
    env LANG=C.UTF-8 DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$(id -u)/bus" kbuildsycoca6 >/dev/null 2>&1 || true
  fi
'

if [[ "${INSTALL_KWIN}" == "1" ]]; then
  scp -o BatchMode=yes "${KWIN_SCRIPT_PATH}" "${TARGET}:/tmp/install-kwin-rules.sh"
  ssh -o BatchMode=yes "${TARGET}" 'LANG=C.UTF-8 bash /tmp/install-kwin-rules.sh && rm -f /tmp/install-kwin-rules.sh'
fi

echo "Deployed ARM64 duoguac to ${TARGET} (~/.local/bin/duoguac)."
