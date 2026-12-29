#!/bin/bash
# uninstall ardonium-player
set -euo pipefail

PATH_SYS_BIN="/usr/local/bin/ardonium-player"
PATH_USER_BIN="$HOME/.local/bin/ardonium-player"

if [[ ! -f "$PATH_SYS_BIN" && ! -f "$PATH_USER_BIN" ]]; then
    echo "ardonium-player is already uninstalled, run install.sh or user-install.sh to reinstall" >&2
    exit 1
fi

if [[ -f "$PATH_SYS_BIN" ]]; then
    sudo rm "$PATH_SYS_BIN"
fi
if [[ -f "$PATH_USER_BIN" ]]; then
    rm "$PATH_USER_BIN"
fi

echo "Uninstalled ardonium-player"
