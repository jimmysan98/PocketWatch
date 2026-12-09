#!/bin/bash
# Builds PocketWatch firmware and packs it into docs/firmware/firmware.js for local/GitHub Pages flashing.
set -e
cd "$(dirname "$0")/.."
source ~/esp/esp-idf/export.sh >/dev/null 2>&1 || true
(cd firmware && idf.py set-target esp32s3 && idf.py build)
python3 tools/pack_web.py firmware/build
