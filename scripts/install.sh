#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="user"
ICONS_ONLY=0
FORCE_OMARCHY="${KIMV_FORCE_OMARCHY:-auto}"

usage() {
  cat <<'EOF'
Usage: scripts/install.sh [--user | --system] [--icons-only]

Options:
  --user        Install binary/desktop into ~/.local (default)
  --system      Install binary/desktop/config into /usr/local and /etc/kimv (uses sudo)
  --icons-only  Install only the application icons (auto-detects Omarchy vs standard OS)
EOF
}

while (( $# > 0 )); do
  case "$1" in
    --user) MODE="user" ;;
    --system) MODE="system" ;;
    --icons-only) ICONS_ONLY=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
  shift
done

is_omarchy() {
  if [[ "$FORCE_OMARCHY" == "1" ]]; then
    return 0
  fi
  if [[ "$FORCE_OMARCHY" == "0" ]]; then
    return 1
  fi
  if [[ -r /etc/os-release ]] && grep -qE '^ID="?omarchy"?$' /etc/os-release; then
    return 0
  fi
  command -v omarchy-theme-set-icons >/dev/null 2>&1 && [[ -d /usr/share/omarchy/icons ]]
}

install_icons() {
  local xdg_config="${XDG_CONFIG_HOME:-$HOME/.config}"
  local xdg_data="${XDG_DATA_HOME:-$HOME/.local/share}"
  local user_icon_link="$xdg_data/icons/hicolor/scalable/apps/kimv.svg"

  if is_omarchy; then
    local omarchy_icons="$xdg_config/omarchy/icons"
    install -Dm644 "$ROOT_DIR/assets/omarchy/icons/papercraft/kimv.svg.tpl" \
      "$omarchy_icons/papercraft/kimv.svg.tpl"
    install -Dm644 "$ROOT_DIR/assets/omarchy/icons/arcade/kimv.svg.tpl" \
      "$omarchy_icons/arcade/kimv.svg.tpl"
    install -Dm644 "$ROOT_DIR/assets/kimv.svg" \
      "$omarchy_icons/original/kimv.svg"

    if [[ "$MODE" == "system" ]]; then
      sudo install -Dm644 "$ROOT_DIR/assets/kimv.svg" \
        /usr/local/share/icons/hicolor/scalable/apps/kimv.svg
    fi

    if [[ -f "$user_icon_link" && ! -L "$user_icon_link" ]]; then
      rm -f "$user_icon_link"
    fi

    if command -v omarchy-theme-set-icons >/dev/null 2>&1; then
      omarchy-theme-set-icons
    fi
  else
    if [[ "$MODE" == "system" ]]; then
      sudo install -Dm644 "$ROOT_DIR/assets/kimv.svg" \
        /usr/local/share/icons/hicolor/scalable/apps/kimv.svg
    else
      install -Dm644 "$ROOT_DIR/assets/kimv.svg" "$user_icon_link"
    fi
  fi
}

if (( ICONS_ONLY == 0 )); then
  BIN="$ROOT_DIR/target/release/kimv"
  if [[ ! -x "$BIN" ]]; then
    echo "Release binary not found at $BIN. Build it first with: blood build kimv.main -o target/release/kimv" >&2
    exit 1
  fi

  if [[ "$MODE" == "system" ]]; then
    sudo install -Dm755 "$BIN" /usr/local/bin/kimv
    sudo install -Dm644 "$ROOT_DIR/assets/kimv.desktop" /usr/local/share/applications/kimv.desktop
    sudo install -Dm644 "$ROOT_DIR/assets/config.toml" /etc/kimv/config.toml
    sudo install -Dm644 "$ROOT_DIR/LICENSE" /usr/local/share/licenses/kimv/LICENSE
  else
    local_bin="$HOME/.local/bin"
    local_apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
    install -Dm755 "$BIN" "$local_bin/kimv"
    install -Dm644 "$ROOT_DIR/assets/kimv.desktop" "$local_apps/kimv.desktop"
  fi
fi

install_icons

if command -v update-desktop-database >/dev/null 2>&1; then
  if [[ "$MODE" == "system" ]]; then
    sudo update-desktop-database /usr/local/share/applications 2>/dev/null || true
  else
    update-desktop-database "${XDG_DATA_HOME:-$HOME/.local/share}/applications" 2>/dev/null || true
  fi
fi
