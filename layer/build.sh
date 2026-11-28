#!/usr/bin/env bash
# Compila la capa para Linux x86_64 (glibc >= 2.17) con Zig, desde Windows o Linux.
# Uso: ./build.sh [ruta a zig]   ->  ../bin/libflatline_layer.so
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${1:-zig}"
HEADERS=third_party/extract/Vulkan-Headers-main/include
mkdir -p ../bin
"$ZIG" c++ -target x86_64-linux-gnu.2.17 -shared -fPIC -O2 -std=c++17 \
  -fvisibility=hidden -fno-exceptions -fno-rtti \
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  -s -Wl,--version-script=exports.map -Wl,-Bsymbolic \
  -I "$HEADERS" -o ../bin/libflatline_layer.so flatline_layer.cpp
echo "Listo: bin/libflatline_layer.so"
