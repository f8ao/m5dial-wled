#pragma once
#include <stddef.h>
#include <stdint.h>

static const int WLED_MAX_DEVICES = 100;

enum wled_scan_state_t {
    WLED_SCAN_IDLE, WLED_SCAN_RUNNING, WLED_SCAN_READY,
    WLED_SCAN_SELECTING, WLED_SCAN_SELECTED, WLED_SCAN_ERROR,
    WLED_SCAN_WIFI_DISCONNECTED
};

struct wled_device_t {
    char name[64];
    char address[16];
    uint16_t port;
};

struct wled_scan_result_t {
    wled_scan_state_t state;
    int count;
    wled_device_t devices[WLED_MAX_DEVICES];
    char message[64];
    uint32_t revision;
};

struct wled_scan_status_t {
    wled_scan_state_t state;
    int count;
    uint32_t revision;
    char message[64];
};

bool wled_start_scan();
bool wled_select_device(int index);
void wled_get_scan_status(wled_scan_status_t *status);
bool wled_get_scan_device(int index, wled_device_t *device);

bool wled_init();
bool wled_connected();
bool wled_get_connected_device_name(char *name, size_t size);
int wled_get_connected_device_index();
bool wled_recheck_after_wifi();
bool wled_wifi_recheck_succeeded();
void wled_toggle();
void wled_set_brightness(uint8_t brightness);

inline int speed_to_percent(int speed) {
    return (speed * 100 + 127) / 255;
}

inline int adjust_speed_percent(int speed, int delta) {
    int percent = speed_to_percent(speed) + delta;
    if (percent < 10) percent = 10;
    if (percent > 100) percent = 100;
    return (percent * 255 + 50) / 100;
}

int wled_get_speed();
bool wled_adjust_speed_percent(int delta);
void wled_set_power(bool on);
void wled_send_raw(const char *json);
void wled_set_white();
void wled_set_color();
void wled_store_color(uint8_t r, uint8_t g, uint8_t b);
bool wled_color_changed();
void wled_get_display_color(uint8_t *r, uint8_t *g, uint8_t *b);
bool wled_is_on();
bool wled_on_changed();

// Effects list — fetched from WLED on boot
void        wled_fetch_effects();
int         wled_get_effects_count();
void        wled_get_effect_name(int index, char *name, size_t size);
int         wled_get_current_fx();
void        wled_set_effect(int fx_index);

// Presets list — fetched from WLED on boot
void        wled_fetch_presets();
int         wled_get_presets_count();
void        wled_get_preset_name(int index, char *name, size_t size);
int         wled_get_preset_id(int index);
int         wled_get_current_ps();
void        wled_set_preset(int preset_id);