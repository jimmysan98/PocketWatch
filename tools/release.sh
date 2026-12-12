#!/bin/bash
# Builds PocketWatch firmware and packs it into docs/firmware/firmware.js for local/GitHub Pages flashing.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

if ! command -v idf.py >/dev/null 2>&1; then
    if [[ -n "${IDF_PATH:-}" && -f "$IDF_PATH/export.sh" ]]; then
        # shellcheck disable=SC1090
        source "$IDF_PATH/export.sh"
    elif [[ -f "$HOME/esp/esp-idf/export.sh" ]]; then
        source "$HOME/esp/esp-idf/export.sh"
    else
        echo "ESP-IDF not found. Activate its environment or set IDF_PATH." >&2
        exit 1
    fi
fi

if ! command -v idf.py >/dev/null 2>&1; then
    echo "idf.py is unavailable. Activate the ESP-IDF environment first." >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 is required to package the web flasher." >&2
    exit 1
fi

sdkconfig="firmware/sdkconfig"
if [[ ! -f "$sdkconfig" ]] || ! grep -q '^CONFIG_IDF_TARGET="esp32s3"$' "$sdkconfig"; then
    idf.py -C firmware set-target esp32s3
fi

idf.py -C firmware build
python3 tools/pack_web.py firmware/build
