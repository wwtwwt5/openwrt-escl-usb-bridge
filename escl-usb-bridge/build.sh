#!/bin/sh
# Cross-compile escl-usb-bridge for the router (musl, fully static; aarch64 by default)
# and assemble the files install.sh expects into build/pkg/.
set -e
cd "$(dirname "$0")"
# zig 0.14 (https://ziglang.org/download/); set ZIG=/path/to/zig if it is not on PATH
ZIG=${ZIG:-zig}
# router CPU, e.g. aarch64-linux-musl (default), arm-linux-musleabihf, mipsel-linux-musl, x86_64-linux-musl
TARGET=${TARGET:-aarch64-linux-musl}

mkdir -p build/pkg
"$ZIG" cc -target "$TARGET" -static -O2 -s -pthread \
    -Wall -Wextra -Wno-unused-parameter \
    -o build/pkg/escl-usb-bridge src/escl-usb-bridge.c

cp files/escl-usb-bridge.init files/escl-usb-bridge.config files/www/index.html \
   install.sh uninstall.sh build/pkg/
ls -l build/pkg
