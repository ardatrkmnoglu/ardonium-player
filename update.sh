#!/bin/bash
# builds the newest version from GitHub in a temporary folder
# local changes in your own copy are intact
set -euo pipefail

PATH_SYS_BIN="/usr/local/bin/ardonium-player"
PATH_USER_BIN="$HOME/.local/bin/ardonium-player"

if [[ ! -f "$PATH_SYS_BIN" && ! -f "$PATH_USER_BIN" ]]; then
    echo "ardonium-player is not installed, run install.sh or user-install.sh first" >&2
    exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

echo "Updating ardonium-player without modifying local changes (if exist)..."
git clone --depth 1 https://github.com/ardatrkmnoglu/ardonium-player.git "$TMP_DIR"
meson setup "$TMP_DIR/build" "$TMP_DIR"
ninja -C "$TMP_DIR/build"

if [[ -f "$PATH_SYS_BIN" ]]; then
    sudo install -m 755 "$TMP_DIR/build/ardonium-player" "$PATH_SYS_BIN"
fi
if [[ -f "$PATH_USER_BIN" ]]; then
    install -m 755 "$TMP_DIR/build/ardonium-player" "$PATH_USER_BIN"
fi

echo "Successfully updated ardonium-player"
