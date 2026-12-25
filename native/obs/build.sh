#!/bin/sh
# Compila el complemento desde cualquier sistema.
# Uso: ZIG=<zig 0.17> OBS_SRC=<código de obs-studio 33.0.3> sh native/obs/build.sh
set -e
cd "$(dirname "$0")/../.."
mkdir -p vendor/obs/ryvo-preview
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo '#pragma once' > "$work/obsconfig.h"
"$ZIG" dlltool -m i386:x86-64 -d native/obs/obs.def -l "$work/obs.lib"
"$ZIG" c++ -target x86_64-windows-gnu -std=c++20 -O2 -s -shared \
  -I "$work" -I "$OBS_SRC/libobs" native/obs/preview.cpp "$work/obs.lib" \
  -o vendor/obs/ryvo-preview/ryvo-preview.dll
rm -f vendor/obs/ryvo-preview/*.lib vendor/obs/ryvo-preview/*.pdb
