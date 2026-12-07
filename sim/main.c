/*
 * OneAlarmのUIシミュレーター
 *
 * ./onealarm_sim: 実機の1ピクセルを画面の物理1ピクセルで表示する
 * ./onealarm_sim --zoom 2: 整数倍に拡大して表示する
 * ./onealarm_sim --shots D: 全パターンをDにBMPで出力して終了する
 *
 * 画面のコードは実機と同じmain/src/ui/ui.cを使用する。
 */
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "ui.h"

typedef enum {
  VIEW_STATUS,
  VIEW_CONFIRM_OFF,
  VIEW_CONFIRM_SETUP,
  VIEW_SETUP,
} view_t;

static const char *SETUP_SSID = "OneAlarm-Setup";
static const char *SETUP_PASS = "onealarm";

static uint32_t tick_cb(void) { return SDL_GetTicks(); }

static void fill_clock(ui_status_t *s) {
  time_t t = time(NULL);
  struct tm tm;
  localtime_r(&t, &tm);
  s->hour = tm.tm_hour;
  s->min = tm.tm_min;
  s->sec = tm.tm_sec;
}

static void show(view_t v, const ui_status_t *st, int remain) {
  switch (v) {
  case VIEW_STATUS:
    ui_show_status(st);
    break;
  case VIEW_CONFIRM_OFF:
    ui_show_confirm(UI_CONFIRM_POWEROFF, remain);
    break;
  case VIEW_CONFIRM_SETUP:
    ui_show_confirm(UI_CONFIRM_SETUP, remain);
    break;
  case VIEW_SETUP:
    ui_show_setup(SETUP_SSID, SETUP_PASS);
    break;
  }
}

/* ---------- スクリーンショットの出力 ---------- */
static uint16_t s_fb[UI_WIDTH * UI_HEIGHT];

static void shot_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
  int32_t w = lv_area_get_width(a);
  for (int32_t y = a->y1; y <= a->y2; y++)
    memcpy(&s_fb[y * UI_WIDTH + a->x1], px + (size_t)(y - a->y1) * w * 2,
           (size_t)w * 2);
  lv_display_flush_ready(d);
}

static int save_shot(const char *dir, const char *name) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.bmp", dir, name);
  SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(
      s_fb, UI_WIDTH, UI_HEIGHT, 16, UI_WIDTH * 2, SDL_PIXELFORMAT_RGB565);
  if (!surf) {
    fprintf(stderr, "surface: %s\n", SDL_GetError());
    return 1;
  }
  int rc = SDL_SaveBMP(surf, path);
  SDL_FreeSurface(surf);
  printf("%s %s\n", rc == 0 ? "wrote" : "FAILED", path);
  return rc;
}

static void render(view_t v, const ui_status_t *st, int remain) {
  show(v, st, remain);
  lv_refr_now(NULL);
}

static int run_shots(const char *dir) {
  static uint8_t buf[UI_WIDTH * UI_HEIGHT * 2];
  lv_display_t *disp = lv_display_create(UI_WIDTH, UI_HEIGHT);
  lv_display_set_flush_cb(disp, shot_flush);
  lv_display_set_buffers(disp, buf, NULL, sizeof(buf),
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  ui_init();

  ui_status_t ok = {.time_synced = true, .hour = 7, .min = 31, .sec = 5,
                    .wifi = UI_LINK_OK, .mqtt = UI_LINK_OK, .alarm_count = 3,
                    .next_alarm = "Mon 07:30"};
  ui_status_t offline = {0};
  /* 起動直後。Wi-Fiと時刻を試行中で、点滅する */
  ui_status_t connecting = {.wifi = UI_LINK_CONNECTING};
  ui_status_t ringing = ok;
  ringing.ringing = true;
  ui_status_t paused = ringing;
  paused.muted = true;
  ui_status_t nfc = ringing;
  nfc.nfc_required = true;

  int rc = 0;
  render(VIEW_STATUS, &ok, 0);
  rc |= save_shot(dir, "01_status");
  render(VIEW_STATUS, &offline, 0);
  rc |= save_shot(dir, "02_offline");
  render(VIEW_STATUS, &ringing, 0);
  rc |= save_shot(dir, "03_ringing");
  render(VIEW_STATUS, &paused, 0);
  rc |= save_shot(dir, "04_paused");
  render(VIEW_STATUS, &nfc, 0);
  rc |= save_shot(dir, "05_nfc_required");
  render(VIEW_CONFIRM_OFF, &ok, 10);
  render(VIEW_CONFIRM_OFF, &ok, 6);
  rc |= save_shot(dir, "06_confirm_poweroff");
  render(VIEW_CONFIRM_SETUP, &ok, 10);
  rc |= save_shot(dir, "07_confirm_setup");
  render(VIEW_SETUP, &ok, 0);
  rc |= save_shot(dir, "08_setup");
  render(VIEW_STATUS, &connecting, 0);
  rc |= save_shot(dir, "09_connecting");
  /* 点滅の消灯中にあたる750ms後の画面も残す */
  uint32_t start = SDL_GetTicks();
  while (SDL_GetTicks() - start < 750) {
    lv_timer_handler();
    SDL_Delay(5);
  }
  lv_refr_now(NULL);
  rc |= save_shot(dir, "10_connecting_off");

  /* 比較のために残している、時刻と次のアラームの左寄せ */
  ui_set_clock_centered(false);
  render(VIEW_STATUS, &ok, 0);
  rc |= save_shot(dir, "l01_status");
  render(VIEW_STATUS, &connecting, 0);
  rc |= save_shot(dir, "l09_connecting");
  render(VIEW_STATUS, &ringing, 0);
  rc |= save_shot(dir, "l03_ringing");

  /* 比較のために残している従来の配置。時刻と次のアラームも従来どおり左寄せにする */
  ui_set_layout(UI_LAYOUT_CLASSIC);
  render(VIEW_STATUS, &ok, 0);
  rc |= save_shot(dir, "c01_status");
  render(VIEW_STATUS, &ringing, 0);
  rc |= save_shot(dir, "c03_ringing");
  render(VIEW_CONFIRM_OFF, &ok, 10);
  render(VIEW_CONFIRM_OFF, &ok, 6);
  rc |= save_shot(dir, "c06_confirm_poweroff");
  render(VIEW_CONFIRM_SETUP, &ok, 10);
  rc |= save_shot(dir, "c07_confirm_setup");
  ui_set_layout(UI_LAYOUT_BUTTONS);
  ui_set_clock_centered(true);
  return rc;
}

/* ---------- ウィンドウ表示 ----------
 * LVGL付属のSDLドライバはRetinaでも1ピクセルを2x2に拡大して表示するため、
 * 高解像度ウィンドウを独自に作成し、実機の1ピクセルを画面の物理1ピクセルで描画する。
 * --zoom Nを指定するとN倍で表示する。倍率が整数のため輪郭はぼやけない */
static SDL_Window *g_win;
static SDL_Renderer *g_ren;
static SDL_Texture *g_tex;
static int g_zoom = 1;
/* 物理ピクセル数を論理ポイント数で割った値 */
static int g_ratio = 1;
/* macOSのウィンドウの角丸で画面が欠けないよう、周囲に設ける余白 */
static const int PAD_PT = 16;

static ui_layout_t g_layout = UI_LAYOUT_BUTTONS;
static bool g_clock_centered = true;

/* 本体のボタンの位置を、画面の周りの余白に描く。
 * UI_LAYOUT_BUTTONSは画面の真下にB、左にAが来る向き。従来の向きはその上下逆で、
 * 上にB、右にAが来る。Aは本体正面の大きいボタンで青、Bは側面のボタンで灰色にする。
 * Bは中心からUI_BUTTON_B_OFFSET_Xずれていて、従来の向きでは左右が逆になる */
static void draw_buttons(int pad, int w, int h) {
  int t = 6 * g_ratio, gap = 3 * g_ratio;
  int bw = 56 * g_zoom, ah = 72 * g_zoom;
  bool flipped = g_layout == UI_LAYOUT_BUTTONS;
  int b_off = UI_BUTTON_B_OFFSET_X * w / UI_WIDTH * (flipped ? 1 : -1);
  SDL_Rect b = {pad + (w - bw) / 2 + b_off, flipped ? pad + h + gap : pad - gap - t, bw, t};
  SDL_Rect a = {flipped ? pad - gap - t : pad + w + gap, pad + (h - ah) / 2, t, ah};
  SDL_SetRenderDrawColor(g_ren, 0x0A, 0x97, 0xE3, 255);
  SDL_RenderFillRect(g_ren, &a);
  SDL_SetRenderDrawColor(g_ren, 0x9A, 0x9A, 0xA0, 255);
  SDL_RenderFillRect(g_ren, &b);
}

static void present(void) {
  int pad = PAD_PT * g_ratio;
  SDL_Rect dst = {pad, pad, UI_WIDTH * g_zoom, UI_HEIGHT * g_zoom};
  /* 余白は本体の枠に近い暗い灰色にし、画面の黒との境界を判別できるようにする */
  SDL_SetRenderDrawColor(g_ren, 0x2A, 0x2A, 0x2E, 255);
  SDL_RenderClear(g_ren);
  SDL_RenderCopy(g_ren, g_tex, NULL, &dst);
  draw_buttons(pad, dst.w, dst.h);
  SDL_RenderPresent(g_ren);
}

static void win_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
  SDL_Rect r = {a->x1, a->y1, lv_area_get_width(a), lv_area_get_height(a)};
  SDL_UpdateTexture(g_tex, &r, px, r.w * 2);
  if (lv_display_flush_is_last(d))
    present();
  lv_display_flush_ready(d);
}

/* 表示中のモニタの倍率に合わせ、描画領域を物理ピクセルでUI_WIDTH*zoom x UI_HEIGHT*zoomにする。
 * 倍率はRetinaでは2、一般的な外部モニタでは1になる。
 * ウィンドウをモニタ間で移動したときにも呼び出す */
static void fit_window(void) {
  int ww, wh, ow, oh;
  SDL_GetWindowSize(g_win, &ww, &wh);
  SDL_GetRendererOutputSize(g_ren, &ow, &oh);
  int ratio = ww > 0 ? (ow + ww / 2) / ww : 1;
  if (ratio < 1)
    ratio = 1;
  g_ratio = ratio;
  int pw = UI_WIDTH * g_zoom, ph = UI_HEIGHT * g_zoom;
  int nw = (pw + ratio - 1) / ratio + PAD_PT * 2;
  int nh = (ph + ratio - 1) / ratio + PAD_PT * 2;
  if (nw != ww || nh != wh)
    SDL_SetWindowSize(g_win, nw, nh);
}

/* ウィンドウを開く */
static int open_window(void) {
  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
    return 1;
  }
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
  g_win = SDL_CreateWindow("OneAlarm sim", SDL_WINDOWPOS_CENTERED,
                           SDL_WINDOWPOS_CENTERED, UI_WIDTH, UI_HEIGHT,
                           SDL_WINDOW_ALLOW_HIGHDPI);
  g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED);
  if (!g_win || !g_ren) {
    fprintf(stderr, "SDL window: %s\n", SDL_GetError());
    return 1;
  }
  fit_window();
  g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_RGB565,
                            SDL_TEXTUREACCESS_STREAMING, UI_WIDTH, UI_HEIGHT);
  return 0;
}

static void print_help(void) {
  puts("OneAlarm sim keys:\n"
       "  1 status   2 power-off dialog   3 setup dialog   4 setup screen\n"
       "  w Wi-Fi    q MQTT   (off -> connecting -> ok)\n"
       "  t time sync   a alarms\n"
       "  r ringing  p pause  n NFC required\n"
       "  l layout (buttons / classic). A is blue, B is gray around the screen\n"
       "  c clock and next alarm alignment (centered / left)\n"
       "  Esc quit");
}

/* OFF、試行中、接続済みの順に切り替える */
static ui_link_t next_link(ui_link_t l) {
  return l == UI_LINK_OK ? UI_LINK_OFF : (ui_link_t)(l + 1);
}

static int run_window(void) {
  if (open_window() != 0)
    return 1;
  static uint8_t buf[UI_WIDTH * UI_HEIGHT * 2];
  lv_display_t *disp = lv_display_create(UI_WIDTH, UI_HEIGHT);
  lv_display_set_flush_cb(disp, win_flush);
  lv_display_set_buffers(disp, buf, NULL, sizeof(buf),
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  ui_init();
  ui_set_layout(g_layout);
  ui_set_clock_centered(g_clock_centered);
  SDL_SetWindowTitle(g_win, g_layout == UI_LAYOUT_CLASSIC ? "OneAlarm sim - classic"
                                                          : "OneAlarm sim - buttons");
  print_help();

  ui_status_t st = {.time_synced = true, .wifi = UI_LINK_OK, .mqtt = UI_LINK_OK,
                    .alarm_count = 3, .next_alarm = "Mon 07:30"};
  view_t view = VIEW_STATUS;
  uint32_t confirm_until = 0;
  uint32_t last_draw = 0;

  for (;;) {
    bool dirty = false;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
      if (ev.type == SDL_QUIT)
        return 0;
      if (ev.type == SDL_WINDOWEVENT) {
        if (ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED ||
            ev.window.event == SDL_WINDOWEVENT_MOVED)
          /* Retinaと外部モニタの間を移動したときに大きさを合わせ直す */
          fit_window();
        present();
      }
      if (ev.type != SDL_KEYDOWN || ev.key.repeat)
        continue;
      uint32_t now = SDL_GetTicks();
      dirty = true;
      switch (ev.key.keysym.sym) {
      case SDLK_ESCAPE: return 0;
      case SDLK_1: view = VIEW_STATUS; break;
      case SDLK_2: view = VIEW_CONFIRM_OFF; confirm_until = now + 10000; break;
      case SDLK_3: view = VIEW_CONFIRM_SETUP; confirm_until = now + 10000; break;
      case SDLK_4: view = VIEW_SETUP; break;
      case SDLK_w: st.wifi = next_link(st.wifi); break;
      case SDLK_q: st.mqtt = next_link(st.mqtt); break;
      case SDLK_t: st.time_synced = !st.time_synced; break;
      case SDLK_a:
        st.alarm_count = st.alarm_count ? 0 : 3;
        st.next_alarm = st.alarm_count ? "Mon 07:30" : NULL;
        break;
      case SDLK_r: st.ringing = !st.ringing; break;
      case SDLK_p: st.muted = !st.muted; break;
      case SDLK_n: st.nfc_required = !st.nfc_required; break;
      case SDLK_c:
        g_clock_centered = !g_clock_centered;
        ui_set_clock_centered(g_clock_centered);
        break;
      case SDLK_l:
        g_layout = g_layout == UI_LAYOUT_CLASSIC ? UI_LAYOUT_BUTTONS : UI_LAYOUT_CLASSIC;
        ui_set_layout(g_layout);
        SDL_SetWindowTitle(g_win, g_layout == UI_LAYOUT_CLASSIC ? "OneAlarm sim - classic"
                                                                : "OneAlarm sim - buttons");
        /* 確認ダイアログの残り時間を作り直さないよう、表示中の画面のまま描き直す */
        break;
      default: dirty = false; break;
      }
    }

    uint32_t now = SDL_GetTicks();
    int remain = 0;
    if (view == VIEW_CONFIRM_OFF || view == VIEW_CONFIRM_SETUP) {
      if ((int32_t)(now - confirm_until) >= 0) {
        /* 実機と同じく、操作がなければキャンセルする */
        view = VIEW_STATUS;
        dirty = true;
      } else {
        remain = (int)((confirm_until - now + 999) / 1000);
      }
    }

    /* 実機のdrawUiと同じく500msごとに描画し直す。操作したときは即座に描画する */
    if (dirty || now - last_draw >= 500) {
      last_draw = now;
      fill_clock(&st);
      show(view, &st, remain);
    }
    uint32_t wait = lv_timer_handler();
    SDL_Delay(wait < 10 ? wait : 10);
  }
}

int main(int argc, char **argv) {
  lv_init();
  lv_tick_set_cb(tick_cb);
  if (argc >= 3 && strcmp(argv[1], "--shots") == 0)
    return run_shots(argv[2]);
  /* --zoom N、--classic、--left は順不同で指定できる。--classicは従来の配置、
   * --leftは時刻と次のアラームを従来の左寄せにして起動する */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--zoom") == 0 && i + 1 < argc) {
      g_zoom = atoi(argv[++i]);
      if (g_zoom < 1)
        g_zoom = 1;
    } else if (strcmp(argv[i], "--classic") == 0) {
      g_layout = UI_LAYOUT_CLASSIC;
    } else if (strcmp(argv[i], "--left") == 0) {
      g_clock_centered = false;
    }
  }
  return run_window();
}
