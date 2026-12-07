#!/bin/sh
# 実機ビルド用にLVGLをインストールし、このリポジトリのlv_conf.hをArduinoから参照できるようにする。
# ArduinoのLVGLはlibraries/lv_conf.hを読み込むため、そこにシンボリックリンクを作成する。
set -e
REPO="$(cd "$(dirname "$0")/.." && pwd)"
LIBS="$HOME/Documents/Arduino/libraries"
CLI="${ARDUINO_CLI:-$(command -v arduino-cli || echo "/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli")}"

"$CLI" lib install lvgl@9.2.2
ln -sf "$REPO/lv_conf.h" "$LIBS/lv_conf.h"
echo "linked $LIBS/lv_conf.h -> $REPO/lv_conf.h"
