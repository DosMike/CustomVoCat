#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "Downloading official Espressif ESP-VoCat v1.2 hardware documents to: $DIR"

curl -fL "https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf" \
    -o "$DIR/ESP-VoCat_SCH_V1_2.pdf"

curl -fL "https://dl.espressif.com/AE/esp-dev-kits/UE018HV-RB39-A002A%20%20V1.0%20SPEC.pdf" \
    -o "$DIR/ST77916_Display_Spec_UE018HV-RB39-A002A.pdf"

curl -fL "https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_pcb_V1_2.zip" \
    -o "$DIR/ESP-VoCat_pcb_V1_2.zip"

echo "Done! Downloaded files:"
ls -lh "$DIR"/*.pdf "$DIR"/*.zip
