#include "agent_api.h"
#include "agent_config.h"
#include "product_utils.h"
#include "wifi.h"
#include "shtc3.h"
#if CONFIG_PCF85063_ENABLE
#include "pcf85063.h"
#endif

#include "esp_http_client.h"
#include "esp_log.h"
#include "cJSON.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

static const char *TAG = "AGENT_API";

#define AGENT_API_DEFAULT_HOST "192.168.8.192"
#define AGENT_API_PORT         3000
#define AGENT_API_PATH         "/api/esp"

static float s_indoor_t = NAN;
static float s_indoor_h = NAN;
static const char *s_wake_source = NULL;

static agent_config_t s_agent = {
    .host    = AGENT_API_DEFAULT_HOST,
    .enabled = false,
};
static bool s_agent_loaded = false;
static volatile bool s_cancel_requested = false;

static weather_data_t s_weather = {0};
static agent_alarm_t  s_alarm   = {0};
static agent_track_t  s_track   = { .volume_pct = -1 };

/* Static HTTP response buffer: eliminates repeated 2 KB heap alloc/free churn */
static char s_resp_buf[2048];
static char s_http_date_hdr[48];

void agent_api_set_wake_source(const char *source)
{
    s_wake_source = source;
}

void agent_api_set_indoor_env(float temp_c, float humidity)
{
    s_indoor_t = temp_c;
    s_indoor_h = humidity;
}

void agent_api_reload_config(void)
{
    s_agent_loaded = false;
}

void agent_api_request_cancel(void)
{
    s_cancel_requested = true;
}

void agent_api_clear_cancel(void)
{
    s_cancel_requested = false;
}

static void ensure_agent_config(void)
{
    if (s_agent_loaded) return;

    agent_config_t loaded = {0};
    esp_err_t err = agent_config_load(&loaded);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "agent_config_load failed (%s), defaulting to disabled",
                 esp_err_to_name(err));
        strncpy(s_agent.host, AGENT_API_DEFAULT_HOST, sizeof(s_agent.host) - 1);
        s_agent.host[sizeof(s_agent.host) - 1] = '\0';
        s_agent.enabled = false;
    } else {
        s_agent = loaded;
    }
    s_agent_loaded = true;
    ESP_LOGI(TAG, "Agent: %s, host='%s'",
             s_agent.enabled ? "enabled" : "disabled", s_agent.host);
}

static void build_api_url(char *out, size_t out_size, const char *suffix)
{
    if (isnan(s_indoor_t)) {
        float t, h;
        if (shtc3_read(&t, &h)) {
            s_indoor_t = t;
            s_indoor_h = h;
        }
    }

    char qs[96] = {0};
    int off = 0;
    if (s_wake_source) {
        off += snprintf(qs + off, sizeof(qs) - (size_t)off, "?wake=%s", s_wake_source);
    }
    if (!isnan(s_indoor_t)) {
        off += snprintf(qs + off, sizeof(qs) - (size_t)off, "%ct=%.1f&h=%.0f",
                        off > 0 ? '&' : '?', s_indoor_t, s_indoor_h);
    }

    snprintf(out, out_size, "http://%s:%d%s/%s%s%s",
             s_agent.host, AGENT_API_PORT, AGENT_API_PATH,
             wifi_get_device_id(), suffix ? suffix : "", qs);
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Date") == 0) {
            strncpy(s_http_date_hdr, evt->header_value, sizeof(s_http_date_hdr) - 1);
            s_http_date_hdr[sizeof(s_http_date_hdr) - 1] = '\0';
        }
    }
    return ESP_OK;
}

static void maybe_sync_time_from_http_date(void)
{
    if (s_http_date_hdr[0] == '\0' || wifi_is_time_synced()) return;

    time_t http_utc = 0;
    if (!http_date_parse_gmt(s_http_date_hdr, &http_utc)) return;

    time_t now = time(NULL);
    int64_t diff = (int64_t)http_utc - (int64_t)now;
    if (diff < 0) diff = -diff;
    if (now < 1735689600LL || diff > 10) {
        struct timeval tv = { .tv_sec = http_utc, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "Time fallback applied from HTTP Date: %s", s_http_date_hdr);
#if CONFIG_PCF85063_ENABLE
        if (pcf85063_is_present()) {
            pcf85063_sync_from_system();
        }
#endif
    }
}

static int json_item_to_int(const cJSON *item)
{
    if (!item) return 0;
    if (cJSON_IsNumber(item)) return (int)lround(item->valuedouble);
    if (cJSON_IsString(item) && item->valuestring) return atoi(item->valuestring);
    return 0;
}

static void alarm_save_if_changed(const agent_alarm_t *cfg)
{
    if (!cfg || (!cfg->valid && !cfg->disabled)) return;

    static bool s_have_saved = false;
    static agent_alarm_t s_last_saved = {0};
    if (s_have_saved && memcmp(&s_last_saved, cfg, sizeof(*cfg)) == 0) {
        return;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("alarm_cfg", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open('alarm_cfg') failed: %s", esp_err_to_name(err));
        return;
    }

    uint8_t flags = (cfg->valid ? 0x01u : 0u) |
                    (cfg->disabled ? 0x02u : 0u) |
                    (cfg->weekend_saturday ? 0x04u : 0u) |
                    (cfg->weekend_sunday ? 0x08u : 0u);
    err = nvs_set_u8(handle, "flags", flags);
    if (err == ESP_OK) err = nvs_set_u8(handle, "hour", cfg->hour);
    if (err == ESP_OK) err = nvs_set_u8(handle, "minute", cfg->minute);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);

    if (err == ESP_OK) {
        s_last_saved = *cfg;
        s_have_saved = true;
        ESP_LOGI(TAG, "Alarm persisted to NVS (valid=%d dis=%d %02u:%02u sat=%d sun=%d)",
                 cfg->valid, cfg->disabled, cfg->hour, cfg->minute,
                 cfg->weekend_saturday, cfg->weekend_sunday);
    }
}

esp_err_t agent_api_load_persisted_alarm(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("alarm_cfg", NVS_READONLY, &handle);
    if (err != ESP_OK) return err;

    uint8_t flags = 0, hour = 0, minute = 0;
    err = nvs_get_u8(handle, "flags", &flags);
    if (err == ESP_OK) err = nvs_get_u8(handle, "hour", &hour);
    if (err == ESP_OK) err = nvs_get_u8(handle, "minute", &minute);
    nvs_close(handle);

    if (err != ESP_OK || hour > 23 || minute > 59) return ESP_ERR_INVALID_STATE;

    s_alarm.valid            = (flags & 0x01u) != 0;
    s_alarm.disabled         = (flags & 0x02u) != 0;
    s_alarm.weekend_saturday = (flags & 0x04u) != 0;
    s_alarm.weekend_sunday   = (flags & 0x08u) != 0;
    s_alarm.hour             = hour;
    s_alarm.minute           = minute;

    ESP_LOGI(TAG, "Loaded persisted alarm: valid=%d dis=%d %02u:%02u sat=%d sun=%d",
             s_alarm.valid, s_alarm.disabled, s_alarm.hour, s_alarm.minute,
             s_alarm.weekend_saturday, s_alarm.weekend_sunday);
    return ESP_OK;
}

static void parse_weather(const cJSON *root)
{
    const cJSON *jw = cJSON_GetObjectItem(root, "weather");
    if (!jw || !cJSON_IsObject(jw)) {
        ESP_LOGW(TAG, "No weather block in /api/esp");
        return;
    }

    weather_data_t w = {0};
    daily_forecast_t *d = &w.daily[0];
    d->current  = json_item_to_int(cJSON_GetObjectItem(jw, "temp"));
    d->high     = json_item_to_int(cJSON_GetObjectItem(jw, "tempMax"));
    d->low      = json_item_to_int(cJSON_GetObjectItem(jw, "tempMin"));
    d->humidity = json_item_to_int(cJSON_GetObjectItem(jw, "humidity"));

    const cJSON *jt = cJSON_GetObjectItem(jw, "text");
    const cJSON *jd = cJSON_GetObjectItem(jw, "textDay");
    const cJSON *jn = cJSON_GetObjectItem(jw, "textNight");
    if (cJSON_IsString(jt) && jt->valuestring)
        strncpy(d->current_text, jt->valuestring, sizeof(d->current_text) - 1);
    if (cJSON_IsString(jd) && jd->valuestring)
        strncpy(d->day_text, jd->valuestring, sizeof(d->day_text) - 1);
    if (cJSON_IsString(jn) && jn->valuestring)
        strncpy(d->night_text, jn->valuestring, sizeof(d->night_text) - 1);

    if (d->current == 0 && d->high == 0 && d->low == 0 && d->current_text[0] == '\0') {
        ESP_LOGW(TAG, "Weather block empty, keeping previous");
        return;
    }

    time_t now = time(NULL);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    d->month = tm_now.tm_mon + 1;
    d->day   = tm_now.tm_mday;
    w.count = 1;
    w.valid = true;
    w.fetch_time = now;
    s_weather = w;

    ESP_LOGI(TAG, "Weather: %s %d° hi=%d° lo=%d° humid=%d%%",
             d->current_text, d->current, d->high, d->low, d->humidity);
}

static void parse_track(const cJSON *root)
{
    memset(&s_track, 0, sizeof(s_track));
    s_track.volume_pct = -1;

    const cJSON *j_url  = cJSON_GetObjectItem(root, "url");
    const cJSON *j_name = cJSON_GetObjectItem(root, "name");
    const cJSON *j_song = cJSON_GetObjectItem(root, "song");
    const cJSON *j_vol  = cJSON_GetObjectItem(root, "volume");

    if (cJSON_IsString(j_url) && j_url->valuestring && j_url->valuestring[0]) {
        strncpy(s_track.url, j_url->valuestring, sizeof(s_track.url) - 1);
    }
    if (cJSON_IsString(j_name) && j_name->valuestring) {
        strncpy(s_track.station, j_name->valuestring, sizeof(s_track.station) - 1);
    }
    if (cJSON_IsString(j_song) && j_song->valuestring) {
        strncpy(s_track.song, j_song->valuestring, sizeof(s_track.song) - 1);
    }
    if (cJSON_IsNumber(j_vol)) {
        int v = (int)lround(j_vol->valuedouble);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        s_track.volume_pct = v;
        ESP_LOGI(TAG, "Track volume=%d%%", v);
    }
    if (s_track.url[0]) {
        ESP_LOGI(TAG, "Track: '%s' — '%s' -> %s",
                 s_track.station, s_track.song, s_track.url);
    }
}

static void parse_alarm(const cJSON *root)
{
    const cJSON *ja = cJSON_GetObjectItem(root, "alarm");
    if (!ja || !cJSON_IsObject(ja)) return;

    const cJSON *j_en = cJSON_GetObjectItem(ja, "enabled");
    if (!j_en || !cJSON_IsBool(j_en)) return;

    if (cJSON_IsFalse(j_en)) {
        s_alarm.valid = false;
        s_alarm.disabled = true;
        alarm_save_if_changed(&s_alarm);
        ESP_LOGI(TAG, "Alarm: server disabled");
        return;
    }

    const cJSON *j_time = cJSON_GetObjectItem(ja, "time");
    if (!cJSON_IsString(j_time) || !j_time->valuestring) return;

    int h = 0, m = 0;
    if (sscanf(j_time->valuestring, "%2d:%2d", &h, &m) != 2 ||
        h < 0 || h > 23 || m < 0 || m > 59) {
        return;
    }

    const cJSON *j_sat = cJSON_GetObjectItem(ja, "weekend_saturday");
    const cJSON *j_sun = cJSON_GetObjectItem(ja, "weekend_sunday");
    s_alarm.hour             = (uint8_t)h;
    s_alarm.minute           = (uint8_t)m;
    s_alarm.valid            = true;
    s_alarm.disabled         = false;
    s_alarm.weekend_saturday = (cJSON_IsBool(j_sat) && cJSON_IsTrue(j_sat));
    s_alarm.weekend_sunday   = (cJSON_IsBool(j_sun) && cJSON_IsTrue(j_sun));
    alarm_save_if_changed(&s_alarm);

    ESP_LOGI(TAG, "Alarm: %02d:%02d (sat=%d sun=%d)",
             h, m, s_alarm.weekend_saturday, s_alarm.weekend_sunday);
}

static esp_err_t agent_api_fetch_endpoint(const char *suffix)
{
    ensure_agent_config();
    if (!s_agent.enabled) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    char url[384];
    build_api_url(url, sizeof(url), suffix);
    ESP_LOGI(TAG, "GET %s", url);

    cJSON *root = NULL;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (s_cancel_requested) return ESP_ERR_INVALID_STATE;
        if (attempt > 0) {
            ESP_LOGW(TAG, "Retrying /api/esp after 2s");
            for (int d = 0; d < 20 && !s_cancel_requested; d++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (s_cancel_requested) return ESP_ERR_INVALID_STATE;
        }

        s_http_date_hdr[0] = '\0';
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = 10000,
            .buffer_size = 512,
            .event_handler = http_event_handler,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) continue;

        if (esp_http_client_open(client, 0) != ESP_OK) {
            esp_http_client_cleanup(client);
            continue;
        }

        int hdr = esp_http_client_fetch_headers(client);
        if (hdr < 0 && hdr != -1) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            continue;
        }

        int len = 0;
        while (len < (int)sizeof(s_resp_buf) - 1) {
            int r = esp_http_client_read(client, s_resp_buf + len,
                                         sizeof(s_resp_buf) - 1 - len);
            if (r <= 0) break;
            len += r;
        }
        s_resp_buf[len] = '\0';

        int status = esp_http_client_get_status_code(client);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        maybe_sync_time_from_http_date();

        if (status != 200 || len == 0) {
            ESP_LOGW(TAG, "/api/esp HTTP %d (%d bytes)", status, len);
            continue;
        }

        root = cJSON_Parse(s_resp_buf);
        if (root) break;
        ESP_LOGW(TAG, "/api/esp JSON parse failed");
    }

    if (!root) return ESP_FAIL;

    parse_weather(root);
    parse_track(root);
    parse_alarm(root);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t agent_api_fetch(void)
{
    return agent_api_fetch_endpoint("");
}

esp_err_t agent_api_next_playlist(void)
{
    return agent_api_fetch_endpoint("/next-playlist");
}

const weather_data_t *agent_api_get_weather(void)
{
    return &s_weather;
}

const agent_alarm_t *agent_api_get_alarm(void)
{
    return &s_alarm;
}

const agent_track_t *agent_api_get_track(void)
{
    return &s_track;
}

const char *agent_api_get_display_title(void)
{
    if (s_track.song[0]) return s_track.song;
    if (s_track.station[0]) return s_track.station;
    return NULL;
}

void agent_api_clear_track(void)
{
    s_track.url[0] = '\0';
}
