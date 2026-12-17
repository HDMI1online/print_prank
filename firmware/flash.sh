#!/usr/bin/env bash
# Flasht die STABILE Firmware v2.0.0 (Flipper-Zero-ESP32-Port) auf den
# T-Embed CC1101 (Plus). Behebt das Haengen/Crashen des vorherigen main-Builds.
# Aufruf:  ./flash.sh [SERIAL-PORT]      z.B. ./flash.sh /dev/ttyACM0
# Default-Port: $ESPPORT oder /dev/ttyACM0
# Braucht esptool (in der ESP-IDF-Umgebung vorhanden, sonst: pip install esptool).
set -euo pipefail
cd "$(dirname "$0")"
PORT="${1:-${ESPPORT:-/dev/ttyACM0}}"

echo "Flashe v2.0.0 auf $PORT ..."
python -m esptool --chip esp32s3 -b 460800 --before default_reset --after hard_reset \
  write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x0      bootloader/bootloader.bin \
  0x8000   partition_table/partition-table.bin \
  0x10000  furi_esp32.bin \
  0xbf0000 ota_data_initial.bin
echo "Fertig. Geraet bootet neu."
