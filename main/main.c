#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ssd1322_driver.h"
#include "lvgl_adapter.h"
#include "lvgl.h"
#include "ui.h"
#include "wifi.h"
#include "wifi_provisioning.h"
#include "config_screen.h"
#include "agent_config.h"
#include "alarm_schedule.h"
#include "clock_screen.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_core_dump.h"
#include "nvs_flash.h"
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <strings.h>
#include "iot_button.h"
#include "button_gpio.h"
#include "shtc3.h"

#if CONFIG_PCF85063_ENABLE
#include "pcf85063.h"
#include <sys/time.h>
#endif

#if CONFIG_I2C_SCAN_AT_BOOT
#include "i2c_bus.h"
#include "driver/i2c_master.h"
#endif

#include "agent_api.h"
#if CONFIG_AUDIO_ENABLE
#include "audio_engine.h"
#if CONFIG_BLE_LIGHT_ENABLE
#include "ble_light_client.h"
#endif
#endif

static const char *TAG = "MAIN";

/* Log heap state for memory pressure diagnostics */
static void log_heap(const char *label)
{
    ESP_LOGI(TAG, "Heap[%s]: free=%" PRIu32 " min_free=%" PRIu32 " largest_block=%" PRIu32,
             label,
             esp_get_free_heap_size(),
             esp_get_minimum_free_heap_size(),
             heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

/* 配置项通过 menuconfig 设置 (参见 Kconfig.projbuild) */

/* ── Button-to-main-task notifications (replaces volatile flags) ─────── */
#define EVENT_SLEEP_PENDING        (1 << 0)
#define EVENT_AUDIO_TOGGLE         (1 << 1)
#define EVENT_PROVISIONING_REQUEST (1 << 2)
#define EVENT_NEXT_TRACK           (1 << 3)
#define EVENT_NIGHT_TOGGLE         (1 << 4)
#define EVENT_NTP_SYNC             (1 << 5)
#define EVENT_SNOOZE               (1 << 6)
#define EVENT_NEXT_PLAYLIST        (1 << 7)

/* Forward declaration — the audio path uses sync_pcf85063_after_ntp() and
 * the implementation lives further down in this file. */
static void sync_pcf85063_after_ntp(uint32_t timeout_ms);
static void left_short_click_cb(void *button_handle, void *usr_data);
static void right_short_click_cb(void *button_handle, void *usr_data);

/* Forward declaration — the audio-start path also kicks off a background
 * NTP sync; full implementation lives further down. */
static void ntp_sync_task(void *arg);
static void start_ntp_sync_task(const char *name);
#define EVENT_BUTTON_MASK          (EVENT_SLEEP_PENDING | EVENT_AUDIO_TOGGLE | \
                                    EVENT_PROVISIONING_REQUEST | EVENT_NEXT_TRACK | \
                                    EVENT_NIGHT_TOGGLE | EVENT_NTP_SYNC | \
                                    EVENT_SNOOZE | EVENT_NEXT_PLAYLIST)

static TaskHandle_t s_main_task = NULL;  /* set at top of app_main() */
static TaskHandle_t s_ntp_sync_task = NULL;
static TaskHandle_t s_net_worker_task = NULL;
static volatile bool s_net_worker_busy = false;
static volatile bool s_snooze_requested = false;

static button_handle_t g_btn_right = NULL;
static button_handle_t g_btn_left = NULL;
/* A button wake starts while the active-low key is still held. If the button
 * driver is initialized before release, it can report that same gesture as a
 * short click and immediately put the freshly-woken device back to sleep. */
static volatile bool s_ignore_wake_button_release = false;

static volatile bool s_audio_playing = false;   /* read by button callbacks AND main loop */
static volatile bool s_using_fallback_alarm = false;
static volatile uint8_t s_playlist_banner_ticks = 0; /* briefly display new playlist name after switch */
static volatile bool s_in_provisioning = false; /* read by button callbacks during captive portal */
static bool s_rtc_alarm_armed          = false; /* set after arm_pcf85063_alarm_wakeup() */
typedef enum { WAKE_BTN, WAKE_RTC, WAKE_SYS } wake_kind_t;
static wake_kind_t s_wake_kind = WAKE_SYS;  /* default: cold boot */
static bool s_normal_mode              = false; /* true only when we reached the
                                                        * post-provisioning "normal operation"
                                                        * page (NVS creds at boot, OR
                                                        * provisioning just submitted OK and
                                                        * we're about to reboot). Never set
                                                        * in clock-only / provisioning pages,
                                                        * so audio (I2S) and the SHTC3 I2C
                                                        * sensor stay completely uninitialised
                                                        * until the user actually gets WiFi
                                                        * working. */

#if CONFIG_SERIAL_TEST_COMMANDS
/* ── USB serial automation commands ────────────────────────────────
 * Send a line through the same USB serial device used for logs:
 *   left     simulate the left button's short press
 *   right    simulate the right button's short press (sleep)
 *   help     print this short command list
 * Commands deliberately notify the main task, matching the physical-button
 * path instead of mutating audio or display state from the serial task. */
static void left_long_press_cb(void *button_handle, void *usr_data);
static void left_double_click_cb(void *button_handle, void *usr_data);
static void right_long_press_cb(void *button_handle, void *usr_data);

static void serial_test_handle_command(char *line)
{
    while (isspace((unsigned char)*line)) line++;
    char *end = line + strlen(line);
    while (end > line && isspace((unsigned char)end[-1])) *--end = '\0';

    if (strcasecmp(line, "left") == 0) {
        ESP_LOGI("SERIAL_TEST", "simulate LEFT short press");
        left_short_click_cb(NULL, NULL);
    } else if (strcasecmp(line, "left_long") == 0) {
        ESP_LOGI("SERIAL_TEST", "simulate LEFT long press (next track)");
        left_long_press_cb(NULL, NULL);
    } else if (strcasecmp(line, "left_double") == 0) {
        ESP_LOGI("SERIAL_TEST", "simulate LEFT double click (snooze)");
        left_double_click_cb(NULL, NULL);
    } else if (strcasecmp(line, "right") == 0) {
        ESP_LOGI("SERIAL_TEST", "simulate RIGHT short press (switch playlist if playing, else sleep)");
        right_short_click_cb(NULL, NULL);
    } else if (strcasecmp(line, "right_long") == 0) {
        ESP_LOGI("SERIAL_TEST", "simulate RIGHT long press (night toggle)");
        right_long_press_cb(NULL, NULL);
    } else if (strcasecmp(line, "status") == 0) {
        ESP_LOGI("SERIAL_TEST",
                 "status: normal=%d night=%d wifi=%d playing=%d fallback=%d busy=%d lv_tick=%u flushes=%u io1=%d io3=%d",
                 s_normal_mode, clock_screen_is_night_time(), wifi_is_connected(),
                 s_audio_playing, s_using_fallback_alarm, s_net_worker_busy,
                 (unsigned)lv_tick_get(), (unsigned)lvgl_adapter_get_flush_count(),
                 gpio_get_level(CONFIG_LEFT_BUTTON_GPIO),
                 gpio_get_level(CONFIG_RIGHT_BUTTON_GPIO));
    } else if (strcasecmp(line, "help") == 0 || strcmp(line, "?") == 0) {
        ESP_LOGI("SERIAL_TEST", "commands: left | left_long | left_double | right | right_long | status | help");
    } else if (line[0] != '\0') {
        ESP_LOGW("SERIAL_TEST", "unknown command '%s' (use help)", line);
    }
}

static void serial_test_task(void *arg)
{
    (void)arg;
    char line[32] = {0};
    size_t used = 0;
    uint8_t input[16];

    while (true) {
        int count = usb_serial_jtag_read_bytes(input, sizeof(input), portMAX_DELAY);
        for (int i = 0; i < count; i++) {
            char c = (char)input[i];
            if (c == '\r' || c == '\n') {
                if (used) {
                    line[used] = '\0';
                    serial_test_handle_command(line);
                    used = 0;
                }
            } else if ((c == '\b' || c == 0x7f) && used) {
                used--;
            } else if (isprint((unsigned char)c) && used < sizeof(line) - 1) {
                line[used++] = c;
            }
        }
    }
}

static void serial_test_init(void)
{
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = 64,
        .rx_buffer_size = 128,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW("SERIAL_TEST", "USB command input unavailable: %s", esp_err_to_name(err));
        return;
    }
    if (xTaskCreate(serial_test_task, "serial_test", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE("SERIAL_TEST", "failed to start command task");
        usb_serial_jtag_driver_uninstall();
        return;
    }
    ESP_LOGI("SERIAL_TEST", "commands ready: left | right | help");
}
#else
static void serial_test_init(void) {}
#endif

#if CONFIG_AUDIO_ENABLE && CONFIG_BLE_LIGHT_ENABLE
static void update_ble_light_status(void)
{
    static ble_light_status_t last_status = BLE_LIGHT_STATUS_DISABLED;
    ble_light_status_t status = ble_light_get_status();
    if (status == last_status) return;

    bool visible = false;
    bool blinking = false;
    switch (status) {
    case BLE_LIGHT_STATUS_STARTING:
    case BLE_LIGHT_STATUS_SCANNING:
    case BLE_LIGHT_STATUS_CONNECTING:
    case BLE_LIGHT_STATUS_RECONNECTING:
        visible = true;
        blinking = true;
        break;
    case BLE_LIGHT_STATUS_CONNECTED:
        visible = true;
        break;
    case BLE_LIGHT_STATUS_UNAVAILABLE:
    case BLE_LIGHT_STATUS_DISABLED:
        break;
    }
    clock_screen_set_ble_indicator(visible, blinking);
    ESP_LOGI(TAG, "BLE indicator UI: visible=%d blinking=%d", visible, blinking);
    last_status = status;
}
#endif

/* Try the on-board SHTC3 sensor. Returns true and fills *temp_c on success.
 * Hardware variant without the sensor just returns false; display omits the value. */
static bool read_indoor_env(float *temp_c, float *humidity)
{
    float t = 0, h = 0;
    if (!shtc3_read(&t, &h)) return false;
    *temp_c = t;
    *humidity = h;
    ESP_LOGI(TAG, "SHTC3: indoor %.1f°C, %.0f%%RH", t, h);
    return true;
}

#if CONFIG_PCF85063_ENABLE
static void apply_pcf85063_time(void)
{
    pcf85063_datetime_t dt;
    if (pcf85063_read_datetime(&dt) != ESP_OK) return;
    if (dt.year < 2025 || dt.year > 2099) {
        ESP_LOGW(TAG, "PCF85063: implausible year %u, skipping", dt.year);
        return;
    }
    setenv("TZ", "UTC0", 1); tzset();
    struct tm tm = { .tm_year = dt.year - 1900, .tm_mon = dt.month - 1,
                     .tm_mday = dt.day, .tm_hour = dt.hour,
                     .tm_min = dt.minute, .tm_sec = dt.second, .tm_isdst = -1 };
    time_t t = mktime(&tm);
    if (t == (time_t)-1) { setenv("TZ", "CST-8", 1); tzset(); return; }
    struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    setenv("TZ", "CST-8", 1); tzset();
    ESP_LOGI(TAG, "PCF85063: applied system time %04u-%02u-%02u %02u:%02u:%02u UTC",
             dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
}

/* When the server explicitly disables the alarm (alarm.enabled=false),
 * srv->valid will also be false, so this returns false here. The arm path
 * short-circuits earlier, leaving no PCF85063 alarm to skip — the device
 * can only be woken by the button in that mode. */
static bool should_skip_alarm_today(void)
{
    const agent_alarm_t *srv = agent_api_get_alarm();
    if (!srv || !srv->valid) return false;
    time_t now = time(NULL);
    struct tm tm = {0}; localtime_r(&now, &tm);
    if (tm.tm_wday == 0 && !srv->weekend_sunday)   return true;
    if (tm.tm_wday == 6 && !srv->weekend_saturday) return true;
    return false;
}

static bool arm_pcf85063_alarm_wakeup(void)
{
    if (!pcf85063_is_present()) return false;

    /* Agent is disabled entirely — no /api/esp fetch, no alarm. Disable the
     * PCF85063 interrupt and clear any pending flag so a stale alarm from a
     * previous cycle doesn't leave the INT pin asserted. Same behaviour as
     * server-disabled: no alarm, button-only wake. */
    agent_config_t agent_cfg;
    if (agent_config_load(&agent_cfg) == ESP_OK && !agent_cfg.enabled) {
        ESP_LOGW(TAG, "PCF85063: agent disabled, disabling alarm");
        pcf85063_alarm_t disabled = { .enable = false };
        pcf85063_set_alarm(&disabled);
        pcf85063_enable_alarm_int(false);
        return false;
    }

    /* Server explicitly disabled the alarm. Clear both the match registers
     * and AIE so a later button/cold boot cannot revive a stale alarm. */
    const agent_alarm_t *srv = agent_api_get_alarm();
    if (srv && srv->disabled) {
        ESP_LOGW(TAG, "PCF85063: server disabled alarm");
        pcf85063_alarm_t disabled = { .enable = false };
        pcf85063_set_alarm(&disabled);
        pcf85063_enable_alarm_int(false);
        return false;
    }

    /* Alarm time comes exclusively from the server. If the API fetch
     * failed or the server didn't return a valid alarm, leave the
     * PCF85063 alarm unchanged — never fall back to Kconfig defaults. */
    if (!srv || !srv->valid) {
        ESP_LOGW(TAG, "PCF85063: no valid server alarm, not arming");
        return false;
    }
    /* PCF85063 has one match register set. Arm only its next eligible
     * occurrence, then re-arm after that wake. This makes disabled weekend
     * days genuine sleep days and avoids matching the current minute again
     * while the device is still processing the alarm that just fired. */
    alarm_occurrence_t occurrence;
    if (!alarm_schedule_next_occurrence(time(NULL), srv->hour, srv->minute,
                                        srv->weekend_saturday,
                                        srv->weekend_sunday,
                                        &occurrence)) {
        ESP_LOGW(TAG, "PCF85063: no eligible alarm occurrence");
        return false;
    }
    struct tm target_utc;
    if (!gmtime_r(&occurrence.local_epoch, &target_utc)) {
        ESP_LOGW(TAG, "PCF85063: failed to convert alarm target to UTC");
        return false;
    }
    ESP_LOGI(TAG, "PCF85063: next server alarm %04d-%02d-%02d %02d:%02d CST "
             "-> UTC %02d:%02d wday=%u",
             occurrence.local_year, occurrence.local_month,
             occurrence.local_day, occurrence.local_hour,
             occurrence.local_minute, target_utc.tm_hour,
             target_utc.tm_min, occurrence.utc_weekday);

    /* Disable the interrupt while replacing match fields so an old match
     * cannot leave IO0 asserted during the update. */
    esp_err_t err = pcf85063_enable_alarm_int(false);
    if (err != ESP_OK) { ESP_LOGW(TAG, "disable_alarm_int failed"); return false; }
    pcf85063_alarm_t alarm = {
        .enable = true,
        .minute = (uint8_t)target_utc.tm_min,
        .hour = (uint8_t)target_utc.tm_hour,
        .day = PCF85063_ALARM_DISABLE,
        .weekday = occurrence.utc_weekday,
    };
    err = pcf85063_set_alarm(&alarm);
    if (err != ESP_OK) { ESP_LOGW(TAG, "set_alarm failed"); return false; }
    err = pcf85063_enable_alarm_int(true);
    if (err != ESP_OK) { ESP_LOGW(TAG, "enable_alarm_int failed"); return false; }
    gpio_config_t int_cfg = { .pin_bit_mask = (1ULL << CONFIG_PCF85063_INT_GPIO),
                               .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
                               .pull_down_en = GPIO_PULLDOWN_DISABLE,
                               .intr_type = GPIO_INTR_DISABLE };
    gpio_config(&int_cfg);

    /* Read back current PCF85063 time so the log shows both the alarm
     * target and the clock it's comparing against. */
    pcf85063_datetime_t now_dt;
    if (pcf85063_read_datetime(&now_dt) == ESP_OK) {
        ESP_LOGI(TAG, "PCF85063: current time %04u-%02u-%02u %02u:%02u:%02u UTC, "
                 "alarm armed for %02d:%02d UTC wday=%u (IO%d wake)",
                 now_dt.year, now_dt.month, now_dt.day,
                 now_dt.hour, now_dt.minute, now_dt.second,
                 target_utc.tm_hour, target_utc.tm_min,
                 occurrence.utc_weekday, CONFIG_PCF85063_INT_GPIO);
    } else {
        ESP_LOGI(TAG, "PCF85063: alarm armed for %02d:%02d UTC wday=%u (IO%d wake)",
                 target_utc.tm_hour, target_utc.tm_min,
                 occurrence.utc_weekday, CONFIG_PCF85063_INT_GPIO);
    }
    return true;
}

/* The PCF85063 keeps alarm registers while the ESP is in deep sleep.  Restore
 * a valid stored alarm after a button/cold boot so IO0 is included in the next
 * deep-sleep wake mask.  A server-side disable clears these registers in the
 * arm path above, so it cannot be accidentally resurrected here. */
static bool restore_pcf85063_alarm_wakeup(void)
{
    if (!pcf85063_is_present()) return false;

    pcf85063_alarm_t alarm;
    if (pcf85063_read_alarm(&alarm) != ESP_OK || !alarm.enable ||
        alarm.hour == PCF85063_ALARM_DISABLE ||
        alarm.minute == PCF85063_ALARM_DISABLE) {
        ESP_LOGI(TAG, "PCF85063: no stored alarm to restore");
        return false;
    }

    if (pcf85063_enable_alarm_int(true) != ESP_OK) {
        ESP_LOGW(TAG, "PCF85063: failed to restore alarm interrupt");
        return false;
    }

    gpio_config_t int_cfg = { .pin_bit_mask = (1ULL << CONFIG_PCF85063_INT_GPIO),
                               .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
                               .pull_down_en = GPIO_PULLDOWN_DISABLE,
                               .intr_type = GPIO_INTR_DISABLE };
    if (gpio_config(&int_cfg) != ESP_OK) {
        ESP_LOGW(TAG, "PCF85063: failed to configure IO%d wake input",
                 CONFIG_PCF85063_INT_GPIO);
        return false;
    }

    ESP_LOGI(TAG, "PCF85063: restored %02u:%02u UTC alarm (IO%d wake)",
             alarm.hour, alarm.minute, CONFIG_PCF85063_INT_GPIO);
    return true;
}
#endif

/* When audio_play_url() returns a non-OK code, decide which user-facing
 * message to show. Wi-Fi has already connected by this point, so do not
 * mislabel decoder, stream, or server errors as a Wi-Fi failure. */
static const char *audio_failure_station_name(void)
{
    agent_config_t cfg;
    if (agent_config_load(&cfg) == ESP_OK && !cfg.enabled) {
        return "Agent disabled";
    }
    return "Audio start failed";
}

static void apply_weather_and_indoor(const weather_data_t *w);

#if CONFIG_AUDIO_ENABLE
/* Fetch /api/esp (or /api/esp/<id>/next-playlist when switch_playlist=true),
 * apply weather/alarm/indoor UI updates, and start direct streaming via
 * audio_engine. Returns ESP_OK if audio started. */
static esp_err_t fetch_and_play_track(bool reconnect_wifi, uint32_t fade_in_ms,
                                      bool switch_playlist)
{
    if (reconnect_wifi && !wifi_is_connected()) {
        clock_screen_set_station_name("Connecting WiFi...");
        wifi_ensure_netif();
        if (wifi_sta_connect(30000) != ESP_OK && !wifi_is_connected()) {
            clock_screen_set_audio_indicator(false);
            clock_screen_set_station_name("WiFi failed");
            s_audio_playing = false;
            return ESP_FAIL;
        }
    }

    clock_screen_set_station_name(switch_playlist ? "切换歌单..." : "Fetching radio...");
    esp_err_t fetch_rc = switch_playlist ? agent_api_next_playlist() : agent_api_fetch();
    if (fetch_rc == ESP_ERR_INVALID_STATE) {
        return ESP_ERR_INVALID_STATE; /* cancelled */
    }

    apply_weather_and_indoor(agent_api_get_weather());

    const agent_alarm_t *acfg = agent_api_get_alarm();
    if (acfg && acfg->valid) {
        clock_screen_set_alarm_time(acfg->hour, acfg->minute);
#if CONFIG_PCF85063_ENABLE
        s_rtc_alarm_armed = arm_pcf85063_alarm_wakeup();
#endif
    }

    if (fetch_rc == ESP_ERR_NOT_SUPPORTED) {
        clock_screen_set_audio_indicator(false);
        clock_screen_set_station_name("Agent disabled");
        s_audio_playing = false;
        return ESP_ERR_NOT_SUPPORTED;
    }

    const agent_track_t *trk = agent_api_get_track();
    if (!trk || !trk->url[0]) {
        clock_screen_set_audio_indicator(false);
        clock_screen_set_station_name(audio_failure_station_name());
        s_audio_playing = false;
        return ESP_FAIL;
    }

    if (switch_playlist && trk->station[0]) {
        clock_screen_set_station_name(trk->station);
    } else {
        clock_screen_set_station_name("Starting audio...");
    }
    esp_err_t play_rc = audio_engine_play_url(trk->url, trk->volume_pct, fade_in_ms);
    if (play_rc != ESP_OK) {
        if (play_rc != ESP_ERR_INVALID_STATE) {
            clock_screen_set_audio_indicator(false);
            clock_screen_set_station_name(audio_failure_station_name());
        }
        s_audio_playing = false;
        return play_rc;
    }

    if (switch_playlist && trk->station[0]) {
        /* Show the newly selected playlist name for ~2s, then switch to song title */
        clock_screen_set_station_name(trk->station);
        s_playlist_banner_ticks = 2;
    } else {
        const char *title = agent_api_get_display_title();
        clock_screen_set_station_name(title ? title : "Streaming...");
        s_playlist_banner_ticks = 0;
    }
    clock_screen_set_audio_indicator(true);
    s_audio_playing = true;
    return ESP_OK;
}
#endif

static void apply_weather_and_indoor(const weather_data_t *w)
{
    if (w && w->valid) {
        screens_set_weather_data_ptr(w);
    }
    float t = 0, h = 0;
    if (read_indoor_env(&t, &h)) {
        clock_screen_set_indoor_env(t, h);
        agent_api_set_indoor_env(t, h);
    }
}

/* ── 右键 (电源) callbacks ─────────────────────────────────────── */

/* 右键 short click:
 *   - While playing online audio: switch to the next playlist in the server pool.
 *   - When paused / idle / provisioning: turn screen off & enter deep sleep. */
static void right_short_click_cb(void *button_handle, void *usr_data)
{
    if (s_ignore_wake_button_release) {
        s_ignore_wake_button_release = false;
        ESP_LOGI(TAG, "右键 wake-release consumed (not sleeping again)");
        return;
    }
#if CONFIG_AUDIO_ENABLE
    if (s_normal_mode && !s_in_provisioning && !s_using_fallback_alarm &&
        (s_audio_playing || audio_engine_is_active() || s_net_worker_busy)) {
        ESP_LOGI(TAG, "右键 short click → switch playlist");
        if (s_main_task) xTaskNotify(s_main_task, EVENT_NEXT_PLAYLIST, eSetBits);
        return;
    }
#endif
    ESP_LOGI(TAG, "右键 short click → sleep");
    if (s_in_provisioning) {
        wifi_provisioning_abort();
    }
    if (s_main_task) xTaskNotify(s_main_task, EVENT_SLEEP_PENDING, eSetBits);
}

/* 右键 long press: flip between night and day display.
 * No "auto" in the cycle — auto is only the default on wake. */
static void right_long_press_cb(void *button_handle, void *usr_data)
{
    bool currently_night = clock_screen_is_night_time();
    /* Force the opposite of what's currently shown */
    int8_t next = currently_night ? 0 : 1;  /* 0=day, 1=night */
    clock_screen_set_night_override(next);
    ESP_LOGI(TAG, "右键 long press → force %s", currently_night ? "DAY" : "NIGHT");
    if (s_main_task) xTaskNotify(s_main_task, EVENT_NIGHT_TOGGLE, eSetBits);
}

/* 右键 triple-click: factory reset + reboot into captive portal. */
static void right_triple_click_cb(void *button_handle, void *usr_data)
{
    ESP_LOGI(TAG, "右键 triple click — factory reset");
    if (s_in_provisioning) {
        wifi_provisioning_abort();
    }
    if (s_main_task) xTaskNotify(s_main_task, EVENT_PROVISIONING_REQUEST, eSetBits);
}

/* ── 左键 (媒体) callbacks ─────────────────────────────────────── */

/* Wait until SNTP has actually applied a server response to the system
 * clock, then sync PCF85063 from it. Used at every site that previously
 * called pcf85063_sync_from_system() unconditionally — that path was a
 * race: a fixed vTaskDelay(3000) doesn't guarantee SNTP got a response
 * in time, so we often ended up re-writing the RTC with the same
 * pre-sync value the boot already had. With the sync-notification flag
 * we wait up to timeout_ms for a real round-trip; if SNTP doesn't land
 * one in that window (slow DNS, captive portal, dropped UDP), we leave
 * the RTC alone and surface the timeout on screen instead of faking a
 * successful sync. */
static void sync_pcf85063_after_ntp(uint32_t timeout_ms)
{
#if CONFIG_PCF85063_ENABLE
    if (!pcf85063_is_present()) return;

    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (!wifi_is_time_synced()) {
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
            ESP_LOGW(TAG, "NTP sync did not complete within %u ms — "
                          "skipping RTC write to avoid persisting stale time",
                          timeout_ms);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    if (pcf85063_sync_from_system() == ESP_OK) {
        ESP_LOGI(TAG, "PCF85063 synced from NTP-corrected system time");
    } else {
        ESP_LOGW(TAG, "pcf85063_sync_from_system failed");
    }
#endif
}

/* Background NTP sync helper. Spawned as a one-shot task from the main loop
 * so the main loop is never blocked by the SNTP poll or RTC round-trip.
 * Self-deletes when finished. */
static void ntp_sync_task(void *arg)
{
    ESP_LOGI("NTP_SYNC", "worker started");
    /* Application-layer SNTP trigger (left-key stop-press). SNTP is a
     * NTP worker concern, not an audio/wifi concern. wifi_sta_connect()
     * now only does the link — it does not start SNTP — so whichever
     * branch we take, the next call is wifi_start_sntp() to apply the
     * user gesture to the time sync. */
    if (wifi_is_connected()) {
        wifi_start_sntp();
    } else {
        wifi_ensure_netif();
        if (wifi_sta_connect(30000) != ESP_OK) {
            ESP_LOGW("NTP_SYNC", "wifi did not connect within 30 s; "
                                 "skipping SNTP sync");
            clock_screen_set_station_name("网络未连接");
            ESP_LOGI("NTP_SYNC", "worker done");
            s_ntp_sync_task = NULL;
            vTaskDelete(NULL);
            return;
        }
        wifi_start_sntp();   /* wifi_sta_connect() is now link-only */
    }

    sync_pcf85063_after_ntp(30000);
    /* This is a one-shot user-requested sync.  Leaving lwIP SNTP alive with
     * its 15-second acquisition interval needlessly polls and logs forever. */
    wifi_stop_sntp();

    if (wifi_is_time_synced()) {
        clock_screen_set_station_name("时间已更新");
    } else {
        clock_screen_set_station_name("时间同步超时,请稍候");
    }
    ESP_LOGI("NTP_SYNC", "worker done");
    s_ntp_sync_task = NULL;
    vTaskDelete(NULL);
}

/* Coalesce repeated sync requests while the one-shot worker is alive. Button
 * events and the RTC-wake path can otherwise overlap and consume another 3KB
 * stack while both workers perform the same network/RTC operation. */
static void start_ntp_sync_task(const char *name)
{
    if (s_ntp_sync_task) {
        ESP_LOGI("NTP_SYNC", "worker already running, request coalesced");
        return;
    }

    BaseType_t created = xTaskCreate(ntp_sync_task, name, 3072, NULL, 1,
                                     &s_ntp_sync_task);
    if (created != pdPASS) {
        s_ntp_sync_task = NULL;
        ESP_LOGE("NTP_SYNC", "failed to create worker");
    }
}

/* 左键 short click: agent enabled → toggle audio. The first time the user
 * STOPS playback in a wake cycle, also fire an NTP sync — that's the moment
 * they're physically at the clock with WiFi reachable, and a natural way to
 * catch the RTC up to network time without making them disable the agent.
 * Subsequent toggles are audio-only. Agent disabled → NTP sync on every press. */
static void left_short_click_cb(void *button_handle, void *usr_data)
{
#if CONFIG_AUDIO_ENABLE
    if (!s_normal_mode) {
        ESP_LOGI(TAG, "左键 short click — ignored (normal=%d)", s_normal_mode);
        return;
    }
    agent_config_t acfg;
    bool agent_on = (agent_config_load(&acfg) == ESP_OK && acfg.enabled);
    if (agent_on) {
        static bool s_ntp_synced_this_wake = false;
        uint32_t bits = EVENT_AUDIO_TOGGLE;
        /* `s_audio_playing` reflects whether the clock is currently producing
         * audio. If true, this click will be the stop transition — that's
         * where we want to opportunistically sync NTP, once per wake. */
        bool stopping = s_audio_playing;
        if (stopping && !s_ntp_synced_this_wake) {
            s_ntp_synced_this_wake = true;
            bits |= EVENT_NTP_SYNC;
            ESP_LOGI(TAG, "左键 short click → stop + NTP sync (first stop this wake)");
        } else {
            ESP_LOGI(TAG, "左键 short click → audio toggle (stopping=%d)",
                     stopping);
        }
        /* This callback is run by the button driver, not the LVGL owner.
         * Do not call clock_screen_* here: those functions invalidate LVGL
         * objects and previously raced lv_timer_handler during pause. The
         * main loop consumes this notification and applies every UI update. */
        if (s_main_task) xTaskNotify(s_main_task, bits, eSetBits);
    } else {
        ESP_LOGI(TAG, "左键 short click → NTP sync (agent off)");
        if (s_main_task) xTaskNotify(s_main_task, EVENT_NTP_SYNC, eSetBits);
    }
#else
    ESP_LOGI(TAG, "Audio disabled, ignoring 左键 short click");
#endif
}

/* 左键 long press: skip to next track. */
static void left_long_press_cb(void *button_handle, void *usr_data)
{
#if CONFIG_AUDIO_ENABLE
    if (!s_normal_mode) {
        ESP_LOGI(TAG, "左键 long press — ignored (normal=%d)", s_normal_mode);
        return;
    }
    ESP_LOGI(TAG, "左键 long press → next track");
    if (s_main_task) xTaskNotify(s_main_task, EVENT_NEXT_TRACK, eSetBits);
#else
    ESP_LOGI(TAG, "Audio disabled, ignoring 左键 long press");
#endif
}

/* 左键 double click: Snooze (sleep for CONFIG_SNOOZE_DURATION_MINS minutes). */
static void left_double_click_cb(void *button_handle, void *usr_data)
{
    if (!s_normal_mode) return;
    ESP_LOGI(TAG, "左键 double click → snooze %d min", CONFIG_SNOOZE_DURATION_MINS);
    if (s_main_task) xTaskNotify(s_main_task, EVENT_SNOOZE, eSetBits);
}

#if CONFIG_AUDIO_ENABLE
typedef enum {
    NET_JOB_RTC_ALARM     = 1,
    NET_JOB_PLAY          = 2,
    NET_JOB_NEXT          = 3,
    NET_JOB_NEXT_PLAYLIST = 4,
} net_job_kind_t;

static volatile bool s_worker_cancel = false;

static void cancel_net_worker(void)
{
    s_worker_cancel = true;
    wifi_cancel_connect();
    agent_api_request_cancel();
    audio_engine_request_cancel();
    for (int i = 0; i < 40 && s_net_worker_busy; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void trigger_fallback_alarm_if_needed(void)
{
    if (s_worker_cancel) return;
    agent_config_t acfg;
    if (agent_config_load(&acfg) == ESP_OK && !acfg.enabled) return;

    const agent_alarm_t *srv = agent_api_get_alarm();
    if (srv && srv->disabled) return;

#if CONFIG_PCF85063_ENABLE
    if (should_skip_alarm_today()) return;
#endif

    ESP_LOGW(TAG, "Online RTC alarm unavailable — starting local fallback chime");
    clock_screen_set_station_name("离线闹铃");
    const agent_track_t *trk = agent_api_get_track();
    int vol = trk ? trk->volume_pct : -1;
    if (audio_engine_play_fallback(vol) == ESP_OK) {
        clock_screen_set_audio_indicator(true);
        s_using_fallback_alarm = true;
        s_audio_playing = true;
    }
}

static void net_worker_task(void *arg)
{
    net_job_kind_t job = (net_job_kind_t)(uintptr_t)arg;
    wifi_clear_cancel();
    agent_api_clear_cancel();
    audio_engine_clear_cancel();

    if (job == NET_JOB_RTC_ALARM) {
        float t = NAN, h = NAN;
        if (read_indoor_env(&t, &h)) {
            agent_api_set_indoor_env(t, h);
        }

        clock_screen_set_station_name("Connecting WiFi...");
        wifi_ensure_netif();
        esp_err_t wrc = wifi_sta_connect(30000);
        if (s_worker_cancel) goto done;

        if (wrc != ESP_OK && !wifi_is_connected()) {
#if CONFIG_PCF85063_ENABLE
            s_rtc_alarm_armed = arm_pcf85063_alarm_wakeup();
#endif
            clock_screen_set_indoor_full(t, h);
            trigger_fallback_alarm_if_needed();
            goto done;
        }

        if (!wifi_is_time_set()) {
            wifi_mark_time_set();
        }
#if CONFIG_PCF85063_ENABLE
        start_ntp_sync_task("ntp_sync_w");
#endif
        log_heap("wifi_connected");

        clock_screen_set_station_name("Fetching weather...");
        esp_err_t fetch_rc = agent_api_fetch();
        if (s_worker_cancel) goto done;

#if CONFIG_PCF85063_ENABLE
        s_rtc_alarm_armed = arm_pcf85063_alarm_wakeup();
#endif
        const agent_alarm_t *acfg = agent_api_get_alarm();
        if (acfg && acfg->valid) {
            clock_screen_set_alarm_time(acfg->hour, acfg->minute);
        }

        bool skip_alarm = false;
#if CONFIG_PCF85063_ENABLE
        skip_alarm = should_skip_alarm_today();
#endif
        if (skip_alarm) {
            ESP_LOGI(TAG, "Weekend — alarm suppressed, clock-only wake");
            clock_screen_set_station_name("Weekend");
        } else if (fetch_rc == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGI(TAG, "Agent disabled by config, clock-only mode");
            clock_screen_set_station_name("Agent disabled");
        }

        const weather_data_t *w = agent_api_get_weather();
        if (fetch_rc == ESP_OK && w && w->valid) {
            screens_set_weather_data_ptr(w);
        }
        if (!isnan(t)) {
            clock_screen_set_indoor_env(t, h);
        }

        if (!skip_alarm && fetch_rc != ESP_ERR_NOT_SUPPORTED) {
            const agent_track_t *trk = agent_api_get_track();
            if (trk && trk->url[0] &&
                audio_engine_play_url(trk->url, trk->volume_pct, 3000) == ESP_OK) {
                const char *title = agent_api_get_display_title();
                clock_screen_set_station_name(title ? title : "Streaming...");
                clock_screen_set_audio_indicator(true);
                s_audio_playing = true;
            } else if (!s_worker_cancel) {
                trigger_fallback_alarm_if_needed();
            }
        }
    } else if (job == NET_JOB_PLAY) {
        fetch_and_play_track(true, 150, false);
    } else if (job == NET_JOB_NEXT) {
        audio_engine_stop(true);
        s_audio_playing = false;
        s_playlist_banner_ticks = 0;
        clock_screen_set_station_name("Next song...");
        fetch_and_play_track(true, 150, false);
    } else if (job == NET_JOB_NEXT_PLAYLIST) {
        audio_engine_stop(true);
        s_audio_playing = false;
        s_playlist_banner_ticks = 0;
        clock_screen_set_station_name("切换歌单...");
        fetch_and_play_track(true, 150, true);
    }

done:
    s_net_worker_busy = false;
    s_net_worker_task = NULL;
    vTaskDelete(NULL);
}

static bool start_net_worker(net_job_kind_t job)
{
    if (s_net_worker_busy) {
        ESP_LOGI(TAG, "Net worker already busy, ignoring job %d", (int)job);
        return false;
    }
    s_worker_cancel = false;
    s_net_worker_busy = true;
    if (xTaskCreate(net_worker_task, "net_worker", 4096,
                    (void *)(uintptr_t)job, 2, &s_net_worker_task) != pdPASS) {
        s_net_worker_busy = false;
        s_net_worker_task = NULL;
        ESP_LOGE(TAG, "Failed to create net_worker task");
        return false;
    }
    return true;
}
#endif

/* Wipe NVS and reboot. Shared by the main-loop triple-click handler and the
 * boot-time provisioning path (so triple-click during the first-boot
 * captive portal takes effect right after the function returns, not after
 * a 5-min timeout). */
static void do_factory_reset(void)
{
    /* Clear notification bit (harmless if not set) */
    uint32_t bits;
    xTaskNotifyWait(0, EVENT_PROVISIONING_REQUEST, &bits, 0);
    ESP_LOGI(TAG, "Factory reset: erasing NVS and rebooting");

#if CONFIG_AUDIO_ENABLE
    cancel_net_worker();
    if (s_audio_playing || audio_engine_is_active()) {
        audio_engine_deinit();
        s_audio_playing = false;
    }
#endif
    /* Blank the OLED so the post-reboot splash doesn't show partial state. */
    ssd1322_display_off();

    /* nvs_flash_erase clears every namespace — wifi_cfg, agent_cfg, clock. */
    esp_err_t er = nvs_flash_erase();
    ESP_LOGW(TAG, "nvs_flash_erase: %s", esp_err_to_name(er));

    /* Brief delay so the log line makes it to the UART before the reboot
     * tears the port down. */
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

static void populate_offline_right_panel(void)
{
    agent_config_t acfg_alarm;
    bool agent_on = (agent_config_load(&acfg_alarm) == ESP_OK && acfg_alarm.enabled);
    if (agent_on) {
#if CONFIG_PCF85063_ENABLE
        if (pcf85063_is_present()) {
            pcf85063_alarm_t al;
            if (pcf85063_read_alarm(&al) == ESP_OK && al.enable
                && al.hour != PCF85063_ALARM_DISABLE
                && al.minute != PCF85063_ALARM_DISABLE) {
                /* PCF85063 stores alarm in UTC; convert to CST for display */
                int display_h = ((int)al.hour + 8) % 24;
                clock_screen_set_alarm_time(display_h, al.minute);
            } else {
                clock_screen_set_alarm_off();
            }
        } else {
            clock_screen_set_alarm_off();
        }
#else
        clock_screen_set_alarm_off();
#endif
        clock_screen_show_button_hint();
    } else {
        clock_screen_show_button_hint_agent_off();
    }
}

void app_main(void)
{
    int64_t t_boot = esp_timer_get_time();
    ESP_LOGI(TAG, "Starting SSD1322 OLED with LVGL, active=%ds, reset_reason=%d",
             CONFIG_ACTIVE_DURATION_SECS, (int)esp_reset_reason());
    s_main_task = xTaskGetCurrentTaskHandle();

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    if (esp_core_dump_image_check() == ESP_OK) {
        ESP_LOGW(TAG, "Previous crash coredump detected in flash (inspect via idf.py coredump-info)");
    }
#endif

    /* Centralised NVS init — called once at boot so every other module
     * can rely on the partition being ready without re-initialising. */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erase, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    /* Restore last server alarm rule from NVS so offline weekend-skip checks
     * and next-day alarm re-arming work even when Wi-Fi/server is unreachable. */
    agent_api_load_persisted_alarm();

    /* Detect wake source: WAKE_BTN=右键, WAKE_RTC=alarm, WAKE_SYS=cold-boot */
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    s_wake_kind = WAKE_SYS;
    switch (cause) {
    case ESP_SLEEP_WAKEUP_TIMER:
        agent_api_set_wake_source("rtc");
        s_wake_kind = WAKE_RTC;
        ESP_LOGI(TAG, "Woke from RTC timer");
        break;
    case ESP_SLEEP_WAKEUP_GPIO: {
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
        uint64_t wake_pins = esp_sleep_get_gpio_wakeup_status();
        /* Check button FIRST: if 右键 is in the wake mask, user pressed it. */
        if (wake_pins & (1ULL << CONFIG_WAKEUP_GPIO)) {
            agent_api_set_wake_source("btn");
            s_wake_kind = WAKE_BTN;
            s_ignore_wake_button_release = true;
            ESP_LOGI(TAG, "Woke from 右键 (mask=0x%llX)", (unsigned long long)wake_pins);
            break;
        }
#if CONFIG_PCF85063_ENABLE
        if (wake_pins & (1ULL << CONFIG_PCF85063_INT_GPIO)) {
            agent_api_set_wake_source("rtc");
            s_wake_kind = WAKE_RTC;
            ESP_LOGI(TAG, "Woke from PCF85063 alarm (IO%d)", CONFIG_PCF85063_INT_GPIO);
            pcf85063_clear_alarm_flag();
            break;
        }
#endif
        /* Unknown GPIO — treat as button */
        agent_api_set_wake_source("btn");
        s_wake_kind = WAKE_BTN;
        ESP_LOGI(TAG, "Woke from unknown GPIO (mask=0x%llX)", (unsigned long long)wake_pins);
        break;
#else
        /* GPIO deep-sleep wakeup isn't available on this chip — nothing
         * to attribute the wake to. Treat as cold boot. */
        agent_api_set_wake_source("sys");
        s_wake_kind = WAKE_SYS;
        ESP_LOGW(TAG, "GPIO wakeup reported but not supported on this chip");
        break;
#endif
    }
    case ESP_SLEEP_WAKEUP_UNDEFINED:
        agent_api_set_wake_source("sys");
        s_wake_kind = WAKE_SYS;
        ESP_LOGI(TAG, "Cold boot");
        break;
    default:
        agent_api_set_wake_source("sys");
        s_wake_kind = WAKE_SYS;
        ESP_LOGI(TAG, "Wake cause: %d (unhandled, using sys)", (int)cause);
        break;
    }

    /* Release the global deep-sleep hold before releasing individual pads.
     * The old code called gpio_deep_sleep_hold_en() here, leaving the hold
     * controller active after wake. On ESP32-C3 that can keep SSD1322 RST or
     * the wake-input routing latched from the previous sleep cycle. */
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_dis();
#endif
    gpio_hold_dis(PIN_NUM_RST);
    gpio_hold_dis(CONFIG_PIN_NS4168_CTRL);
    gpio_hold_dis(CONFIG_WAKEUP_GPIO);
#if CONFIG_PCF85063_ENABLE
    gpio_hold_dis(CONFIG_PCF85063_INT_GPIO);
#endif

    /* Deep-sleep GPIO wake routing survives long enough to interfere with
     * normal digital GPIO reads after wake, especially when IO0 (RTC alarm)
     * was the source. Clear both possible routes before the button driver is
     * initialized; the next sleep configures them again from wake_mask. */
    gpio_wakeup_disable(CONFIG_WAKEUP_GPIO);
#if CONFIG_PCF85063_ENABLE
    gpio_wakeup_disable(CONFIG_PCF85063_INT_GPIO);
#endif

    /* Hold all control and SPI pins at known levels before SSD1322 init.
     * CS is hardwired to GND, so the SSD1322 SPI is always selected — any
     * floating or transitioning MOSI/SCLK during bootloader can be interpreted
     * as random commands and cause the display to light up with garbage. */
    gpio_config_t early_pins = {
        .pin_bit_mask = (1ULL << PIN_NUM_RST) | (1ULL << PIN_NUM_DC) |
                        (1ULL << PIN_NUM_MOSI) | (1ULL << PIN_NUM_CLK) |
                        (1ULL << CONFIG_PIN_NS4168_CTRL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE, /* RST pull-down ensures SSD1322 stays in reset if GPIO floats during bootloader */
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&early_pins);
    gpio_set_level(PIN_NUM_RST, 0);        /* Keep SSD1322 in reset */
    gpio_set_level(PIN_NUM_MOSI, 0);       /* MOSI low */
    gpio_set_level(PIN_NUM_CLK, 0);        /* SCLK low */
    gpio_set_level(PIN_NUM_DC, 0);         /* DC low */
    gpio_set_level(CONFIG_PIN_NS4168_CTRL, 0); /* NS4168 shutdown */
    int64_t t1 = esp_timer_get_time();

    // Initialize SSD1322 driver first (display stays OFF until first frame rendered)
    ESP_ERROR_CHECK(ssd1322_init());
    int64_t t2 = esp_timer_get_time();

    // Always set timezone after wake (TZ env var is lost during deep sleep)
    wifi_set_timezone();

#if CONFIG_I2C_SCAN_AT_BOOT
    /* Debug-only: probe the shared I²C bus from 0x00..0x7F so we can see
     * which addresses actually ACK before any device-specific probe runs.
     * Config-gated; production builds leave it off (Kconfig default n). */
    i2c_bus_init();
    i2c_master_bus_handle_t scan_bus = i2c_bus_get();
    ESP_LOGW("I2C_SCAN", "scanning 0x00..0x7F on bus=%p", (void *)scan_bus);
    uint8_t scan_found = 0;
    for (uint8_t addr = 0; addr < 0x80; addr++) {
        if (i2c_master_probe(scan_bus, addr, 50) == ESP_OK) {
            ESP_LOGW("I2C_SCAN", "  ACK at 0x%02X", addr);
            scan_found++;
        }
    }
    ESP_LOGW("I2C_SCAN", "done — %u device(s) ACK'd", scan_found);
#endif

#if CONFIG_PCF85063_ENABLE
    pcf85063_init();
    apply_pcf85063_time();
    s_rtc_alarm_armed = restore_pcf85063_alarm_wakeup();
#endif
    int64_t t3 = esp_timer_get_time();

    // Initialize LVGL before WiFi (clean heap avoids allocation failures)
    ESP_ERROR_CHECK(lvgl_adapter_init());
    int64_t t4 = esp_timer_get_time();
    log_heap("lvgl_init");

    /* Route to one of two pages based on NVS state. No more init-both-then-swap:
     * clock and QR are independent LVGL screens, each loaded only on its own path.
     * Do this before the refresh worker starts: LVGL object construction and
     * lv_timer_handler() must never run concurrently. */
    wifi_creds_t boot_creds;
    bool has_creds = (wifi_creds_load(&boot_creds) == ESP_OK);
    s_normal_mode = has_creds;  /* unless provisioning later turns this off */

    if (has_creds) {
        ESP_ERROR_CHECK(ui_wrapper_init());
        /* Populate right-side alarm & button hint BEFORE the very first OLED
         * frame so the screen lights up with complete UI immediately; slow
         * sensor readings (SHTC3 indoor temp/humidity) fill in lazily in the
         * main loop without blocking button presses. */
        if (!clock_screen_is_night_time() && s_wake_kind != WAKE_RTC) {
            populate_offline_right_panel();
        }
    } else {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        char ap_ssid[32];
        snprintf(ap_ssid, sizeof(ap_ssid), "SlumberCube-%02X%02X", mac[4], mac[5]);
        config_screen_init(ap_ssid, CONFIG_WIFI_PROV_AP_PASSWORD);
        config_screen_show();
    }
    int64_t t5 = esp_timer_get_time();

    /* Force the first frame while no LVGL worker exists yet, so the active
     * screen reaches GDDRAM before the OLED is enabled. */
    lvgl_adapter_refr_now();
    int64_t t6 = esp_timer_get_time();

    // Turn on display AFTER first frame is in GDDRAM — eliminates white flash on wake
    ssd1322_display_on();
    int64_t t7 = esp_timer_get_time();

#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    /* Core hardware (NVS, SSD1322, RTC, LVGL, first frame) initialized cleanly;
     * confirm this OTA image so the bootloader cancels automatic rollback. */
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "OTA self-check passed; confirming running partition '%s'", running->label);
        esp_ota_mark_app_valid_cancel_rollback();
    }
#endif

    ESP_ERROR_CHECK(lvgl_adapter_start_task());

    // Brief settle before sensor I2C (display already rendered)
    vTaskDelay(pdMS_TO_TICKS(10));
    int64_t t8 = esp_timer_get_time();

    // ── 左键 (媒体) init FIRST so play/pause is ready immediately on display_on ──
    {
        button_config_t btn_cfg = {
            .short_press_time = 200,
            .long_press_time = 800,
        };
        button_gpio_config_t gpio_cfg = {
            .gpio_num = CONFIG_LEFT_BUTTON_GPIO,
            .active_level = 0,
            .enable_power_save = false,
        };
        esp_err_t err = iot_button_new_gpio_device(&btn_cfg, &gpio_cfg, &g_btn_left);
        if (err == ESP_OK) {
            iot_button_register_cb(g_btn_left, BUTTON_SINGLE_CLICK, NULL,
                                   left_short_click_cb, NULL);
            iot_button_register_cb(g_btn_left, BUTTON_DOUBLE_CLICK, NULL,
                                   left_double_click_cb, NULL);
            iot_button_register_cb(g_btn_left, BUTTON_LONG_PRESS_START, NULL,
                                   left_long_press_cb, NULL);
            ESP_LOGI(TAG, "左键 on IO%d (short=play/pause, double=snooze, long=next)",
                     CONFIG_LEFT_BUTTON_GPIO);
        } else {
            ESP_LOGE(TAG, "左键 init failed on IO%d: %s",
                     CONFIG_LEFT_BUTTON_GPIO, esp_err_to_name(err));
        }
    }

    /* Consume the physical press which caused a button wake.
     * IMPORTANT: Explicitly re-enable digital input + internal pull-up on
     * CONFIG_WAKEUP_GPIO BEFORE polling gpio_get_level(). On ESP32-C3 after
     * deep-sleep wakeup + gpio_wakeup_disable(), the input buffer (fun_ie)
     * is disabled so gpio_get_level() otherwise reads 0 forever and stalls
     * boot for the full 1500ms timeout! */
    if (s_wake_kind == WAKE_BTN) {
        gpio_config_t wake_in_cfg = {
            .pin_bit_mask = (1ULL << CONFIG_WAKEUP_GPIO),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&wake_in_cfg);

        int waited_ms = 0;
        while (gpio_get_level(CONFIG_WAKEUP_GPIO) == 0 && waited_ms < 1500) {
            vTaskDelay(pdMS_TO_TICKS(10));
            waited_ms += 10;
        }
        if (gpio_get_level(CONFIG_WAKEUP_GPIO) != 0) {
            if (waited_ms > 0) vTaskDelay(pdMS_TO_TICKS(20));  /* release debounce */
            s_ignore_wake_button_release = false;
            ESP_LOGI(TAG, "Wake button released after %d ms", waited_ms);
        } else {
            ESP_LOGW(TAG, "Wake button still held after %d ms; release will be consumed",
                     waited_ms);
        }
    }

    // ── 右键 (电源) (wake / switch playlist / sleep / night toggle / factory reset) ──
    {
        button_config_t btn_cfg = {
            .short_press_time = 250,
            .long_press_time = 2000,  /* 2s hold, fires on threshold before release */
        };
        button_gpio_config_t gpio_cfg = {
            .gpio_num = CONFIG_RIGHT_BUTTON_GPIO,
            .active_level = 0,
            .enable_power_save = false,
        };
        esp_err_t err = iot_button_new_gpio_device(&btn_cfg, &gpio_cfg, &g_btn_right);
        if (err == ESP_OK) {
            iot_button_register_cb(g_btn_right, BUTTON_SINGLE_CLICK, NULL,
                                   right_short_click_cb, NULL);
            iot_button_register_cb(g_btn_right, BUTTON_LONG_PRESS_START, NULL,
                                   right_long_press_cb, NULL);
            button_event_args_t triple_args = { .multiple_clicks.clicks = 3 };
            iot_button_register_cb(g_btn_right, BUTTON_MULTIPLE_CLICK, &triple_args,
                                   right_triple_click_cb, NULL);
            ESP_LOGI(TAG, "右键 on IO%d (short=switch playlist/sleep, long=night, triple=reset)",
                     CONFIG_RIGHT_BUTTON_GPIO);
        } else {
            ESP_LOGE(TAG, "右键 init failed on IO%d: %s",
                     CONFIG_RIGHT_BUTTON_GPIO, esp_err_to_name(err));
        }
    }

    int64_t t_post = esp_timer_get_time();

    serial_test_init();

    /* ── Boot timing summary (microseconds from app_main entry) ── */
    ESP_LOGI(TAG, "╔══════════════════════════════════════════╗");
    ESP_LOGI(TAG, "║  BOOT TIMING (us from app_main)          ║");
    ESP_LOGI(TAG, "╠══════════════════════════════════════════╣");
    ESP_LOGI(TAG, "║ GPIO early init:   %6lld us            ║", (long long)(t1 - t_boot));
    ESP_LOGI(TAG, "║ ssd1322_init:      %6lld us            ║", (long long)(t2 - t1));
    ESP_LOGI(TAG, "║ timezone+RTC:      %6lld us            ║", (long long)(t3 - t2));
    ESP_LOGI(TAG, "║ lvgl_adapter_init: %6lld us            ║", (long long)(t4 - t3));
    ESP_LOGI(TAG, "║ LVGL wait+UI init: %6lld us            ║", (long long)(t5 - t4));
    ESP_LOGI(TAG, "║ lv_refr_now:       %6lld us            ║", (long long)(t6 - t5));
    ESP_LOGI(TAG, "║ display_on:        %6lld us            ║", (long long)(t7 - t6));
    ESP_LOGI(TAG, "║ post-display wait: %6lld us            ║", (long long)(t8 - t7));
    ESP_LOGI(TAG, "║ button init:       %6lld us            ║", (long long)(t_post - t8));
    ESP_LOGI(TAG, "╠══════════════════════════════════════════╣");
    ESP_LOGI(TAG, "║ TOTAL to display:  %6lld us  (%lld ms) ║",
             (long long)(t7 - t_boot), (long long)((t7 - t_boot) / 1000));
    ESP_LOGI(TAG, "║ TOTAL to post-init:%6lld us  (%lld ms) ║",
             (long long)(t_post - t_boot), (long long)((t_post - t_boot) / 1000));
    ESP_LOGI(TAG, "╚══════════════════════════════════════════╝");

    /* The BLE controller needs one sizeable contiguous allocation.  Bring it
     * up before Wi-Fi and the audio stream consume the heap; this only starts
     * the NimBLE host task and does not scan or connect to the night light. */
#if CONFIG_AUDIO_ENABLE && CONFIG_BLE_LIGHT_ENABLE
    if (s_normal_mode) {
        esp_err_t ble_err = ble_light_init();
        if (ble_err != ESP_OK) {
            ESP_LOGW(TAG, "BLE night light unavailable: %s", esp_err_to_name(ble_err));
        }
        log_heap("ble_light_init");
        update_ble_light_status();
    }
#endif

    /* Do NOT block boot on SHTC3 warm-up (previously up to 800ms delay before
     * entering the main loop). Buttons are already armed and the right-side UI
     * is already visible on frame 0; indoor temp/humidity will be polled
     * lazily inside the main loop without delaying Left-button playback. */
    if (!clock_screen_is_night_time()) {
        /* First-boot provisioning: if NVS has no creds (and the user hasn't
         * disabled auto-provisioning in menuconfig), run the SoftAP captive
         * portal BEFORE attempting STA. This blocks until the user submits
         * creds OR times out. */
#if CONFIG_WIFI_PROV_AUTO_ON_FIRST_BOOT
        if (!has_creds) {
            ESP_LOGW(TAG, "No NVS creds, entering provisioning");
            wifi_ensure_netif();
            s_in_provisioning = true;
            wifi_prov_result_t pr = wifi_provisioning_run();
            s_in_provisioning = false;
            if (pr == WIFI_PROV_OK) {
                /* Creds are now in NVS. Reboot so the device starts clean
                 * (driver init, SNTP, audio) on the freshly-saved WiFi. */
                ESP_LOGI(TAG, "Credentials saved — rebooting into normal mode");
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
            /* Triple-click during the boot-time portal aborts provisioning
             * and notifies us. Honour it now — before any wifi/audio init —
             * so the user doesn't sit through 30s of retries. */
            uint32_t peek_bits = 0;
            xTaskNotifyWait(0, EVENT_PROVISIONING_REQUEST, &peek_bits, 0);
            if (peek_bits & EVENT_PROVISIONING_REQUEST) {
                do_factory_reset();
            }
            ESP_LOGW(TAG, "Provisioning did not save creds, clock-only mode (no WiFi)");
            s_normal_mode = false;  /* no creds → no audio, no SHTC3 */
        }
#endif

        /* ── Networking: only RTC alarm goes online. ────────────── */

        if (s_wake_kind != WAKE_RTC) {
            ESP_LOGI(TAG, "No-network display ready immediately (wake=%d)", s_wake_kind);
        } else {
            /* ── RTC alarm wake: dispatch async Wi-Fi + API + audio worker ──
             * Runs off the main task so buttons (sleep / stop / snooze) stay
             * immediately responsive even during 30s Wi-Fi or buffer waits. */
#if CONFIG_AUDIO_ENABLE
            if (s_normal_mode) {
                start_net_worker(NET_JOB_RTC_ALARM);
            }
#endif
        }
    } else {
        /* Night mode — but if no creds are saved, still need provisioning,
         * otherwise the user can never get WiFi set up. */
#if CONFIG_WIFI_PROV_AUTO_ON_FIRST_BOOT
        if (!has_creds) {
            ESP_LOGW(TAG, "No NVS creds (night mode), entering provisioning");
            wifi_ensure_netif();
            s_in_provisioning = true;
            wifi_prov_result_t pr = wifi_provisioning_run();
            s_in_provisioning = false;
            if (pr == WIFI_PROV_OK) {
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
            uint32_t peek_bits2 = 0;
            xTaskNotifyWait(0, EVENT_PROVISIONING_REQUEST, &peek_bits2, 0);
            if (peek_bits2 & EVENT_PROVISIONING_REQUEST) {
                do_factory_reset();
            }
        } else {
            ESP_LOGI(TAG, "Night mode, display only");
        }
#else
        ESP_LOGI(TAG, "Night mode, display only");
#endif
    }

    ESP_LOGI(TAG, "Running for %d seconds before sleep, button wakes", CONFIG_ACTIVE_DURATION_SECS);

    // ── Main loop: event-driven with 1s tick timeout ──
    bool indoor_loaded = false;
    for (uint32_t tick = 0; tick < (uint32_t)CONFIG_ACTIVE_DURATION_SECS; tick++) {
        uint32_t notified = 0;
        /* On tick 0, check immediately (0ms wait) for any button pressed during
         * boot so playback starts without waiting for the first 1s tick. */
        TickType_t wait_ticks = (tick == 0) ? 0 : pdMS_TO_TICKS(1000);
        xTaskNotifyWait(0, EVENT_BUTTON_MASK, &notified, wait_ticks);

#if CONFIG_AUDIO_ENABLE && CONFIG_BLE_LIGHT_ENABLE
        update_ble_light_status();
#endif

        /* 右键 short click → sleep (cancels any in-flight network/audio work) */
        if (notified & EVENT_SLEEP_PENDING) {
#if CONFIG_AUDIO_ENABLE
            cancel_net_worker();
#endif
            break;
        }

        /* 左键 double click → Snooze (sleep for CONFIG_SNOOZE_DURATION_MINS min) */
        if (notified & EVENT_SNOOZE) {
#if CONFIG_AUDIO_ENABLE
            cancel_net_worker();
            audio_engine_stop(false);
            s_audio_playing = false;
            clock_screen_set_audio_indicator(false);
#endif
            char snooze_msg[32];
            snprintf(snooze_msg, sizeof(snooze_msg), "贪睡 %d 分钟",
                     CONFIG_SNOOZE_DURATION_MINS);
            clock_screen_set_station_name(snooze_msg);
            vTaskDelay(pdMS_TO_TICKS(1200));
            s_snooze_requested = true;
            break;
        }

        /* 右键 triple-click → factory reset */
        if (notified & EVENT_PROVISIONING_REQUEST) {
            do_factory_reset();
        }

        /* IO3 long press → apply night mode switch (deferred from callback) */
        if (notified & EVENT_NIGHT_TOGGLE) {
            bool is_night = clock_screen_is_night_time();
            clock_screen_set_night_mode(is_night);
            ESP_LOGI(TAG, "Night mode applied: %d (override=%d)",
                     is_night, (int)clock_screen_get_night_override());
        }

#if CONFIG_AUDIO_ENABLE
        /* AUDIO TOGGLE BEFORE NTP: a stop-press must take effect immediately
         * — cancel any in-flight connect/buffering or stop active audio. */
        if (notified & EVENT_AUDIO_TOGGLE) {
            if (s_audio_playing || audio_engine_is_active() || s_net_worker_busy) {
                cancel_net_worker();
                audio_engine_stop(false);
                agent_api_clear_track();
                clock_screen_set_audio_indicator(false);
                clock_screen_set_station_name("Stopped");
                s_audio_playing = false;
                s_using_fallback_alarm = false;
                s_playlist_banner_ticks = 0;
            } else {
                clock_screen_set_station_name(wifi_is_connected() ? "获取歌单..." : "连接WiFi...");
                start_net_worker(NET_JOB_PLAY);
            }
        }

        if (notified & EVENT_NTP_SYNC) {
            start_ntp_sync_task("ntp_sync");
        }

        /* 左键 long press → next track (async, I2S kept alive) */
        if (notified & EVENT_NEXT_TRACK) {
            ESP_LOGI(TAG, "Next track requested");
            if (s_net_worker_busy) {
                cancel_net_worker();
            }
            s_using_fallback_alarm = false;
            s_playlist_banner_ticks = 0;
            start_net_worker(NET_JOB_NEXT);
        }

        /* 右键 short press while playing → switch to next playlist in pool */
        if (notified & EVENT_NEXT_PLAYLIST) {
            ESP_LOGI(TAG, "Switch playlist requested");
            if (s_net_worker_busy) {
                cancel_net_worker();
            }
            s_using_fallback_alarm = false;
            s_playlist_banner_ticks = 0;
            start_net_worker(NET_JOB_NEXT_PLAYLIST);
        }

        /* After showing the new playlist name for ~2s, switch label to the song title */
        if (s_playlist_banner_ticks > 0 && s_audio_playing && !s_net_worker_busy) {
            if (--s_playlist_banner_ticks == 0) {
                const char *title = agent_api_get_display_title();
                if (title) clock_screen_set_station_name(title);
            }
        }

        /* Deterministic auto-advance via audio_engine state machine */
        if (s_audio_playing && !s_net_worker_busy) {
            audio_engine_state_t ast = audio_engine_get_state();
            if (s_using_fallback_alarm) {
                if (ast != AUDIO_ENGINE_FALLBACK) {
                    clock_screen_set_audio_indicator(false);
                    s_using_fallback_alarm = false;
                    s_audio_playing = false;
                }
            } else if (ast == AUDIO_ENGINE_FINISHED || ast == AUDIO_ENGINE_ERROR) {
                const char *title = agent_api_get_display_title();
                ESP_LOGI(TAG, "Track ended (state=%d): '%s', advancing",
                         (int)ast, title ? title : "unknown");
                s_audio_playing = false;
                start_net_worker(NET_JOB_NEXT);
            }
        }
#endif

        /* Lazy indoor SHTC3 poll: try on initial ticks until first valid reading
         * lands (non-blocking — button presses are handled above first), then
         * refresh every 60s to keep sensor average current ~0.13 uA. */
        if (s_normal_mode && !notified && ((!indoor_loaded && tick <= 3) || (tick > 0 && tick % 60 == 0))) {
            float t = 0, h = 0;
            if (shtc3_read(&t, &h)) {
                indoor_loaded = true;
                agent_api_set_indoor_env(t, h);
                const weather_data_t *w = agent_api_get_weather();
                if (w && w->valid) {
                    clock_screen_set_indoor_env(t, h);
                } else {
                    clock_screen_set_indoor_full(t, h);
                }
            }
        }

        /* Periodic heap check every 60s */
        if (tick % 60 == 0) {
            log_heap("active_loop");
        }

        /* Note: lvgl_task already runs lv_timer_handler() + ui_tick() on its
         * own adaptive schedule — no redundant per-second full flush here. */
    }

    ESP_LOGI(TAG, "Time to sleep, turning off display");
    log_heap("pre_sleep");

    /* Stop any async network worker and audio engine BEFORE deleting I2S. */
#if CONFIG_AUDIO_ENABLE
    cancel_net_worker();
    audio_engine_deinit();
#endif

    /* Stop rendering before releasing the canvas memory it may read. */
    lvgl_adapter_stop_task();

    /* Free the packed I4 canvas buffer (~8KB) — safe, worker is stopped. */
    clock_screen_deinit();

    /* Kill display and amp after audio tasks are stopped */
    ssd1322_display_off();
    gpio_set_level(CONFIG_PIN_NS4168_CTRL, 0);

    // Drive RST low and hold through deep sleep to prevent SSD1322 from
    // exiting reset during wake transition (which causes white flash)
    gpio_set_level(PIN_NUM_RST, 0);
    gpio_hold_en(PIN_NUM_RST);

    // Hold NS4168 CTRL low through deep sleep to keep audio amp off
    gpio_hold_en(CONFIG_PIN_NS4168_CTRL);

    /* Enable internal pull-up on wakeup GPIO for reliable deep-sleep wake */
    gpio_set_pull_mode(CONFIG_WAKEUP_GPIO, GPIO_PULLUP_ONLY);
    gpio_hold_en(CONFIG_WAKEUP_GPIO);

    uint64_t wake_mask = (1ULL << CONFIG_WAKEUP_GPIO);

#if CONFIG_PCF85063_ENABLE
    if (s_rtc_alarm_armed) {
        wake_mask |= (1ULL << CONFIG_PCF85063_INT_GPIO);
        gpio_hold_en(CONFIG_PCF85063_INT_GPIO);
    }
#endif

    /* ESP32-C3 needs the global gate in addition to per-pad hold bits while
     * the digital GPIO domain is powered down. Disable it immediately after
     * the next wake (near the top of app_main). */
#if !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
    gpio_deep_sleep_hold_en();
#endif

#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
    esp_deep_sleep_enable_gpio_wakeup(wake_mask, ESP_GPIO_WAKEUP_GPIO_LOW);
    ESP_LOGI(TAG, "GPIO wake mask: 0x%llX", (unsigned long long)wake_mask);
#else
    ESP_LOGW(TAG, "GPIO deep sleep wakeup not supported on this chip, wake by timer only");
#endif

    if (s_snooze_requested) {
        uint64_t snooze_us = (uint64_t)CONFIG_SNOOZE_DURATION_MINS * 60ULL * 1000000ULL;
        esp_sleep_enable_timer_wakeup(snooze_us);
        ESP_LOGI(TAG, "Snooze armed: timer wakeup in %d min", CONFIG_SNOOZE_DURATION_MINS);
    } else {
#if CONFIG_PCF85063_ENABLE
        /* Fall back to internal RTC timer only when PCF85063 is unavailable;
         * a server-disabled alarm must NOT auto-wake either.
         * s_rtc_alarm_armed was set by arm_pcf85063_alarm_wakeup() right after
         * the /api/esp fetch, not here in the sleep path.
         * When the agent is disabled entirely, skip ALL automatic wakeup —
         * the device only wakes on button press. */
        const agent_alarm_t *srv_alarm = agent_api_get_alarm();
        bool user_disabled = (srv_alarm && srv_alarm->disabled);
        bool agent_off = false;
        {
            agent_config_t acfg;
            agent_off = (agent_config_load(&acfg) == ESP_OK && !acfg.enabled);
        }
        if (!s_rtc_alarm_armed && !user_disabled && !agent_off)
#endif
        {
            /* Only use the internal RTC timer when PCF85063 is absent.
             * When PCF85063 IS present but the server alarm was invalid,
             * s_rtc_alarm_armed stays false — skip ALL auto-wakeup.
             * The alarm comes exclusively from the server; no fallback
             * to CONFIG_WAKEUP_HOUR/MINUTE. */
#if CONFIG_PCF85063_ENABLE
            if (pcf85063_is_present()) {
                ESP_LOGI(TAG, "No valid server alarm, skipping timer wakeup");
            } else
#endif
            {
                time_t now = time(NULL);
                struct tm tm_now = {0}; localtime_r(&now, &tm_now);
                struct tm tm_wake = tm_now;
                tm_wake.tm_hour = CONFIG_WAKEUP_HOUR;
                tm_wake.tm_min = CONFIG_WAKEUP_MINUTE;
                tm_wake.tm_sec = 0;
                time_t wake_time = mktime(&tm_wake);
                if (wake_time <= now) wake_time += 24 * 60 * 60;
                uint64_t sleep_us = (uint64_t)(wake_time - now) * 1000000ULL;
                esp_sleep_enable_timer_wakeup(sleep_us);
                ESP_LOGI(TAG, "Timer wakeup in %llu min (%02d:%02d)",
                         (unsigned long long)(sleep_us / 60000000),
                         CONFIG_WAKEUP_HOUR, CONFIG_WAKEUP_MINUTE);
            }
        }
    }

    // Enter deep sleep (brief delay so UART TX finishes before RTC domain powers down)
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_deep_sleep_start();
}
