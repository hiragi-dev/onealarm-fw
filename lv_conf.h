/*
 * LVGL 設定 (実機とシミュレーターで共通)
 *
 * ここに書いていない項目は LVGL の既定値になる。
 * 実機 (Arduino) では ~/Documents/Arduino/libraries/lv_conf.h からの
 * シンボリックリンク経由で読まれる (scripts/setup_lvgl.sh が作る)。
 * シミュレーターでは sim/CMakeLists.txt が LV_CONF_PATH でこのファイルを指す。
 */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH 16

/* LVGL 内部のヒープ。ウィジェット数が少ないので 48KB で足りる */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (48 * 1024U)

#define LV_DEF_REFR_PERIOD 33

#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1

/* 使うフォント。増やすとフラッシュを食うので必要な分だけ */
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_40 1
#define LV_FONT_DEFAULT &lv_font_montserrat_14

#define LV_USE_THEME_DEFAULT 1
#define LV_THEME_DEFAULT_DARK 1

/* シミュレーターだけ SDL ドライバを有効にする */
#ifdef ONEALARM_SIM
#define LV_USE_SDL 1
#define LV_SDL_INCLUDE_PATH <SDL2/SDL.h>
#define LV_SDL_BUF_COUNT 1
#define LV_SDL_FULLSCREEN 0
#define LV_SDL_DIRECT_EXIT 1
#endif

#endif /* LV_CONF_H */
