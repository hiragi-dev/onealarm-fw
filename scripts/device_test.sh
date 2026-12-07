#!/usr/bin/env bash
# 実機をUSBでつないだPCで、書き込みから停止までを確かめる。testing.mdの層5。
# 処理の本体はdevice_test.pyにある。
#
#   ./scripts/device_test.sh /dev/cu.usbmodem101
#
# 終わると通常のビルドを書き戻す。書き戻さない場合は --keep-test-firmware を付ける
set -euo pipefail
exec python3 "$(dirname "$0")/device_test.py" "$@"
