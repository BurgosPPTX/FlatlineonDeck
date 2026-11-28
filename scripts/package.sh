#!/usr/bin/env bash
# Compila el frontend y genera FlatlineonDeck.zip listo para "Install plugin from ZIP".
set -euo pipefail
cd "$(dirname "$0")/.."
pnpm install
pnpm run build
rm -rf out && mkdir -p out/FlatlineonDeck/dist
cp plugin.json package.json main.py README.md LICENSE out/FlatlineonDeck/
cp dist/index.js out/FlatlineonDeck/dist/
mkdir -p out/FlatlineonDeck/bin
cp bin/libflatline_layer.so out/FlatlineonDeck/bin/
(cd out && zip -r ../FlatlineonDeck.zip FlatlineonDeck)
echo "Listo: FlatlineonDeck.zip"
