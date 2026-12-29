#!/bin/bash
# user-specific installation (no sudo required)
set -euo pipefail

BUILD_DIR="build"
PATH_USER_BIN="$HOME/.local/bin/ardonium-player"

cd "$(dirname "$0")"

meson setup --wipe $BUILD_DIR
ninja -C $BUILD_DIR

mkdir -p "$HOME/.local/bin"
install -m 755 $BUILD_DIR/ardonium-player "$PATH_USER_BIN"
echo "Installed ardonium-player to $HOME/.local/bin/ardonium-player"
