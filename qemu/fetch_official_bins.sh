#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/roms"
mkdir -p "$DIR"

pad_to_16mb() {
    local src="$1"
    local dst="$2"
    cp "$src" "$dst"
    truncate -s 16777216 "$dst"
}

echo "Downloading official ESP-VoCat v1.2 firmware binaries to $DIR ..."

# 1. Official ESP-BSP Display Example (ST77916 + LVGL + Touch)
curl -fL "https://espressif.github.io/esp-bsp/display-esp_vocat-esp32s3-release-v5_5.bin" \
    -o "$DIR/display-esp_vocat.bin"
pad_to_16mb "$DIR/display-esp_vocat.bin" "$DIR/display-esp_vocat-16mb.img"

# 2. Official ESP-BSP LVGL Demos (ST77916 + CST816S Touch + LVGL)
curl -fL "https://espressif.github.io/esp-bsp/display_lvgl_demos-esp_vocat-esp32s3-release-v5_5.bin" \
    -o "$DIR/display_lvgl_demos-esp_vocat.bin"
pad_to_16mb "$DIR/display_lvgl_demos-esp_vocat.bin" "$DIR/display_lvgl_demos-esp_vocat-16mb.img"

# 3. Official ESP-BSP Display + Audio + Photo Example (ST77916 + Touch + ES8311 Speaker + SPIFFS)
curl -fL "https://espressif.github.io/esp-bsp/display_audio_photo-esp_vocat-esp32s3-release-v5_5.bin" \
    -o "$DIR/display_audio_photo-esp_vocat.bin"
pad_to_16mb "$DIR/display_audio_photo-esp_vocat.bin" "$DIR/display_audio_photo-esp_vocat-16mb.img"

# 4. Official ESP Agents Voice Chat Firmware (ESP-VoCat v1.2)
curl -fL "https://espressif.github.io/esp-agents-firmware/voice_chat/esp_vocat_board_v1_2/merged.bin" \
    -o "$DIR/voice_chat-esp_vocat_v1_2.bin"
pad_to_16mb "$DIR/voice_chat-esp_vocat_v1_2.bin" "$DIR/voice_chat-esp_vocat_v1_2-16mb.img"

echo "Done:"
ls -lh "$DIR"
