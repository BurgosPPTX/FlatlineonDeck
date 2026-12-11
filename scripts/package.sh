#!/usr/bin/env bash
# Compila el frontend y genera release/FlatlineonDeck-vX.Y.Z.zip (para "Install Plugin from ZIP").
# La capa (bin/libflatline_layer.so) se compila aparte con layer/build.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
pnpm install
pnpm run build
version=$(python3 -c 'import json; print(json.load(open("package.json"))["version"])')
rm -rf out && mkdir -p out/FlatlineonDeck/dist out/FlatlineonDeck/bin release
cp plugin.json package.json main.py README.md LICENSE out/FlatlineonDeck/
cp dist/index.js out/FlatlineonDeck/dist/
cp bin/libflatline_layer.so bin/libflatline_layer32.so out/FlatlineonDeck/bin/
rm -f "release/FlatlineonDeck-v$version.zip"
(cd out && zip -r "../release/FlatlineonDeck-v$version.zip" FlatlineonDeck)
echo "Listo: release/FlatlineonDeck-v$version.zip"
