/*
 * 実機とシミュレーターで共通のLVGL設定
 *
 * ここに記載していない項目はLVGLの既定値になる。
 * 実機のArduinoビルドでは、~/Documents/Arduino/libraries/lv_conf.hからの
 * シンボリックリンク経由で読み込まれる。リンクはscripts/setup_lvgl.shで作成する。
 * シミュレーターでは、sim/CMakeLists.txtがLV_CONF_PATHでこのファイルを指定する。
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH 16

/* LVGL内部のヒープ。ウィジェット数が少ないため48KBで足りる */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (48 * 1024U)

#define LV_DEF_REFR_PERIOD 33

#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1

/* 使用するフォント。増やすとフラッシュの使用量が増えるため、必要な分だけ有効にする */
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_14

#define LV_USE_THEME_DEFAULT 1
#define LV_THEME_DEFAULT_DARK 1

/* シミュレーターでのみSDLドライバを有効にする */
#ifdef ONEALARM_SIM
#define LV_USE_SDL 1
#define LV_SDL_INCLUDE_PATH <SDL2/SDL.h>
#define LV_SDL_BUF_COUNT 1
#define LV_SDL_FULLSCREEN 0
#define LV_SDL_DIRECT_EXIT 1
#endif

#endif /* LV_CONF_H */
