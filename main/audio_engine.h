#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AUDIO_ENGINE_IDLE = 0,
    AUDIO_ENGINE_BUFFERING,
    AUDIO_ENGINE_PLAYING,
    AUDIO_ENGINE_FALLBACK,
    AUDIO_ENGINE_FINISHED,
    AUDIO_ENGINE_ERROR,
} audio_engine_state_t;

/* Initialize I2S hardware & register esp_audio_codec decoders (idempotent). */
esp_err_t audio_engine_init(void);

/* Start streaming an HTTP audio URL (auto-detects MP3 / AAC / WAV / OGG-Opus).
 * Reuses the initialized I2S channel for fast, pop-free track transitions.
 *   volume_pct : 0..100, or -1 to use CONFIG_AUDIO_VOLUME_PCT
 *   fade_in_ms : soft ramp duration in ms (e.g. 3000 for alarm, 150 for manual)
 * Blocks until playback starts, fails, or is cancelled via audio_engine_request_cancel(). */
esp_err_t audio_engine_play_url(const char *url, int volume_pct, uint32_t fade_in_ms);

/* Start local synthesized gentle fade-in chime (offline alarm fallback). */
esp_err_t audio_engine_play_fallback(int volume_pct);

/* Stop active streaming or fallback chime.
 *   keep_light_on : true when switching tracks, false when user stops/sleeps. */
esp_err_t audio_engine_stop(bool keep_light_on);

/* Full teardown (stops tasks, frees ringbuf, deletes I2S channel, powers off amp). */
void audio_engine_deinit(void);

/* Interrupt any in-flight buffering / connect wait immediately. */
void audio_engine_request_cancel(void);
void audio_engine_clear_cancel(void);

audio_engine_state_t audio_engine_get_state(void);
bool audio_engine_is_active(void);

#ifdef __cplusplus
}
#endif
