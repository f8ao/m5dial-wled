#include <Arduino.h>
#include <M5Dial.h>
#include <WiFi.h>
#include "ui.h"
#include "wled.h"

static const int BRIGHTNESS_STEP = 5;
static const int BRIGHTNESS_MIN  = 0;
static const int BRIGHTNESS_MAX  = 255;
static const int SPEED_STEP_PERCENT = 5;

// Map linear encoder position (0-255) to perceptual brightness for WLED.
// log curve: equal perceived steps across the full range.
static uint8_t perceptual_brightness(int linear) {
    if (linear <= 0)   return 0;
    if (linear >= 255) return 255;
    return (uint8_t)(255.0f * powf(linear / 255.0f, 1.7f));
}

static long  last_encoder   = 0;
static int   brightness     = 128;
static bool  speed_mode     = false;
static int   displayed_speed = -2;
static int   touch_x        = 0;
static int   touch_y        = 0;

// Display brightness fade
static float    disp_bri           = 128.0f;
static float    disp_bri_target    = 128.0f;
static float    disp_bri_start     = 128.0f;
static uint32_t disp_fade_start_ms = 0;
static const uint32_t DISP_FADE_MS = 300;

// Screen sleep after inactivity
static uint32_t last_activity_ms   = 0;
static bool     display_sleeping   = false;
static const uint32_t SLEEP_MS     = 60000;  // 1 minute
static bool     prev_pressed       = false;  // file-scope so sleep block can sync it
static bool     startup_connecting = false;
static uint32_t startup_started_ms = 0;
static const uint32_t STARTUP_CONNECT_TIMEOUT_MS = 10000;
static const uint32_t WIFI_RECOVERY_TIMEOUT_MS = 10000;
static const uint32_t WIFI_RECONNECT_INTERVAL_MS = 3000;
static const uint32_t WIFI_CHECK_INTERVAL_MS = 5000;
static uint32_t last_wifi_check_ms = 0;
static uint32_t last_wifi_reconnect_ms = 0;
static bool wifi_recovery_pending = false;
static uint32_t wifi_recovery_started_ms = 0;
static bool connection_alerted = false;
static const uint32_t MAIN_SCREEN_CONNECT_DELAY_MS = 1200;
static bool main_screen_after_connect_pending = false;
static uint32_t main_screen_after_connect_started_ms = 0;

static void beep_alert() {
    if (!M5Dial.Speaker.tone(4000, 100))
        Serial.println("[Alert] Failed to play beep");
}

static void request_wifi_reconnect(uint32_t now) {
    last_wifi_reconnect_ms = now;
    if (!WiFi.reconnect())
        Serial.println("[WiFi] Reconnect request failed");
}

static void retry_wifi_connection() {
    uint32_t now = millis();
    if (WiFi.status() == WL_CONNECTED ||
        now - last_wifi_reconnect_ms < WIFI_RECONNECT_INTERVAL_MS)
        return;

    request_wifi_reconnect(now);
}

static void check_wifi() {
    static int previous_status = -1;
    uint32_t now = millis();
    if (now - last_wifi_check_ms < WIFI_CHECK_INTERVAL_MS) return;
    last_wifi_check_ms = now;

    wl_status_t status = WiFi.status();
    int display_status = status == WL_CONNECTED ? 0
                       : status == WL_CONNECT_FAILED || status == WL_NO_SHIELD ? 2 : 1;
    if (display_status != previous_status) {
        if (display_status != 0 && previous_status <= 0 && !connection_alerted) {
            beep_alert();
            connection_alerted = true;
        }
        if (display_status == 0) {
            ui_set_wifi_status(nullptr);
            Serial.println("[WiFi] Connected");
            if (previous_status > 0) {
                ui_show_wifi_connected();
                if (!startup_connecting) {
                    wifi_recovery_pending = wled_recheck_after_wifi();
                    wifi_recovery_started_ms = now;
                    ui_scan_devices();
                }
            }
        } else if (display_status == 1) {
            wifi_recovery_pending = false;
            ui_set_wifi_status("WiFi Reconnecting...");
            Serial.println("[WiFi] Disconnected; reconnecting");
            request_wifi_reconnect(now);
        } else {
            wifi_recovery_pending = false;
            ui_set_wifi_status("Wi-Fi Connection Error");
            Serial.printf("[WiFi] Connection error: %d\n", (int)status);
            request_wifi_reconnect(now);
        }
        previous_status = display_status;
    }
    if (status == WL_CONNECTED && !wifi_recovery_pending &&
        ui_current_screen() == UI_SCREEN_DEVICES) {
        wled_scan_status_t scan_status;
        wled_get_scan_status(&scan_status);
        if (scan_status.state == WLED_SCAN_WIFI_DISCONNECTED)
            ui_set_device_status("Wi-Fi back... press on scan");
    }
}

static void check_main_connection_alert() {
    static bool was_wled_connected = false;
    bool wifi_connected = WiFi.status() == WL_CONNECTED;
    bool device_connected = wled_connected();
    if (device_connected && !was_wled_connected)
        beep_alert();
    was_wled_connected = device_connected;

    if (wifi_connected && device_connected) {
        connection_alerted = false;
        return;
    }

    if (ui_current_screen() == UI_SCREEN_MAIN && !connection_alerted) {
        beep_alert();
        connection_alerted = true;
    }
}

static void schedule_main_screen_after_connection() {
    if (main_screen_after_connect_pending) return;
    main_screen_after_connect_pending = true;
    main_screen_after_connect_started_ms = millis();
}

static void check_main_screen_after_connection() {
    if (!main_screen_after_connect_pending) return;
    if (!wled_connected()) {
        main_screen_after_connect_pending = false;
        return;
    }
    if (millis() - main_screen_after_connect_started_ms >= MAIN_SCREEN_CONNECT_DELAY_MS) {
        main_screen_after_connect_pending = false;
        ui_goto_main();
    }
}

static void check_scan_alert() {
    static uint32_t previous_revision = 0;
    wled_scan_status_t status;
    wled_get_scan_status(&status);
    if (status.revision == previous_revision) return;
    previous_revision = status.revision;
    if (status.state == WLED_SCAN_READY && status.count == 0 &&
        WiFi.status() == WL_CONNECTED)
        beep_alert();
}

static void check_wifi_recovery(bool any_activity) {
    if (!wifi_recovery_pending) return;
    if (wled_wifi_recheck_succeeded() && WiFi.status() == WL_CONNECTED) {
        if (!any_activity) {
            wifi_recovery_pending = false;
            schedule_main_screen_after_connection();
        }
    } else if (millis() - wifi_recovery_started_ms >= WIFI_RECOVERY_TIMEOUT_MS) {
        wifi_recovery_pending = false;
        Serial.println("[WLED] Reconnection check timed out");
    }
}

static void check_device_selection(bool any_activity) {
    if (!any_activity && ui_device_selection_complete() && wled_connected())
        schedule_main_screen_after_connection();
}

static void start_fade(float target) {
    disp_bri_start     = disp_bri;
    disp_bri_target    = target;
    disp_fade_start_ms = millis();
}

void setup() {
    auto cfg = M5.config();
    M5Dial.begin(cfg, true, false);
    Serial.begin(115200);
    M5Dial.Display.setBrightness(128);

    ui_init();
    ui_set_brightness(brightness);
    startup_connecting = wled_init();
    startup_started_ms = millis();
    ui_set_device_status(startup_connecting ? "Connecting..." : "Scanning...");
    if (!startup_connecting)
        ui_scan_devices();
    last_wifi_check_ms = millis() - WIFI_CHECK_INTERVAL_MS;
    last_wifi_reconnect_ms = millis();
    last_activity_ms = millis();
}

void loop() {
    M5Dial.update();
    retry_wifi_connection();
    check_main_connection_alert();
    check_wifi();
    check_scan_alert();

    // --- Read all inputs first ---
    long encoder     = M5Dial.Encoder.read();
    bool btn_pressed = M5Dial.BtnA.wasPressed();

    // Direct FT5x06 register read — bypasses Touch_Class 4ms throttle entirely.
    // FT5x06 at I2C address 0x38, port I2C_NUM_1 (M5Dial.In_I2C).
    // Registers: 0x02=touch count, 0x03=XH, 0x04=XL, 0x05=YH, 0x06=YL
    // Gate I2C read on INT pin (GPIO 14). The FT5x06 holds INT LOW for the
    // entire touch duration. When the finger lifts, INT goes HIGH but the IC
    // still returns count > 0 (stale register data). Without this gate,
    // now_pressed stays true after lift → prev_pressed stays true → rising_edge
    // never fires on the next press.
    bool now_pressed = false;
    static const int FT5_ADDR     = 0x38;
    static const int TOUCH_INT_PIN = 14;
    if (digitalRead(TOUCH_INT_PIN) == LOW) {
        uint8_t tbuf[5] = {};
        if (M5Dial.In_I2C.readRegister(FT5_ADDR, 0x02, tbuf, 5, 400000UL)) {
            uint8_t count = tbuf[0] & 0x0F;
            if (count > 0 && count <= 5) {
                now_pressed = true;
                touch_x = ((tbuf[1] & 0x0F) << 8) | tbuf[2];
                touch_y = ((tbuf[3] & 0x0F) << 8) | tbuf[4];
            }
        }
    }

    bool any_activity = (encoder != last_encoder) || btn_pressed || now_pressed;

    // --- Sleep / wake ---
    if (display_sleeping) {
        if (any_activity) {
            display_sleeping = false;
            last_activity_ms = millis();
            start_fade(wled_is_on() ? 128.0f : 20.0f);
        }
        // Consume inputs so they don't fire on the first awake frame
        last_encoder = encoder;
        prev_pressed = now_pressed;
        // Keep LVGL ticking and brightness animating while asleep, skip input processing
        if (disp_bri != disp_bri_target) {
            float t = (float)(millis() - disp_fade_start_ms) / DISP_FADE_MS;
            if (t >= 1.0f) disp_bri = disp_bri_target;
            else           disp_bri = disp_bri_start * powf(fmaxf(0.001f, disp_bri_target / disp_bri_start), t);
            M5Dial.Display.setBrightness((uint8_t)disp_bri);
        }
        ui_update();
        check_wifi_recovery(any_activity);
        check_device_selection(any_activity);
        return;
    }

    if (any_activity)
        last_activity_ms = millis();

    // --- Encoder → speed, brightness, or list scrolling ---
    if (encoder != last_encoder) {
        int delta = (encoder > last_encoder) ? 1 : -1;
        last_encoder = encoder;
        if (ui_current_screen() == UI_SCREEN_EFFECTS) {
            ui_scroll_effects(delta);
        } else if (ui_current_screen() == UI_SCREEN_PRESETS) {
            ui_scroll_presets(delta);
        } else if (ui_current_screen() == UI_SCREEN_DEVICES) {
            ui_scroll_devices(delta);
        } else if (ui_current_screen() == UI_SCREEN_MAIN && speed_mode) {
            if (!wled_adjust_speed_percent(delta * SPEED_STEP_PERCENT))
                Serial.println("[WLED] Speed unavailable; waiting for segment 0 state");
        } else {
            brightness = constrain(brightness + delta * BRIGHTNESS_STEP, BRIGHTNESS_MIN, BRIGHTNESS_MAX);
            ui_set_brightness(brightness);
            wled_set_brightness(perceptual_brightness(brightness));
        }
    }

    // --- Encoder button ---
    if (btn_pressed) {
        if (ui_current_screen() == UI_SCREEN_COLOR)
            ui_goto_main();
        else if (ui_current_screen() == UI_SCREEN_EFFECTS)
            wled_set_effect(ui_get_effects_selection());
        else if (ui_current_screen() == UI_SCREEN_PRESETS)
            wled_set_preset(ui_get_presets_selection_id());
        else if (ui_current_screen() == UI_SCREEN_DEVICES) {
            wifi_recovery_pending = false;
            ui_select_device();
        }
        else
            wled_toggle();
    }

    // --- Dim/restore display when WLED power state changes ---
    if (wled_on_changed())
        start_fade(wled_is_on() ? 128.0f : 20.0f);

    // --- Animate display brightness fade ---
    if (disp_bri != disp_bri_target) {
        float t = (float)(millis() - disp_fade_start_ms) / DISP_FADE_MS;
        if (t >= 1.0f) {
            disp_bri = disp_bri_target;
        } else {
            // Exponential interpolation — equal perceived brightness steps
            disp_bri = disp_bri_start * powf(fmaxf(0.001f, disp_bri_target / disp_bri_start), t);
        }
        M5Dial.Display.setBrightness((uint8_t)disp_bri);
    }

    // --- Sync arc color whenever WLED display color changes ---
    if (wled_color_changed()) {
        uint8_t r, g, b;
        wled_get_display_color(&r, &g, &b);
        ui_set_arc_color(r, g, b);
    }

    if (speed_mode) {
        int speed = wled_get_speed();
        if (speed != displayed_speed) {
            displayed_speed = speed;
            ui_set_speed_mode(true, speed);
        }
    }

    ui_update();
    ui_set_touch(touch_x, touch_y, now_pressed);

    bool rising_edge = now_pressed && !prev_pressed;
    prev_pressed = now_pressed;

    // --- Color wheel — runs every loop while touching so dragging works ---
    // Wheel center = display center (120,120), radius 94px (188/2).
    // Hue = angle, saturation = distance/radius, value always 100%.
    if (ui_current_screen() == UI_SCREEN_COLOR && now_pressed) {
        const float CX = 120.0f, CY = 120.0f, R = 94.0f;
        float dx = touch_x - CX, dy = touch_y - CY;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist <= R) {
            float hue = atan2f(dy, dx) * (180.0f / M_PI);
            if (hue < 0.0f) hue += 360.0f;
            float sat = dist / R;
            lv_color_t c = lv_color_hsv_to_rgb((uint16_t)hue, (uint8_t)(sat * 100.0f), 100);
            lv_color32_t c32; c32.full = lv_color_to32(c);
            wled_store_color(c32.ch.red, c32.ch.green, c32.ch.blue);
            wled_set_color();
        }
    }

    // --- Touch hit-testing on rising edge ---
    // Coordinate-based button handling — bypasses broken LVGL event routing.
    // Six buttons: two columns and three rows within the inner circle.
    // Back button on sub-screens: 90×35, bottom-mid, 20px up → (75–165, 185–220)
    if (rising_edge) {
        int px = touch_x, py = touch_y;
        switch (ui_current_screen()) {
            case UI_SCREEN_MAIN: {
                float tdx = px - 120.0f, tdy = py - 120.0f;
                if (tdx * tdx + tdy * tdy < 95.0f * 95.0f) {
                    if (tdy < -31.0f) {
                        if (tdx < 0) wled_set_white();
                        else {
                            wled_set_color();
                            ui_goto_color();
                        }
                    } else if (tdy < 31.0f) {
                        if (tdx < 0) ui_goto_presets();
                        else ui_goto_effects();
                    } else if (tdx < 0) {
                        ui_goto_devices();
                    } else {
                        speed_mode = !speed_mode;
                        displayed_speed = speed_mode ? wled_get_speed() : -2;
                        ui_set_speed_mode(speed_mode, displayed_speed);
                    }
                }
                break;
            }
            case UI_SCREEN_COLOR:
                break;  // BtnA handles back; no touch-based back button
            case UI_SCREEN_DEVICES:
                if (py >= 180 && py <= 209) {
                    if (px >= 31 && px <= 88) {
                        startup_connecting = false;
                        wifi_recovery_pending = false;
                        ui_goto_main();
                    } else if (px >= 91 && px <= 148) {
                        startup_connecting = false;
                        ui_scan_devices();
                    } else if (px >= 151 && px <= 208) {
                        wifi_recovery_pending = false;
                        ui_select_device();
                    }
                }
                break;
            default:
                if (px >= 75 && px <= 165 && py >= 185 && py <= 220)
                    ui_goto_main();
                break;
        }
    }

    if (startup_connecting) {
        if (ui_current_screen() != UI_SCREEN_DEVICES) {
            startup_connecting = false;
        } else if (WiFi.status() == WL_CONNECTED && wled_connected()) {
            startup_connecting = false;
            schedule_main_screen_after_connection();
        } else if (millis() - startup_started_ms >= STARTUP_CONNECT_TIMEOUT_MS) {
            startup_connecting = false;
            ui_scan_devices();
        }
    }

    check_wifi_recovery(any_activity);
    check_device_selection(any_activity);
    check_main_screen_after_connection();

    // --- Sleep timeout ---
    if (millis() - last_activity_ms > SLEEP_MS) {
        display_sleeping = true;
        start_fade(0.0f);
    }
}