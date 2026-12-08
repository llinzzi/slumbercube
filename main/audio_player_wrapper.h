#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define WEATHER_MAX_DAYS 1  /* /api/esp returns single-day conditions */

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

#ifdef __cplusplus
extern "C" {
#endif

/* Alarm config parsed from /api/esp "alarm" field (HH:MM string). */
typedef struct {
    bool valid;            /* true after a successful parse of time/weekend flags */
    bool disabled;         /* server explicitly sent enabled=false → fully off */
    uint8_t hour;
    uint8_t minute;
    bool weekend_saturday; /* false → skip alarm on Saturday */
    bool weekend_sunday;   /* false → skip alarm on Sunday */
} audio_alarm_config_t;

esp_err_t audio_init(void);
esp_err_t audio_play_url(void);
esp_err_t audio_stop(void);
void audio_deinit(void);
const char *audio_get_station_name(void);

/* Fetch /api/esp and parse both weather + radio URL from the response.
 * Call this once at boot; audio_play_url() reuses the cached URL. */
esp_err_t audio_fetch_api(void);

/* Cached weather parsed from the latest /api/esp response.
 * Returns a pointer to a static struct (valid= false until first fetch). */
const weather_data_t *audio_get_weather(void);

/* True when the current track has finished (decoder idle) or no track is
 * active. Poll this to auto-advance to the next song. */
bool audio_is_finished(void);

/* Returns download progress 0-100, or -1 if unknown/not playing. */
int audio_get_progress(void);

/* True if a non-empty radio URL is cached (from the last /api/esp fetch).
 * Used to skip audio_play_url() when the server returned no URL. */
bool audio_radio_url_is_set(void);


/* Cache latest indoor temp/RH from on-board SHTC3 sensor.
 * Passed as query params (?t=&h=) on the next /api/esp fetch.
 * Pass NAN for both values on sensor-less hardware — query params omitted. */
void audio_set_indoor_env(float temp_c, float humidity);

/* Set wake source for this cycle ("rtc", "btn", or NULL for cold boot).
 * Must be called once at boot before any /api/esp fetch.
 * The source is appended as ?wake=... on all /api/esp requests. */
void audio_set_wake_source(const char *source);

/* Alarm time from the latest /api/esp response (or NVS-persisted copy loaded
 * at boot). Returns pointer to static struct. */
const audio_alarm_config_t *audio_get_alarm_config(void);

/* Load the last persisted server alarm rule from NVS ("alarm_cfg").
 * Allows offline weekend-skip checks and re-arming the next eligible day
 * even if an RTC wake cannot reach the server. */
esp_err_t audio_load_persisted_alarm(void);

/* Local synthesized fallback alarm tone (no Flash audio assets required).
 * Starts a gentle fade-in dual-tone chime on I2S when an RTC alarm wake
 * cannot play online audio. Safe to stop via audio_stop_fallback_alarm(). */
esp_err_t audio_play_fallback_alarm(void);
void audio_stop_fallback_alarm(void);
bool audio_is_fallback_alarm_playing(void);

/* Stop active HTTP/decoder playback while keeping the I2S channel & mixer
 * alive for fast, pop-free track changes (skip / auto-advance). */
esp_err_t audio_stop_track_only(void);

/* Signal any in-progress audio buffering / API retry loop to abort promptly. */
void audio_request_cancel(void);
void audio_clear_cancel(void);

/* Pure-C helper: convert volume percentage (0..100) through a perceptual
 * logarithmic-like curve into Q15 fixed-point gain (0..32768). */
uint16_t audio_volume_pct_to_q15(int vol_pct);

#ifdef __cplusplus
}
#endif
