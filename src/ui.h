#pragma once
#include <lvgl.h>

typedef enum { UI_SCREEN_MAIN, UI_SCREEN_COLOR, UI_SCREEN_PRESETS, UI_SCREEN_EFFECTS, UI_SCREEN_DEVICES } ui_screen_t;

void ui_init();
void ui_update();
void ui_set_bg_color(uint32_t hex);
void ui_set_brightness(int value);
void ui_set_speed_mode(bool enabled, int speed);
void ui_set_arc_color(uint8_t r, uint8_t g, uint8_t b);
void ui_set_touch(int x, int y, bool pressed);
void ui_set_wifi_status(const char *message);
void ui_show_wifi_connected();
void ui_set_device_status(const char *message);

ui_screen_t ui_current_screen();
void ui_goto_main();
void ui_goto_color();
void ui_goto_presets();
void ui_goto_effects();
void ui_goto_devices();
void ui_scan_devices();
void ui_scroll_devices(int delta);
void ui_select_device();
bool ui_device_selection_complete();

void ui_scroll_effects(int delta);
int  ui_get_effects_selection();

void ui_scroll_presets(int delta);
int  ui_get_presets_selection_id();