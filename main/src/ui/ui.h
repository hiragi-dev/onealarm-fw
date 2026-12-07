/*
 * OneAlarm の画面 (LVGL)
 *
 * 実機 (main.ino) とシミュレーター (sim/) の両方からこのファイルを使う。
 * ここには描画だけを書き、Wi-Fi・MQTT・時刻などの実処理は持ち込まない。
 * 表示に必要な値は呼び出し側が ui_status_t に詰めて渡す。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_WIDTH 240
#define UI_HEIGHT 135

typedef struct {
  bool time_synced;
  int hour, min, sec;

  bool wifi_ok;
  bool mqtt_ok;

  unsigned alarm_count;
  const char *next_alarm; /* 例 "Mon 07:30"。予定がなければ NULL */

  bool ringing;
  bool muted;        /* 鳴動中に一時停止している */
  bool nfc_required; /* 止めるには NFC が要る */
} ui_status_t;

typedef enum {
  UI_CONFIRM_POWEROFF,
  UI_CONFIRM_SETUP,
} ui_confirm_kind_t;

/* lv_init() とディスプレイ作成のあとに 1 回だけ呼ぶ */
void ui_init(void);

/* 通常画面に切り替えて内容を更新する */
void ui_show_status(const ui_status_t *s);

/* 確認ダイアログ (電源OFF / 設定モード)。remain_sec は自動キャンセルまでの秒数 */
void ui_show_confirm(ui_confirm_kind_t kind, int remain_sec);

/* 設定ポータルの案内画面 */
void ui_show_setup(const char *ap_ssid, const char *ap_pass);

#ifdef __cplusplus
}
#endif
