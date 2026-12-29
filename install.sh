#!/bin/bash
# system-wide installation (all users), requires sudo authentication
set -euo pipefail

BUILD_DIR="build"
PATH_SYS_BIN="/usr/local/bin/ardonium-player"

cd "$(dirname "$0")"

meson setup --wipe $BUILD_DIR
ninja -C $BUILD_DIR

sudo install -m 755 $BUILD_DIR/ardonium-player $PATH_SYS_BIN
echo "Installed ardonium-player to /usr/local/bin/ardonium-player"
