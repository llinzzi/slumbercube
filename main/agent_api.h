#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define WEATHER_MAX_DAYS 1

typedef struct {
    int high;               /* tempMax — today's day high */
    int low;                /* tempMin — today's night low */
    int current;            /* temp    — current observed */
    int humidity;           /* humidity % */
    char day_text[16];      /* textDay   — e.g. "多云" */
    char night_text[16];    /* textNight */
    char current_text[16];  /* text      — current observation */
    int month;              /* 1-12 */
    int day;                /* 1-31 */
} daily_forecast_t;

typedef struct {
    daily_forecast_t daily[WEATHER_MAX_DAYS];
    int count;
    bool valid;
    time_t fetch_time;
} weather_data_t;

typedef struct {
    bool valid;             /* true after a successful parse of time/weekend flags */
    bool disabled;          /* server explicitly sent enabled=false */
    uint8_t hour;
    uint8_t minute;
    bool weekend_saturday;  /* false -> skip alarm on Saturday */
    bool weekend_sunday;    /* false -> skip alarm on Sunday */
} agent_alarm_t;

typedef struct {
    char url[256];
    char station[64];
    char song[128];
    int volume_pct;         /* -1 = not provided by server (use Kconfig default) */
} agent_track_t;

#ifdef __cplusplus
extern "C" {
#endif

/* Set wake source ("rtc", "btn", "sys") appended as ?wake=... */
void agent_api_set_wake_source(const char *source);

/* Update indoor temp/humidity sent as ?t=&h= on the next fetch. */
void agent_api_set_indoor_env(float temp_c, float humidity);

/* Load persisted server alarm rule from NVS ("alarm_cfg") at boot so offline
 * weekend checks and next-day RTC re-arming work without network access. */
esp_err_t agent_api_load_persisted_alarm(void);

/* Force reload of agent_cfg from NVS on next fetch. */
void agent_api_reload_config(void);

/* Cancel / clear cancellation of in-flight /api/esp retries. */
void agent_api_request_cancel(void);
void agent_api_clear_cancel(void);

/* Fetch GET http://{host}:3000/api/esp/{device_id}, parse weather/track/alarm,
 * persist alarm changes to NVS, and apply HTTP Date fallback time sync if SNTP
 * hasn't synced yet.
 * Returns:
 *   ESP_OK                : fetched & parsed cleanly
 *   ESP_ERR_NOT_SUPPORTED : agent disabled in NVS config
 *   ESP_ERR_INVALID_STATE : cancelled by user button
 *   ESP_FAIL              : network / HTTP / JSON failure
 */
esp_err_t agent_api_fetch(void);

/* Switch to the next playlist in the server's active pool via
 * GET http://{host}:3000/api/esp/{device_id}/next-playlist and parse the
 * returned track/weather/alarm payload identically to agent_api_fetch(). */
esp_err_t agent_api_next_playlist(void);

const weather_data_t *agent_api_get_weather(void);
const agent_alarm_t  *agent_api_get_alarm(void);
const agent_track_t  *agent_api_get_track(void);

/* Display title for the current track: song > station > NULL. */
const char *agent_api_get_display_title(void);

/* Clear cached track URL so the next play triggers a fresh fetch. */
void agent_api_clear_track(void);

#ifdef __cplusplus
}
#endif
