#!/bin/sh
# Builds the host preview of pc-bootlog's animation mode (host_preview.cpp, with the same model, drawing and
# frame decoder as the device) and starts it in an X11 window. Needs g++, libX11, libpng and zlib headers.
# Not part of the Android build.
#
#   bootlog/host_preview.sh [--size 1920x1080] [--lang pt|en] [--no-progress] [--loop]
#
# The program and the fonts go to ~/.cache/pc-bootlog-preview, so it also runs from there later:
#   ~/.cache/pc-bootlog-preview/pc-bootlog-preview --zip FILE --font-dir ~/.cache/pc-bootlog-preview
# BUILD_ONLY=1 builds without starting it; ZIP=file plays another boot animation.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${OUT_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/pc-bootlog-preview}
zip=${ZIP:-$here/../bootanimation/bootanimation.zip}
mkdir -p "$out"
cp "$here/font/font-12x22.png" "$here/font/font-17x32.png" "$out/"
g++ -std=c++20 -O2 -Wall -Wextra -pthread -I"$here" -o "$out/pc-bootlog-preview" "$here/host_preview.cpp" "$here/bootanim_player.cpp" "$here/bootanim_model.cpp" "$here/bootlog_model.cpp" "$here/bootlog_render.cpp" $(pkg-config --cflags --libs x11 libpng zlib)
[ -n "$BUILD_ONLY" ] && exit 0
exec "$out/pc-bootlog-preview" --zip "$zip" --font-dir "$out" "$@"
