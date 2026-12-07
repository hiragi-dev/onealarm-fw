/*
 * OneAlarmの画面をLVGLで描画する。説明はui.hを参照。
 * 画面はStickS3を横向きにした状態の240x135。
 */
#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "lvgl.h"

/* ---------- 色 ---------- */
#define C_BG lv_color_hex(0x000000)
#define C_TEXT lv_color_hex(0xFFFFFF)
#define C_DIM lv_color_hex(0x8A8A8A)
#define C_OFF lv_color_hex(0x4A4A4A)
#define C_OK lv_color_hex(0x34C759)
#define C_RING lv_color_hex(0xD70015)
#define C_PAUSE lv_color_hex(0xFF9F0A)
#define C_WARN lv_color_hex(0xFFD60A)
#define C_SETUP lv_color_hex(0x0A2A6B)

/* ---------- 通常画面 ---------- */
static lv_obj_t *s_status_scr;
static lv_obj_t *s_wifi, *s_mqtt, *s_count;
static lv_obj_t *s_clock, *s_secs;
static lv_obj_t *s_next_caption, *s_next;
static lv_obj_t *s_bottom, *s_bottom_label;

/* ---------- 確認ダイアログ ---------- */
static lv_obj_t *s_confirm_scr;
static lv_obj_t *s_confirm_title, *s_confirm_yes, *s_confirm_no;
static lv_obj_t *s_confirm_countdown;
static lv_obj_t *s_confirm_bar;
static int s_confirm_kind = -1;

static ui_layout_t s_layout = UI_LAYOUT_BUTTONS;
static bool s_clock_centered = true;

/* ---------- ボタンを指すタブ ----------
 * UI_LAYOUT_BUTTONSで、ボタンの案内を画面の辺に接したタブとして描く。
 * 角丸の半径の分だけ画面の外にはみ出させ、辺に付いた側の角を隠す */
#define C_TAB lv_color_hex(0x3A3A3C)
#define TAB_RADIUS 6

typedef enum { TAB_NONE, TAB_LEFT, TAB_BOTTOM } tab_edge_t;

static void set_tab(lv_obj_t *label, tab_edge_t edge) {
  bool on = edge != TAB_NONE;
  lv_obj_set_style_bg_color(label, C_TAB, 0);
  lv_obj_set_style_bg_opa(label, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
  lv_obj_set_style_radius(label, on ? TAB_RADIUS : 0, 0);
  /* 画面の外に隠れる半径の分を、辺に付いた側の余白に足す */
  lv_obj_set_style_pad_left(label, on ? 10 + (edge == TAB_LEFT ? TAB_RADIUS : 0) : 0, 0);
  lv_obj_set_style_pad_right(label, on ? 10 : 0, 0);
  lv_obj_set_style_pad_top(label, on ? 5 : 0, 0);
  lv_obj_set_style_pad_bottom(label, on ? 5 + (edge == TAB_BOTTOM ? TAB_RADIUS : 0) : 0, 0);
}

/* ---------- 設定画面 ---------- */
static lv_obj_t *s_setup_scr;
static lv_obj_t *s_setup_ssid, *s_setup_pass;

/* ---------- 共通の部品 ---------- */
static lv_obj_t *make_screen(lv_color_t bg) {
  lv_obj_t *scr = lv_obj_create(NULL);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(scr, bg, 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(scr, 0, 0);
  return scr;
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font,
                            lv_color_t color, const char *text) {
  lv_obj_t *l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_label_set_text(l, text);
  return l;
}

/* 文字列が変化したときだけ書き換え、不要な再描画を避ける */
static void set_text_if_changed(lv_obj_t *label, const char *text) {
  const char *cur = lv_label_get_text(label);
  if (cur == NULL || strcmp(cur, text) != 0)
    lv_label_set_text(label, text);
}

/* ---------- 点滅 ----------
 * 接続や時刻同期を試行中の表示を点滅させ、処理が進行中であることを示す。
 * 点滅はLVGLのアニメーションで行うため、loopが停止している間は点滅も止まる */
#define BLINK_PERIOD_MS 500
/* 消灯中の不透明度。中間の濃さを経由せず、点灯と消灯を切り替える */
#define BLINK_MIN_OPA LV_OPA_TRANSP

static void blink_exec(void *obj, int32_t v) {
  lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

/* 点滅の開始と停止。状態が変わったときだけアニメーションを作り直す */
static void set_blink(lv_obj_t *obj, bool on) {
  bool running = lv_anim_get(obj, blink_exec) != NULL;
  if (on == running)
    return;
  if (on) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, blink_exec);
    lv_anim_set_values(&a, LV_OPA_COVER, BLINK_MIN_OPA);
    /* 500msの間は値を保ち、期間の終わりに切り替える */
    lv_anim_set_path_cb(&a, lv_anim_path_step);
    lv_anim_set_duration(&a, BLINK_PERIOD_MS);
    lv_anim_set_playback_duration(&a, BLINK_PERIOD_MS);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
  } else {
    lv_anim_delete(obj, blink_exec);
    lv_obj_set_style_opa(obj, LV_OPA_COVER, 0);
  }
}

/* 接続状態に応じて色と点滅を設定する。試行中は黄色で点滅させ、未接続の灰色と区別する */
static void show_link(lv_obj_t *obj, ui_link_t link) {
  lv_color_t c = link == UI_LINK_OK           ? C_OK
                 : link == UI_LINK_CONNECTING ? C_WARN
                                              : C_OFF;
  lv_obj_set_style_text_color(obj, c, 0);
  set_blink(obj, link == UI_LINK_CONNECTING);
}

static void load_if_needed(lv_obj_t *scr) {
  if (lv_screen_active() != scr)
    lv_screen_load(scr);
}

/* 操作のヒントの文字の上端を帯の上端に合わせるための、ラベルの位置のずれ */
#define HINT_TOP_OFFSET -2
/* 左寄せのときの、次のアラームの見出しと値の左端 */
#define NEXT_CAPTION_X 8
#define NEXT_VALUE_X 48

static void build_status(void) {
  s_status_scr = make_screen(C_BG);

  /* 上段: Wi-Fi、MQTT、アラーム件数 */
  s_wifi = make_label(s_status_scr, &lv_font_montserrat_14, C_OFF,
                      LV_SYMBOL_WIFI);
  lv_obj_set_pos(s_wifi, 8, 4);
  s_mqtt = make_label(s_status_scr, &lv_font_montserrat_12, C_OFF, "MQTT");
  /* 大文字の上下の中心を、Wi-Fiのアイコンの中心である上から11ピクセル目に合わせる */
  lv_obj_set_pos(s_mqtt, 30, 4);
  s_count = make_label(s_status_scr, &lv_font_montserrat_14, C_DIM, "");
  lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -8, 4);

  /* 縦の間隔。上段、時計、次のアラーム、下段の帯の4つの間を、文字の描画部分の間で
   * 13から14ピクセルにそろえる。上段は5から17、時計は32から65、次のアラームは
   * 79から92、帯は107から始まる。値はシミュレーターの--shotsの画像で測った */

  /* 中段: 時計 */
  s_clock = make_label(s_status_scr, &lv_font_montserrat_48, C_TEXT, "--:--");
  lv_obj_set_pos(s_clock, 8, 23);
  s_secs = make_label(s_status_scr, &lv_font_montserrat_20, C_DIM, "");
  lv_obj_align_to(s_secs, s_clock, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -6);

  /* 次のアラーム */
  s_next_caption = make_label(s_status_scr, &lv_font_montserrat_12, C_DIM,
                              "NEXT");
  lv_obj_set_pos(s_next_caption, NEXT_CAPTION_X, 80);
  s_next = make_label(s_status_scr, &lv_font_montserrat_20, C_TEXT, "");
  lv_obj_set_pos(s_next, NEXT_VALUE_X, 75);

  /* 下段: 鳴動状態の帯。鳴動していないときは操作のヒントを表示する */
  s_bottom = lv_obj_create(s_status_scr);
  lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_size(s_bottom, UI_WIDTH, 28);
  lv_obj_align(s_bottom, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_radius(s_bottom, 0, 0);
  lv_obj_set_style_border_width(s_bottom, 0, 0);
  lv_obj_set_style_pad_all(s_bottom, 0, 0);
  s_bottom_label = make_label(s_bottom, &lv_font_montserrat_12, C_DIM, "");
  lv_obj_center(s_bottom_label);
}

static void build_confirm(void) {
  s_confirm_scr = make_screen(C_BG);
  lv_obj_set_style_border_color(s_confirm_scr, C_WARN, 0);
  lv_obj_set_style_border_width(s_confirm_scr, 2, 0);

  s_confirm_title = make_label(s_confirm_scr, &lv_font_montserrat_20, C_WARN,
                               "");
  lv_obj_set_pos(s_confirm_title, 14, 10);

  s_confirm_yes = make_label(s_confirm_scr, &lv_font_montserrat_14, C_TEXT,
                             "");
  s_confirm_no = make_label(s_confirm_scr, &lv_font_montserrat_14, C_TEXT, "");
  /* 位置は配置によって変わるため、ui_show_confirmで決める */

  s_confirm_countdown = make_label(s_confirm_scr, &lv_font_montserrat_12,
                                   C_DIM, "");

  s_confirm_bar = lv_bar_create(s_confirm_scr);
  lv_obj_set_size(s_confirm_bar, UI_WIDTH - 28, 6);
  lv_obj_set_style_bg_color(s_confirm_bar, C_OFF, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_confirm_bar, C_WARN, LV_PART_INDICATOR);
}

static void build_setup(void) {
  s_setup_scr = make_screen(C_SETUP);

  lv_obj_t *title = make_label(s_setup_scr, &lv_font_montserrat_20, C_TEXT,
                               LV_SYMBOL_SETTINGS "  SETUP MODE");
  lv_obj_set_pos(title, 8, 6);

  lv_obj_t *l1 = make_label(s_setup_scr, &lv_font_montserrat_14, C_TEXT,
                            "1. Join Wi-Fi");
  lv_obj_set_pos(l1, 8, 38);
  s_setup_ssid = make_label(s_setup_scr, &lv_font_montserrat_14, C_WARN, "");
  lv_obj_set_pos(s_setup_ssid, 104, 38);
  s_setup_pass = make_label(s_setup_scr, &lv_font_montserrat_12, C_DIM, "");
  lv_obj_set_pos(s_setup_pass, 104, 56);

  lv_obj_t *l2 = make_label(s_setup_scr, &lv_font_montserrat_14, C_TEXT,
                            "2. Open 192.168.4.1");
  lv_obj_set_pos(l2, 8, 78);
  lv_obj_t *l3 = make_label(s_setup_scr, &lv_font_montserrat_14, C_TEXT,
                            "3. Enter Wi-Fi & MQTT");
  lv_obj_set_pos(l3, 8, 100);
}

void ui_set_layout(ui_layout_t layout) {
  s_layout = layout;
  /* 確認ダイアログの文言を次の表示で作り直す */
  s_confirm_kind = -1;
}

void ui_set_clock_centered(bool centered) { s_clock_centered = centered; }

/* 時と分の中心を、画面の中心から秒の幅の半分だけ左に置く。時と分だけで中央に置く方法と、
 * 秒を含めて中央に置く方法の中間で、2026-12-07に実機で見比べて決めた。
 * 秒の幅には"00"の幅を使い、数字の字幅の違いで毎秒左右に揺れないようにする。
 * 同期前の--:--も同じ位置に置き、同期の前後で時刻が横に動かないようにする */
static void center_clock(void) {
  lv_obj_update_layout(s_clock);
  lv_point_t size;
  lv_text_get_size(&size, "00", lv_obj_get_style_text_font(s_secs, 0), 0, 0,
                   LV_COORD_MAX, LV_TEXT_FLAG_NONE);
  int32_t secs_w = 4 + size.x;
  lv_obj_set_x(s_clock, (UI_WIDTH - lv_obj_get_width(s_clock) - secs_w / 2) / 2);
}

/* 次のアラームの見出しと値を1つのまとまりとして横の中央に置く。
 * 見出しの右端から値までの間隔は、左寄せのときと同じにする */
static void center_next(void) {
  lv_obj_update_layout(s_next_caption);
  int32_t cap_w = lv_obj_get_width(s_next_caption);
  int32_t gap = NEXT_VALUE_X - NEXT_CAPTION_X - cap_w;
  int32_t w = cap_w + gap + lv_obj_get_width(s_next);
  int32_t x = (UI_WIDTH - w) / 2;
  lv_obj_set_x(s_next_caption, x);
  lv_obj_set_x(s_next, x + cap_w + gap);
}

void ui_init(void) {
  build_status();
  build_confirm();
  build_setup();
  lv_screen_load(s_status_scr);
}

void ui_show_status(const ui_status_t *s) {
  char buf[32];
  bool alert = s->ringing && !s->muted;

  lv_obj_set_style_bg_color(s_status_scr, alert ? C_RING : C_BG, 0);

  show_link(s_wifi, s->wifi);
  show_link(s_mqtt, s->mqtt);

  snprintf(buf, sizeof(buf), LV_SYMBOL_BELL " %u", s->alarm_count);
  set_text_if_changed(s_count, buf);
  lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -8, 4);

  if (s->time_synced) {
    snprintf(buf, sizeof(buf), "%02d:%02d", s->hour, s->min);
    set_text_if_changed(s_clock, buf);
    snprintf(buf, sizeof(buf), "%02d", s->sec);
    set_text_if_changed(s_secs, buf);
    lv_obj_set_style_text_color(s_clock, C_TEXT, 0);
  } else {
    set_text_if_changed(s_clock, "--:--");
    /* 点滅する--:--だけで同期中と分かるため、秒の位置には何も出さない */
    set_text_if_changed(s_secs, "");
    lv_obj_set_style_text_color(s_clock, C_OFF, 0);
  }
  lv_obj_set_style_text_color(s_secs, alert ? C_TEXT : C_DIM, 0);
  if (s_clock_centered)
    center_clock();
  else
    lv_obj_set_x(s_clock, 8);
  lv_obj_align_to(s_secs, s_clock, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -6);
  /* 時刻の同期を試行中は、--:--を点滅させる */
  set_blink(s_clock, !s->time_synced);
  set_blink(s_secs, !s->time_synced);

  if (s->next_alarm) {
    set_text_if_changed(s_next, s->next_alarm);
    lv_obj_set_style_text_color(s_next, C_TEXT, 0);
  } else {
    set_text_if_changed(s_next, "none");
    lv_obj_set_style_text_color(s_next, C_OFF, 0);
  }
  lv_obj_set_style_text_color(s_next_caption, alert ? C_TEXT : C_DIM, 0);
  if (s_clock_centered) {
    center_next();
  } else {
    lv_obj_set_x(s_next_caption, NEXT_CAPTION_X);
    lv_obj_set_x(s_next, NEXT_VALUE_X);
  }

  /* 下段の帯。停止できない理由を表示しないと、ボタンの故障と区別できない */
  if (s->ringing) {
    const char *text;
    lv_color_t bg, fg = C_TEXT;
    if (s->nfc_required) {
      text = LV_SYMBOL_WARNING "  NFC REQUIRED";
      bg = C_WARN;
      fg = C_BG;
    } else if (s->muted) {
      text = LV_SYMBOL_PAUSE "  PAUSED";
      bg = C_PAUSE;
      fg = C_BG;
    } else {
      text = LV_SYMBOL_BELL "  RINGING";
      bg = lv_color_hex(0x000000);
    }
    lv_obj_set_style_bg_color(s_bottom, bg, 0);
    lv_obj_set_style_bg_opa(s_bottom, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(s_bottom_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_bottom_label, fg, 0);
    set_text_if_changed(s_bottom_label, text);
  } else {
    lv_obj_set_style_bg_opa(s_bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_font(s_bottom_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_bottom_label, C_OFF, 0);
    /* UI_LAYOUT_BUTTONSでは、画面の真下にあるBを下向きの矢印で指す */
    set_text_if_changed(s_bottom_label, s_layout == UI_LAYOUT_BUTTONS
                                            ? LV_SYMBOL_DOWN "  hold: setup"
                                            : "hold B: setup");
  }
  bool tab = !s->ringing && s_layout == UI_LAYOUT_BUTTONS;
  set_tab(s_bottom_label, tab ? TAB_BOTTOM : TAB_NONE);
  if (tab)
    lv_obj_set_style_text_color(s_bottom_label, C_DIM, 0);
  if (s->ringing) {
    lv_obj_center(s_bottom_label);
  } else if (tab) {
    /* 画面の真下にあるBに向けて、下の辺に接したタブにする */
    lv_obj_align(s_bottom_label, LV_ALIGN_BOTTOM_MID, UI_BUTTON_B_OFFSET_X, TAB_RADIUS);
  } else {
    /* 帯を表示しないときは、文字の上端を帯の上端にそろえ、ほかの段と同じ間隔にする */
    lv_obj_align(s_bottom_label, LV_ALIGN_TOP_MID, 0, HINT_TOP_OFFSET);
  }

  load_if_needed(s_status_scr);
}

void ui_show_confirm(ui_confirm_kind_t kind, int remain_sec) {
  char buf[32];
  bool off = (kind == UI_CONFIRM_POWEROFF);

  /* 表示を開始した時点の残り秒数をバーの最大値にする */
  if (lv_screen_active() != s_confirm_scr || s_confirm_kind != (int)kind) {
    s_confirm_kind = (int)kind;
    lv_bar_set_range(s_confirm_bar, 0, remain_sec > 0 ? remain_sec : 1);
    set_text_if_changed(s_confirm_title,
                        off ? LV_SYMBOL_POWER "  POWER OFF?"
                            : LV_SYMBOL_SETTINGS "  SETUP MODE?");
    if (s_layout == UI_LAYOUT_BUTTONS) {
      /* 承認のAは画面の左、取り消しのBは画面の真下にある。矢印でそれぞれを指す */
      set_text_if_changed(s_confirm_yes, off ? LV_SYMBOL_LEFT "  yes, shut down"
                                             : LV_SYMBOL_LEFT "  yes, open setup");
      set_text_if_changed(s_confirm_no, LV_SYMBOL_DOWN "  cancel");
      set_tab(s_confirm_yes, TAB_LEFT);
      set_tab(s_confirm_no, TAB_BOTTOM);
      lv_obj_set_pos(s_confirm_yes, -TAB_RADIUS, 40);
      lv_obj_set_pos(s_confirm_countdown, 14, 72);
      lv_obj_set_pos(s_confirm_bar, 14, 90);
      lv_obj_align(s_confirm_no, LV_ALIGN_BOTTOM_MID, UI_BUTTON_B_OFFSET_X, TAB_RADIUS);
    } else {
      set_text_if_changed(s_confirm_yes,
                          off ? "A   yes, shut down" : "A   yes, open setup");
      set_text_if_changed(s_confirm_no, "B   cancel");
      set_tab(s_confirm_yes, TAB_NONE);
      set_tab(s_confirm_no, TAB_NONE);
      lv_obj_set_pos(s_confirm_yes, 14, 44);
      /* 上の分岐でBOTTOM_MIDに整列したあとも戻るよう、lv_obj_set_posではなく整列ごと指定する */
      lv_obj_align(s_confirm_no, LV_ALIGN_TOP_LEFT, 14, 64);
      lv_obj_set_pos(s_confirm_countdown, 14, 92);
      lv_obj_set_pos(s_confirm_bar, 14, 114);
    }
  }

  if (remain_sec < 0)
    remain_sec = 0;
  snprintf(buf, sizeof(buf), "auto cancel in %ds", remain_sec);
  set_text_if_changed(s_confirm_countdown, buf);
  lv_bar_set_value(s_confirm_bar, remain_sec, LV_ANIM_OFF);

  load_if_needed(s_confirm_scr);
}

void ui_show_setup(const char *ap_ssid, const char *ap_pass) {
  char buf[48];
  set_text_if_changed(s_setup_ssid, ap_ssid);
  snprintf(buf, sizeof(buf), "pass: %s", ap_pass);
  set_text_if_changed(s_setup_pass, buf);
  load_if_needed(s_setup_scr);
}
