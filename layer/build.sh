#!/usr/bin/env bash
# Compila la capa para Linux (glibc >= 2.17) con Zig, desde Windows o Linux, en dos versiones:
#   ../bin/libflatline_layer.so    x86_64 (juegos de 64 bits)
#   ../bin/libflatline_layer32.so  x86    (juegos de 32 bits: nativos antiguos y DX9 de 32 bits en Proton)
# Uso: ./build.sh [ruta a zig]
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${1:-zig}"
HEADERS=third_party/extract/Vulkan-Headers-main/include
mkdir -p ../bin
build() {  # $1 = target de zig, $2 = salida
  "$ZIG" c++ -target "$1" -shared -fPIC -O2 -std=c++17 \
    -fvisibility=hidden -fno-exceptions -fno-rtti \
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    -s -Wl,--version-script=exports.map -Wl,-Bsymbolic \
    -I "$HEADERS" -o "$2" flatline_layer.cpp
  echo "Listo: ${2#../}"
}
build x86_64-linux-gnu.2.17 ../bin/libflatline_layer.so
build x86-linux-gnu.2.17 ../bin/libflatline_layer32.so
