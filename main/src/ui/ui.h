/*
 * OneAlarmの画面をLVGLで描画する
 *
 * 実機のmain.inoとシミュレーターのsim/の両方からこのファイルを使用する。
 * ここには描画の処理だけを記述し、Wi-Fi・MQTT・時刻などの処理は含めない。
 * 表示に必要な値は、呼び出し側がui_status_tに格納して渡す。
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_WIDTH 240
#define UI_HEIGHT 135

/* Wi-FiとMQTTの接続状態 */
typedef enum {
  /* 接続していない。接続も試行していない */
  UI_LINK_OFF = 0,
  /* 接続を試行中で、状態が確定していない。点滅させる */
  UI_LINK_CONNECTING,
  UI_LINK_OK,
} ui_link_t;

typedef struct {
  /* falseの間は時刻の同期を試行中とみなし、syncingを点滅させる */
  bool time_synced;
  int hour, min, sec;

  ui_link_t wifi;
  ui_link_t mqtt;

  unsigned alarm_count;
  /* 例は"Mon 07:30"。予定がなければNULL */
  const char *next_alarm;

  bool ringing;
  /* 鳴動中に一時停止している */
  bool muted;
  /* 停止にNFCが必要 */
  bool nfc_required;
} ui_status_t;

typedef enum {
  UI_CONFIRM_POWEROFF,
  UI_CONFIRM_SETUP,
} ui_confirm_kind_t;

/* lv_init()とディスプレイの作成のあとに1回だけ呼び出す */
void ui_init(void);

/* 通常画面に切り替えて内容を更新する */
void ui_show_status(const ui_status_t *s);

/* 電源OFFまたは設定モードの確認ダイアログ。remain_secは自動キャンセルまでの秒数 */
void ui_show_confirm(ui_confirm_kind_t kind, int remain_sec);

/* 設定ポータルの案内画面 */
void ui_show_setup(const char *ap_ssid, const char *ap_pass);

#ifdef __cplusplus
}
#endif
