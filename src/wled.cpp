#include "wled.h"
#include "secrets.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <cJSON.h>

static WebSocketsClient ws;
static volatile bool ws_connected    = false;
static volatile int  pending_bri     = -1;
static int pending_speed = -1;
static int current_speed = -1;
static volatile bool pending_toggle  = false;
static char          pending_raw[128] = {0};
static volatile bool has_pending_raw  = false;
static TaskHandle_t  wled_task_handle = NULL;
static portMUX_TYPE data_lock = portMUX_INITIALIZER_UNLOCKED;
static wled_scan_result_t scan_result = {};
static int scan_working_count = 0;
static bool scan_requested = false;
static bool select_requested = false;
static bool wifi_recheck_requested = false;
static bool wifi_recheck_waiting = false;
static bool wifi_recheck_connected = false;
static bool wifi_recheck_reload = false;
static wled_device_t selected_device = {};
static char active_host[128] = {};
static char active_device_name[64] = {};
static uint16_t active_port = 80;
static const uint8_t WIFI_CONNECT_ATTEMPTS = 6;
static const uint32_t WIFI_CONNECT_RETRY_INTERVAL_MS = 500;
static const uint32_t DISCOVERY_TIMEOUT_MS = 10000;
static const uint32_t DISCOVERY_RESOLVE_TIMEOUT_MS = 2000;
static const uint32_t DISCOVERY_HTTP_TIMEOUT_MS = 5000;

static void set_scan_state(wled_scan_state_t state, const char *message) {
    portENTER_CRITICAL(&data_lock);
    scan_result.state = state;
    strlcpy(scan_result.message, message, sizeof(scan_result.message));
    scan_result.revision++;
    portEXIT_CRITICAL(&data_lock);
}

bool wled_start_scan() {
    portENTER_CRITICAL(&data_lock);
    TaskHandle_t task = wled_task_handle;
    bool available = task && scan_result.state != WLED_SCAN_RUNNING &&
                     scan_result.state != WLED_SCAN_SELECTING;
    if (available) {
        scan_requested = true;
        scan_result.count = 0;
        scan_working_count = 0;
        scan_result.state = WLED_SCAN_RUNNING;
        strlcpy(scan_result.message, "Scanning...", sizeof(scan_result.message));
        scan_result.revision++;
    } else if (!task) {
        scan_result.state = WLED_SCAN_ERROR;
        strlcpy(scan_result.message, "WLED task unavailable", sizeof(scan_result.message));
        scan_result.revision++;
    }
    portEXIT_CRITICAL(&data_lock);
    if (available) xTaskNotify(task, 0, eNoAction);
    return available;
}

bool wled_select_device(int index) {
    portENTER_CRITICAL(&data_lock);
    bool available = scan_result.state == WLED_SCAN_READY &&
                     index >= 0 && index < scan_result.count;
    if (available) {
        selected_device = scan_result.devices[index];
        select_requested = true;
        scan_result.state = WLED_SCAN_SELECTING;
        strlcpy(scan_result.message, "Connecting...", sizeof(scan_result.message));
        scan_result.revision++;
    }
    portEXIT_CRITICAL(&data_lock);
    if (available) xTaskNotify(wled_task_handle, 0, eNoAction);
    return available;
}

void wled_get_scan_status(wled_scan_status_t *status) {
    portENTER_CRITICAL(&data_lock);
    status->state = scan_result.state;
    status->count = scan_result.count;
    status->revision = scan_result.revision;
    strlcpy(status->message, scan_result.message, sizeof(status->message));
    portEXIT_CRITICAL(&data_lock);
}

bool wled_get_scan_device(int index, wled_device_t *device) {
    portENTER_CRITICAL(&data_lock);
    bool available = device && index >= 0 && index < scan_result.count;
    if (available) *device = scan_result.devices[index];
    portEXIT_CRITICAL(&data_lock);
    return available;
}

bool wled_recheck_after_wifi() {
    portENTER_CRITICAL(&data_lock);
    TaskHandle_t task = wled_task_handle;
    bool available = task && active_host[0] && scan_result.state != WLED_SCAN_SELECTING;
    if (available) {
        wifi_recheck_requested = true;
        wifi_recheck_waiting = false;
        wifi_recheck_connected = false;
    }
    portEXIT_CRITICAL(&data_lock);
    if (available) xTaskNotify(task, 0, eNoAction);
    return available;
}

bool wled_wifi_recheck_succeeded() {
    portENTER_CRITICAL(&data_lock);
    bool connected = wifi_recheck_connected && ws_connected;
    portEXIT_CRITICAL(&data_lock);
    return connected;
}

static const mdns_ip_addr_t *find_ipv4_address(const mdns_ip_addr_t *address) {
    while (address && address->addr.type != MDNS_IP_PROTOCOL_V4) address = address->next;
    return address;
}

static bool resolve_wled_service(const mdns_result_t *item, wled_device_t &device) {
    mdns_result_t *resolved = nullptr;
    const mdns_result_t *details = item;
    const mdns_ip_addr_t *item_address = find_ipv4_address(item->addr);
    bool needs_service_lookup = !item->port ||
                                (!item_address && (!item->hostname || !item->hostname[0]));
    if (needs_service_lookup && item->instance_name && item->instance_name[0]) {
        esp_err_t error = mdns_query_srv(item->instance_name, "_wled", "_tcp",
                                         DISCOVERY_RESOLVE_TIMEOUT_MS, &resolved);
        if (error == ESP_OK && resolved)
            details = resolved;
        else
            Serial.printf("[WLED] Could not resolve service %s (%s)\n",
                          item->instance_name, esp_err_to_name(error));
    }

    uint16_t port = details->port ? details->port : item->port;
    const char *hostname = details->hostname && details->hostname[0] ? details->hostname : item->hostname;
    const mdns_ip_addr_t *address = find_ipv4_address(details->addr);
    if (!address) address = item_address;
    esp_ip4_addr_t ip = {};
    if (address) {
        ip = address->addr.u_addr.ip4;
    } else if (hostname && hostname[0]) {
        esp_err_t error = mdns_query_a(hostname, DISCOVERY_RESOLVE_TIMEOUT_MS, &ip);
        if (error != ESP_OK)
            Serial.printf("[WLED] Could not resolve host %s (%s)\n", hostname, esp_err_to_name(error));
    }

    bool valid = port != 0 && ip.addr != 0;
    if (valid) {
        String address_string = IPAddress(ip.addr).toString();
        const char *name = item->instance_name && item->instance_name[0] ? item->instance_name
                         : hostname && hostname[0] ? hostname : address_string.c_str();
        strlcpy(device.name, name, sizeof(device.name));
        strlcpy(device.address, address_string.c_str(), sizeof(device.address));
        device.port = port;
    } else {
        Serial.printf("[WLED] Skipping unresolved service %s\n",
                      item->instance_name ? item->instance_name : "(unnamed)");
    }
    if (resolved) mdns_query_results_free(resolved);
    return valid;
}

static bool has_numeric_xml_element(const String &xml, const char *opening_tag,
                                    const char *closing_tag, int content_start,
                                    int root_end) {
    int tag_start = xml.indexOf(opening_tag, content_start);
    if (tag_start < 0) return false;
    int value_start = tag_start + strlen(opening_tag);
    int value_end = xml.indexOf(closing_tag, value_start);
    if (value_end <= value_start || value_end >= root_end) return false;
    for (int i = value_start; i < value_end; i++) {
        char value = xml.charAt(i);
        if (value < '0' || value > '9') return false;
    }
    return true;
}

static bool is_wled_xml_response(const String &xml) {
    int root_start = 0;
    while (root_start < xml.length() &&
           (xml[root_start] == ' ' || xml[root_start] == '\t' ||
            xml[root_start] == '\r' || xml[root_start] == '\n'))
        root_start++;

    if (xml.startsWith("<?xml", root_start)) {
        int declaration_end = xml.indexOf("?>", root_start);
        if (declaration_end < 0) return false;
        root_start = declaration_end + 2;
        while (root_start < xml.length() &&
               (xml[root_start] == ' ' || xml[root_start] == '\t' ||
                xml[root_start] == '\r' || xml[root_start] == '\n'))
            root_start++;
    }

    if (!xml.startsWith("<vs>", root_start)) return false;
    int root_end = xml.indexOf("</vs>", root_start + 4);
    if (root_end < 0) return false;

    int document_end = root_end + 5;
    while (document_end < xml.length() &&
           (xml[document_end] == ' ' || xml[document_end] == '\t' ||
            xml[document_end] == '\r' || xml[document_end] == '\n'))
        document_end++;

    return document_end == xml.length() &&
           has_numeric_xml_element(xml, "<ac>", "</ac>", root_start + 4, root_end) &&
           has_numeric_xml_element(xml, "<fx>", "</fx>", root_start + 4, root_end);
}

static bool is_wled_api_available(const wled_device_t &device) {
    char url[64];
    snprintf(url, sizeof(url), "http://%s:%u/win", device.address, device.port);

    HTTPClient http;
    http.setConnectTimeout(DISCOVERY_HTTP_TIMEOUT_MS);
    http.setTimeout(DISCOVERY_HTTP_TIMEOUT_MS);
    if (!http.begin(url)) {
        Serial.printf("[WLED] Could not query discovery candidate %s:%u\n",
                      device.address, device.port);
        return false;
    }

    int code = http.GET();
    if (code < 200 || code >= 300) {
        http.end();
        Serial.printf("[WLED] API check failed for %s:%u (%d)\n",
                      device.address, device.port, code);
        return false;
    }

    String response = http.getString();
    http.end();
    if (!is_wled_xml_response(response)) {
        Serial.printf("[WLED] Invalid WLED XML response from %s:%u\n",
                      device.address, device.port);
        return false;
    }
    return true;
}

static bool is_duplicate_device(const wled_scan_result_t &result, const wled_device_t &device) {
    for (int i = 0; i < scan_working_count; i++) {
        if (strcmp(device.address, result.devices[i].address) == 0 &&
            device.port == result.devices[i].port)
            return true;
    }
    return false;
}

static bool scan_wled_devices(wled_scan_result_t &result) {
    mdns_result_t *found = nullptr;
    esp_err_t error = mdns_query_ptr("_wled", "_tcp", DISCOVERY_TIMEOUT_MS, WLED_MAX_DEVICES, &found);
    if (error != ESP_OK) {
        Serial.printf("[WLED] mDNS query failed: %s\n", esp_err_to_name(error));
        if (found) mdns_query_results_free(found);
        return false;
    }

    for (mdns_result_t *item = found; item && scan_working_count < WLED_MAX_DEVICES &&
         WiFi.status() == WL_CONNECTED; item = item->next) {
        wled_device_t device = {};
        if (!resolve_wled_service(item, device)) continue;
        if (is_duplicate_device(result, device) || !is_wled_api_available(device)) continue;
        result.devices[scan_working_count++] = device;
    }
    if (found) mdns_query_results_free(found);
    return true;
}

static void scan_devices() {
    if (WiFi.status() != WL_CONNECTED) {
        set_scan_state(WLED_SCAN_WIFI_DISCONNECTED, "Wi-Fi disconnected");
        return;
    }
    static bool mdns_started = false;
    if (!mdns_started) {
        if (!MDNS.begin("m5dial-wled")) {
            Serial.println("[WLED] mDNS initialization failed");
            if (WiFi.status() != WL_CONNECTED)
                set_scan_state(WLED_SCAN_WIFI_DISCONNECTED, "Wi-Fi disconnected");
            else
                set_scan_state(WLED_SCAN_ERROR, "mDNS failed");
            return;
        }
        mdns_started = true;
    }
    bool query_ok = scan_wled_devices(scan_result);
    if (WiFi.status() != WL_CONNECTED) {
        portENTER_CRITICAL(&data_lock);
        scan_result.count = 0;
        scan_working_count = 0;
        portEXIT_CRITICAL(&data_lock);
        set_scan_state(WLED_SCAN_WIFI_DISCONNECTED, "Wi-Fi disconnected");
        return;
    }
    if (!query_ok) {
        set_scan_state(WLED_SCAN_ERROR, "Discovery failed");
        return;
    }
    portENTER_CRITICAL(&data_lock);
    scan_result.count = scan_working_count;
    scan_result.state = WLED_SCAN_READY;
    strlcpy(scan_result.message, scan_working_count ? "Turn dial, press to select" : "No WLED devices found",
            sizeof(scan_result.message));
    scan_result.revision++;
    portEXIT_CRITICAL(&data_lock);
    Serial.printf("[WLED] Discovery found %d devices\n", scan_working_count);
}

// Last-used RGB color (used by wled_set_color to restore at full value).
// Default: warm amber. Updated by wled_store_color() when user picks a color.
static uint8_t stored_r = 255, stored_g = 100, stored_b = 0;

// Current display color for the UI arc — tracks what the LEDs are actually showing.
// White mode uses warm white (0xFFEECC). Updated by set_white/set_color and WebSocket sync.
static volatile uint8_t display_r = 255, display_g = 238, display_b = 204;
static volatile bool     color_dirty = true;  // true on boot so arc initialises

// Effects list — fetched from WLED on boot via HTTP /json/effects
#define MAX_EFFECTS          200
#define MAX_EFFECT_NAME_LEN   32
static char effect_storage[MAX_EFFECTS][MAX_EFFECT_NAME_LEN];
static int  effect_count = 0;
static volatile int current_fx = 0;

// Presets list — fetched from WLED on boot via HTTP /json/presets
#define MAX_PRESETS          50
#define MAX_PRESET_NAME_LEN  32
static char preset_storage[MAX_PRESETS][MAX_PRESET_NAME_LEN];
static int  preset_ids[MAX_PRESETS];
static int  preset_count = 0;
static volatile int current_ps = -1;

// On/off state — parsed from WebSocket state messages
static volatile bool wled_on_state = true;
static volatile bool on_dirty      = true;  // true on boot so UI initialises

static void ws_event(WStype_t type, uint8_t *payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED:
            portENTER_CRITICAL(&data_lock);
            ws_connected = true;
            if (wifi_recheck_waiting) {
                wifi_recheck_connected = true;
                wifi_recheck_waiting = false;
                wifi_recheck_reload = true;
            }
            portEXIT_CRITICAL(&data_lock);
            Serial.println("[WLED] WebSocket connected");
            break;
        case WStype_DISCONNECTED:
            portENTER_CRITICAL(&data_lock);
            ws_connected = false;
            current_speed = -1;
            pending_speed = -1;
            portEXIT_CRITICAL(&data_lock);
            Serial.println("[WLED] WebSocket disconnected");
            break;
        case WStype_TEXT: {
            // WLED broadcasts state JSON on connect and after each change.
            const char *msg = (char *)payload;

            cJSON *root = cJSON_ParseWithLength(msg, length);
            if (root) {
                const cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
                if (!cJSON_IsObject(state)) state = root;
                const cJSON *segments = cJSON_GetObjectItemCaseSensitive(state, "seg");
                const cJSON *segment = nullptr;
                int index = 0;
                cJSON_ArrayForEach(segment, segments) {
                    const cJSON *id = cJSON_GetObjectItemCaseSensitive(segment, "id");
                    const cJSON *speed = cJSON_GetObjectItemCaseSensitive(segment, "sx");
                    bool segment_zero = id ? cJSON_IsNumber(id) && id->valuedouble == 0
                                           : index == 0;
                    if (segment_zero &&
                        cJSON_IsNumber(speed) && speed->valuedouble == speed->valueint &&
                        speed->valueint >= 0 && speed->valueint <= 255) {
                        portENTER_CRITICAL(&data_lock);
                        if (pending_speed < 0) current_speed = speed->valueint;
                        portEXIT_CRITICAL(&data_lock);
                        break;
                    }
                    index++;
                }
                cJSON_Delete(root);
            } else {
                Serial.println("[WLED] Invalid WebSocket JSON");
            }

            // Parse "col":[[r,g,b,w],...] from segment 0.
            const char *p = strstr(msg, "\"col\":[[");
            if (p) {
                int r, g, b, w = 0;
                int n = sscanf(p, "\"col\":[[%d,%d,%d,%d", &r, &g, &b, &w);
                if (n >= 3) {
                    if (r | g | b) {
                        // Color mode — remember hue and set display to full-value color
                        stored_r = r; stored_g = g; stored_b = b;
                        uint8_t m = max(r, max(g, b));
                        display_r = (m > 0) ? r * 255 / m : 0;
                        display_g = (m > 0) ? g * 255 / m : 0;
                        display_b = (m > 0) ? b * 255 / m : 0;
                        Serial.printf("[WLED] color synced: %d,%d,%d\n", r, g, b);
                    } else if (w > 0) {
                        // White mode — arc shows warm white
                        display_r = 255; display_g = 238; display_b = 204;
                    }
                    color_dirty = true;
                }
            }

            // Parse current effect index "fx": from segment 0.
            const char *fx_p = strstr(msg, "\"fx\":");
            if (fx_p) {
                int fx;
                if (sscanf(fx_p, "\"fx\":%d", &fx) == 1)
                    current_fx = fx;
            }

            // Parse current preset "ps": from top-level state.
            const char *ps_p = strstr(msg, "\"ps\":");
            if (ps_p) {
                int ps;
                if (sscanf(ps_p, "\"ps\":%d", &ps) == 1)
                    current_ps = ps;
            }

            // Parse on/off state "on": from top-level state.
            const char *on_p = strstr(msg, "\"on\":");
            if (on_p) {
                bool was = wled_on_state;
                if      (strncmp(on_p + 5, "true",  4) == 0) wled_on_state = true;
                else if (strncmp(on_p + 5, "false", 5) == 0) wled_on_state = false;
                if (wled_on_state != was) {
                    on_dirty = true;
                    Serial.printf("[WLED] on_changed: on=%d\n", wled_on_state ? 1 : 0);
                }
            }
            break;
        }
        default:
            break;
    }
}

static void ws_send(const char *msg) {
    if (wled_connected()) {
        ws.sendTXT(msg);
        Serial.printf("[WLED] sent: %s\n", msg);
    }
}

static void wled_task(void *param) {
    ws.onEvent(ws_event);
    ws.setReconnectInterval(3000);
    if (active_host[0]) ws.begin(active_host, active_port, "/ws");

    uint32_t last_sent_ms = 0;
    uint32_t selection_started_ms = 0;
    bool selection_pending = false;
    char previous_host[sizeof(active_host)] = {};
    char previous_name[sizeof(active_device_name)] = {};
    uint16_t previous_port = 80;

    while (true) {
        if (active_host[0]) ws.loop();
        if (wifi_recheck_reload) {
            wifi_recheck_reload = false;
            wled_fetch_effects();
            wled_fetch_presets();
        }

        // Wait for notification, then flush pending commands — rate-limited to 20Hz
        xTaskNotifyWait(0, 0, NULL, pdMS_TO_TICKS(10));

        portENTER_CRITICAL(&data_lock);
        bool do_scan = scan_requested;
        bool do_select = select_requested;
        bool do_wifi_recheck = wifi_recheck_requested;
        wled_device_t device = selected_device;
        scan_requested = false;
        select_requested = false;
        wifi_recheck_requested = false;
        portEXIT_CRITICAL(&data_lock);

        if (do_wifi_recheck && !do_select && active_host[0]) {
            ws.disconnect();
            portENTER_CRITICAL(&data_lock);
            ws_connected = false;
            wifi_recheck_waiting = true;
            portEXIT_CRITICAL(&data_lock);
            ws.begin(active_host, active_port, "/ws");
        }
        if (do_scan) scan_devices();
        if (do_select) {
            strlcpy(previous_host, active_host, sizeof(previous_host));
            strlcpy(previous_name, active_device_name, sizeof(previous_name));
            previous_port = active_port;
            if (active_host[0]) ws.disconnect();
            pending_toggle = false;
            pending_bri = -1;
            has_pending_raw = false;
            portENTER_CRITICAL(&data_lock);
            ws_connected = false;
            current_speed = -1;
            pending_speed = -1;
            effect_count = 0;
            preset_count = 0;
            wifi_recheck_waiting = false;
            wifi_recheck_connected = false;
            portEXIT_CRITICAL(&data_lock);
            portENTER_CRITICAL(&data_lock);
            strlcpy(active_host, device.address, sizeof(active_host));
            strlcpy(active_device_name, device.name, sizeof(active_device_name));
            active_port = device.port;
            portEXIT_CRITICAL(&data_lock);
            current_fx = 0;
            current_ps = -1;
            ws.begin(active_host, active_port, "/ws");
            wled_fetch_effects();
            wled_fetch_presets();
            selection_started_ms = millis();
            selection_pending = true;
        }
        if (selection_pending && wled_connected()) {
            Preferences prefs;
            bool saved = prefs.begin("wled-target", false);
            if (saved) {
                char endpoint[sizeof(active_host) + 8];
                snprintf(endpoint, sizeof(endpoint), "%s:%u", active_host, active_port);
                saved = prefs.putString("endpoint", endpoint) > 0;
                if (saved) {
                    if (prefs.putString("name", device.name) <= 0 ||
                        prefs.putString("name_host", device.address) <= 0)
                        Serial.println("[WLED] Failed to save device name");
                }
                prefs.end();
            }
            if (saved) set_scan_state(WLED_SCAN_SELECTED, "Connected and saved");
            else {
                Serial.println("[WLED] Failed to save selected device");
                set_scan_state(WLED_SCAN_ERROR, "Connected; save failed");
            }
            selection_pending = false;
        } else if (selection_pending && millis() - selection_started_ms >= 15000) {
            selection_pending = false;
            ws.disconnect();
            portENTER_CRITICAL(&data_lock);
            ws_connected = false;
            strlcpy(active_host, previous_host, sizeof(active_host));
            strlcpy(active_device_name, previous_name, sizeof(active_device_name));
            active_port = previous_port;
            portEXIT_CRITICAL(&data_lock);
            if (active_host[0]) {
                ws.begin(active_host, active_port, "/ws");
                wled_fetch_effects();
                wled_fetch_presets();
                set_scan_state(WLED_SCAN_ERROR, "Connection failed");
            } else {
                set_scan_state(WLED_SCAN_ERROR, "Connection timed out");
            }
        }

        portENTER_CRITICAL(&data_lock);
        bool has_speed = pending_speed >= 0;
        portEXIT_CRITICAL(&data_lock);
        bool has_work = pending_toggle || pending_bri >= 0 || has_pending_raw || has_speed;
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        if (has_work && (now_ms - last_sent_ms) >= 100) {
            bool tog = pending_toggle;
            int  bri = pending_bri;
            pending_toggle = false;
            pending_bri    = -1;
            portENTER_CRITICAL(&data_lock);
            int speed = pending_speed;
            pending_speed = -1;
            portEXIT_CRITICAL(&data_lock);

            if (tog) ws_send("{\"on\":\"t\"}");
            if (bri >= 0) {
                char msg[32];
                snprintf(msg, sizeof(msg), "{\"bri\":%d,\"transition\":0}", bri);
                ws_send(msg);
            }
            if (has_pending_raw) {
                ws_send(pending_raw);
                has_pending_raw = false;
            }
            if (speed >= 0) {
                char msg[48];
                snprintf(msg, sizeof(msg), "{\"seg\":[{\"id\":0,\"sx\":%d}]}", speed);
                ws_send(msg);
            }
            last_sent_ms = now_ms;
        }
    }
}

void wled_fetch_effects() {
    HTTPClient http;
    char url[192];
    snprintf(url, sizeof(url), "http://%s:%u/json/effects", active_host, active_port);
    portENTER_CRITICAL(&data_lock);
    effect_count = 0;
    portEXIT_CRITICAL(&data_lock);
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    http.begin(url);
    int code = http.GET();
    if (code == 200) {
        String body = http.getString();
        const char *p = body.c_str();
        // Response is a bare JSON array: ["Solid","Blink",...].
        // Walk all quoted strings — the only strings in this response are effect names.
        int count = 0;
        while ((p = strchr(p, '"')) != NULL && count < MAX_EFFECTS) {
            p++;  // skip opening quote
            const char *end = strchr(p, '"');
            if (!end) break;
            int len = end - p;
            if (len >= MAX_EFFECT_NAME_LEN) len = MAX_EFFECT_NAME_LEN - 1;
            portENTER_CRITICAL(&data_lock);
            memcpy(effect_storage[count], p, len);
            effect_storage[count][len] = '\0';
            effect_count = ++count;
            portEXIT_CRITICAL(&data_lock);
            p = end + 1;
        }
        Serial.printf("[WLED] Loaded %d effects\n", effect_count);
    } else {
        Serial.printf("[WLED] Effects fetch failed: %d\n", code);
    }
    http.end();
}

int wled_get_effects_count() {
    portENTER_CRITICAL(&data_lock);
    int count = effect_count;
    portEXIT_CRITICAL(&data_lock);
    return count;
}

void wled_get_effect_name(int index, char *name, size_t size) {
    portENTER_CRITICAL(&data_lock);
    strlcpy(name, index >= 0 && index < effect_count ? effect_storage[index] : "", size);
    portEXIT_CRITICAL(&data_lock);
}

int wled_get_current_fx() { return current_fx; }

void wled_set_effect(int fx_index) {
    char msg[32];
    snprintf(msg, sizeof(msg), "{\"seg\":[{\"fx\":%d}]}", fx_index);
    wled_send_raw(msg);
}

void wled_fetch_presets() {
    // Correct endpoint is /presets.json (not /json/presets which returns error:4).
    // Format: {"0":{},"1":{...,"seg":[{"n":"",..."col":...}],"n":"White"},...}
    // Preset objects contain nested segment objects with their own "n":"" fields.
    // A depth-tracking forward parser distinguishes top-level "n" (depth 1) from
    // segment "n" (depth 2+), avoiding false matches from the backward-scan approach.
    HTTPClient http;
    char url[192];
    snprintf(url, sizeof(url), "http://%s:%u/presets.json", active_host, active_port);
    portENTER_CRITICAL(&data_lock);
    preset_count = 0;
    portEXIT_CRITICAL(&data_lock);
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    http.begin(url);
    int code = http.GET();
    if (code == 200) {
        String body = http.getString();
        const char *p = body.c_str();
        int count = 0;

        while (*p && count < MAX_PRESETS) {
            // Find a numeric string key at the top level: '"' DIGITS '"' ':' '{'
            if (*p != '"') { p++; continue; }
            p++;
            if (*p < '0' || *p > '9') { continue; }

            const char *id_start = p;
            while (*p >= '0' && *p <= '9') p++;
            if (*p != '"' || *(p+1) != ':' || *(p+2) != '{') continue;

            int preset_id = atoi(id_start);
            p += 3;  // skip '":{'

            // Scan the preset object with depth tracking.
            // Extract "n":"VALUE" only at depth 1 (top level of preset object).
            // Any other string or nested {/} is skipped properly.
            int depth = 1;
            while (*p && depth > 0) {
                if (*p == '"') {
                    if (depth == 1 && strncmp(p, "\"n\":\"", 5) == 0) {
                        // Preset name at top level — extract it
                        const char *ns = p + 5;
                        const char *ne = ns;
                        while (*ne && *ne != '"') ne++;
                        if (ne > ns) {  // skip empty names (segment "n":"")
                            int len = ne - ns;
                            if (len >= MAX_PRESET_NAME_LEN) len = MAX_PRESET_NAME_LEN - 1;
                            portENTER_CRITICAL(&data_lock);
                            memcpy(preset_storage[count], ns, len);
                            preset_storage[count][len] = '\0';
                            preset_ids[count] = preset_id;
                            preset_count = ++count;
                            portEXIT_CRITICAL(&data_lock);
                        }
                        p = *ne ? ne + 1 : ne;
                    } else {
                        // Skip string (key or value we don't need)
                        p++;
                        while (*p && *p != '"') { if (*p == '\\') p++; p++; }
                        if (*p) p++;
                    }
                } else if (*p == '{') { depth++; p++; }
                  else if (*p == '}') { depth--; p++; }
                  else                { p++; }
            }
        }
        Serial.printf("[WLED] Loaded %d presets\n", preset_count);
    } else {
        Serial.printf("[WLED] Presets fetch failed: %d\n", code);
    }
    http.end();
}

int wled_get_presets_count() {
    portENTER_CRITICAL(&data_lock);
    int count = preset_count;
    portEXIT_CRITICAL(&data_lock);
    return count;
}
void wled_get_preset_name(int index, char *name, size_t size) {
    portENTER_CRITICAL(&data_lock);
    strlcpy(name, index >= 0 && index < preset_count ? preset_storage[index] : "", size);
    portEXIT_CRITICAL(&data_lock);
}
int wled_get_preset_id(int index) {
    portENTER_CRITICAL(&data_lock);
    int id = index >= 0 && index < preset_count ? preset_ids[index] : -1;
    portEXIT_CRITICAL(&data_lock);
    return id;
}
int         wled_get_current_ps()           { return current_ps; }

void wled_set_preset(int preset_id) {
    char msg[24];
    snprintf(msg, sizeof(msg), "{\"ps\":%d}", preset_id);
    wled_send_raw(msg);
}

bool wled_init() {
    Preferences prefs;
    if (prefs.begin("wled-target", true)) {
        String endpoint = prefs.getString("endpoint", "");
        String saved_name = prefs.getString("name", "");
        String saved_name_host = prefs.getString("name_host", "");
        int separator = endpoint.indexOf(':');
        if (separator > 0) {
            String host = endpoint.substring(0, separator);
            String port_text = endpoint.substring(separator + 1);
            IPAddress ip;
            char *end = nullptr;
            unsigned long port = strtoul(port_text.c_str(), &end, 10);
            if (ip.fromString(host) && end != port_text.c_str() && *end == '\0' &&
                port > 0 && port <= 65535) {
                strlcpy(active_host, host.c_str(), sizeof(active_host));
                strlcpy(active_device_name,
                        saved_name.length() && saved_name_host == host
                            ? saved_name.c_str() : host.c_str(),
                        sizeof(active_device_name));
                active_port = (uint16_t)port;
            } else {
                Serial.println("[WLED] Invalid saved device; scan to select one");
            }
        } else if (endpoint.length()) {
            Serial.println("[WLED] Invalid saved device; scan to select one");
        } else {
            Serial.println("[WLED] No saved device; scan to select one");
        }
        prefs.end();
    } else {
        Serial.println("[WLED] No saved device available; scan to select one");
    }
    Serial.printf("[WiFi] Connecting to %s", WIFI_SSID);
    if (!WiFi.setAutoReconnect(true))
        Serial.println("[WiFi] Failed to enable automatic reconnection");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    uint8_t attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < WIFI_CONNECT_ATTEMPTS) {
        delay(WIFI_CONNECT_RETRY_INTERVAL_MS);
        Serial.print(".");
        attempts++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        WiFi.setSleep(false);
        Serial.printf("\n[WiFi] Connected. IP: %s\n", WiFi.localIP().toString().c_str());
        if (active_host[0]) {
            wled_fetch_effects();
            wled_fetch_presets();
        }
    } else {
        Serial.println("\n[WiFi] Connection failed.");
    }

    if (xTaskCreatePinnedToCore(wled_task, "wled", 8192, NULL, 1, &wled_task_handle, 0) != pdPASS) {
        Serial.println("[WLED] Failed to create WLED task");
        set_scan_state(WLED_SCAN_ERROR, "WLED task unavailable");
    }
    return active_host[0] != '\0' && wled_task_handle != NULL;
}

bool wled_connected() {
    portENTER_CRITICAL(&data_lock);
    bool connected = ws_connected;
    portEXIT_CRITICAL(&data_lock);
    return connected;
}

bool wled_get_connected_device_name(char *name, size_t size) {
    portENTER_CRITICAL(&data_lock);
    bool connected = ws_connected;
    if (size > 0)
        strlcpy(name, connected ? (active_device_name[0] ? active_device_name : active_host) : "", size);
    portEXIT_CRITICAL(&data_lock);
    return connected;
}

int wled_get_connected_device_index() {
    portENTER_CRITICAL(&data_lock);
    int index = -1;
    if (ws_connected && scan_result.state == WLED_SCAN_READY) {
        for (int i = 0; i < scan_result.count; i++) {
            if (active_port == scan_result.devices[i].port &&
                strcmp(active_host, scan_result.devices[i].address) == 0) {
                index = i;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&data_lock);
    return index;
}

void wled_toggle() {
    pending_toggle = true;
    if (wled_task_handle) xTaskNotify(wled_task_handle, 0, eNoAction);
}

void wled_set_brightness(uint8_t brightness) {
    pending_bri = brightness;
    if (wled_task_handle) xTaskNotify(wled_task_handle, 0, eNoAction);
}

int wled_get_speed() {
    portENTER_CRITICAL(&data_lock);
    int speed = ws_connected ? current_speed : -1;
    portEXIT_CRITICAL(&data_lock);
    return speed;
}

bool wled_adjust_speed_percent(int delta) {
    portENTER_CRITICAL(&data_lock);
    bool available = ws_connected && current_speed >= 0;
    if (available) {
        current_speed = adjust_speed_percent(current_speed, delta);
        pending_speed = current_speed;
    }
    TaskHandle_t task = wled_task_handle;
    portEXIT_CRITICAL(&data_lock);
    if (available && task) xTaskNotify(task, 0, eNoAction);
    return available;
}

void wled_send_raw(const char *json) {
    strncpy(pending_raw, json, sizeof(pending_raw) - 1);
    has_pending_raw = true;
    if (wled_task_handle) xTaskNotify(wled_task_handle, 0, eNoAction);
}

void wled_set_white() {
    // W=255, RGB=0, effect=Solid (fx:0). Does not touch overall brightness (bri).
    display_r = 255; display_g = 238; display_b = 204;
    color_dirty = true;
    wled_send_raw("{\"seg\":[{\"col\":[[0,0,0,255]],\"fx\":0}]}");
}

void wled_store_color(uint8_t r, uint8_t g, uint8_t b) {
    stored_r = r; stored_g = g; stored_b = b;
}

bool wled_color_changed() {
    if (color_dirty) { color_dirty = false; return true; }
    return false;
}

void wled_get_display_color(uint8_t *r, uint8_t *g, uint8_t *b) {
    *r = display_r; *g = display_g; *b = display_b;
}

void wled_set_color() {
    // Restore stored color at full value (max channel scaled to 255), W=0.
    // Preserves hue and saturation; only sets value to 100%.
    uint8_t r = stored_r, g = stored_g, b = stored_b;
    uint8_t m = max(r, max(g, b));
    if (m > 0 && m < 255) { r = r * 255 / m; g = g * 255 / m; b = b * 255 / m; }
    display_r = r; display_g = g; display_b = b;
    color_dirty = true;
    char msg[48];
    snprintf(msg, sizeof(msg), "{\"seg\":[{\"col\":[[%d,%d,%d,0]]}]}", r, g, b);
    wled_send_raw(msg);
}

bool wled_is_on() { return wled_on_state; }

bool wled_on_changed() {
    if (on_dirty) { on_dirty = false; return true; }
    return false;
}

void wled_set_power(bool on) {
    if (on) {
        pending_toggle = true;
    } else {
        pending_bri = 0;
    }
    if (wled_task_handle) xTaskNotify(wled_task_handle, 0, eNoAction);
}