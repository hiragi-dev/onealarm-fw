#!/usr/bin/env bash
#
# M5Burner 配布用ファームウェアの export スクリプト
# -----------------------------------------------------------------------
# クリーンビルドした bootloader / partitions / boot_app0 / app を
# esptool merge_bin で 1 ファイルに結合し、dist/ に出力する。
#
#   - NVS 領域 (0x9000-0xdfff) はどのイメージにも含まれないため、
#     結合バイナリでは 0xFF (未書き込み) で埋められる。
#     => 書き込んだデバイスの NVS は消去され、初回起動は必ず設定ポータルになる。
#     => 開発機の WiFi パスワードや MQTT 資格情報が配布物に混入しない。
#   - M5Burner の Firmware Exporter (実機フラッシュの吸い出し) は使わないこと。
#     NVS ごと吸い出してシークレットが公開される。
#
# 使い方:
#   ./scripts/export_firmware.sh [バージョン文字列]
#   例: ./scripts/export_firmware.sh v1.0.0
#
# 出力: dist/onealarm_<version>_merged.bin  (0x0 起点で書き込む)
# -----------------------------------------------------------------------
set -euo pipefail

VERSION="${1:-dev}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/.build/export"
DIST="$ROOT/dist"

# Arduino IDE 2.x 同梱の arduino-cli (単体インストール済みならそちらを優先)
ARDUINO_CLI="$(command -v arduino-cli || true)"
if [ -z "$ARDUINO_CLI" ]; then
  ARDUINO_CLI="/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli"
fi
[ -x "$ARDUINO_CLI" ] || { echo "error: arduino-cli が見つかりません" >&2; exit 1; }

ESPTOOL="$(command -v esptool.py || command -v esptool)"
[ -n "$ESPTOOL" ] || { echo "error: esptool が見つかりません" >&2; exit 1; }

# IDE でのビルドと同じボード設定 (build/build.options.json 由来)
FQBN='m5stack:esp32:m5stack_sticks3:JTAGAdapter=default,PSRAM=opi,FlashMode=qio,FlashSize=8M,LoopCore=1,EventsCore=1,USBMode=hwcdc,CDCOnBoot=cdc,MSCOnBoot=default,DFUOnBoot=default,UploadMode=default,PartitionScheme=default_8MB,CPUFreq=240,UploadSpeed=921600,DebugLevel=none,EraseFlash=none'

echo "==> クリーンビルド ($FQBN)"
rm -rf "$BUILD"
"$ARDUINO_CLI" compile --fqbn "$FQBN" --build-path "$BUILD" "$ROOT/main"

# boot_app0.bin は ESP32 プラットフォーム側のツールに含まれる
BOOT_APP0="$(find "$HOME/Library/Arduino15/packages" -name boot_app0.bin 2>/dev/null | head -1)"
[ -n "$BOOT_APP0" ] || { echo "error: boot_app0.bin が見つかりません" >&2; exit 1; }

mkdir -p "$DIST"
OUT="$DIST/onealarm_${VERSION}_merged.bin"

echo "==> merge_bin -> $OUT"
"$ESPTOOL" --chip esp32s3 merge_bin -o "$OUT" \
  --flash_mode dio --flash_freq 80m --flash_size 8MB \
  0x0     "$BUILD/main.ino.bootloader.bin" \
  0x8000  "$BUILD/main.ino.partitions.bin" \
  0xe000  "$BOOT_APP0" \
  0x10000 "$BUILD/main.ino.bin"

# ---- 安全チェック: 既知のシークレットが混入していないか ----
echo "==> シークレット混入チェック"
LEAK=0

# 旧方式の secrets.h が残っていれば、その値が bin に含まれないことを確認
if [ -f "$ROOT/main/secrets.h" ]; then
  while IFS= read -r val; do
    [ -z "$val" ] || [ "$val" = "..." ] && continue
    if strings "$OUT" | grep -qF "$val"; then
      echo "  NG: secrets.h の値 '$val' がバイナリに含まれています" >&2
      LEAK=1
    fi
  done < <(grep -o '"[^"]*"' "$ROOT/main/secrets.h" | tr -d '"')
fi

# 焼き込み時代に混入していた既知のホスト名
if strings "$OUT" | grep -q 'hivemq\.cloud'; then
  echo "  NG: MQTT ホスト名 (hivemq.cloud) がバイナリに含まれています" >&2
  LEAK=1
fi

if [ "$LEAK" -ne 0 ]; then
  echo "error: シークレットが混入しているため export を中止しました" >&2
  rm -f "$OUT"
  exit 1
fi
echo "  OK: 既知のシークレットは含まれていません"

echo
echo "完了: $OUT"
echo "M5Burner の User Custom へはこのファイルをアップロードする (書き込み先アドレス 0x0)。"
