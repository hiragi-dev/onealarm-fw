#!/bin/sh
# 実機ビルド用に LVGL を入れ、このリポジトリの lv_conf.h を Arduino から見えるようにする。
# Arduino の LVGL は libraries/lv_conf.h を読むので、そこにシンボリックリンクを張る。
set -e
REPO="$(cd "$(dirname "$0")/.." && pwd)"
LIBS="$HOME/Documents/Arduino/libraries"
CLI="${ARDUINO_CLI:-$(command -v arduino-cli || echo "/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli")}"

"$CLI" lib install lvgl@9.2.2
ln -sf "$REPO/lv_conf.h" "$LIBS/lv_conf.h"
echo "linked $LIBS/lv_conf.h -> $REPO/lv_conf.h"
