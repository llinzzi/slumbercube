#include "audio_engine.h"
#include "ble_light_client.h"
#include "product_utils.h"
#include "wifi.h"

#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "AUDIO_ENG";

/* 24 KB encoded stream ringbuffer (~1.5 s at 128 kbps MP3, 3x larger than
 * the old 3-task esp-audio-player setup while using ~20 KB less total RAM). */
#define AUDIO_RINGBUF_SIZE      (24 * 1024)
#define AUDIO_PREBUFFER_BYTES   (4 * 1024)
#define AUDIO_HTTP_CHUNK_SIZE   1024
#define AUDIO_DEC_IN_SIZE       1024
#define AUDIO_DEC_OUT_INIT_SIZE 4608  /* 1152 stereo 16-bit samples (1 MP3 frame) */
#define AUDIO_MAX_RECONNECTS    3

/* EventGroup bits coordinating the 2-task pipeline & fallback chime */
#define EV_STOP         BIT0
#define EV_HDR_READY    BIT1
#define EV_HTTP_EOF     BIT2
#define EV_HTTP_ERR     BIT3
#define EV_HTTP_DONE    BIT4
#define EV_DEC_DONE     BIT5
#define EV_FB_DONE      BIT6

static bool s_codecs_registered = false;
static bool s_i2s_ready = false;
static i2s_chan_handle_t s_i2s_tx = NULL;
static uint32_t s_i2s_rate = 44100;

static EventGroupHandle_t s_ev = NULL;
static RingbufHandle_t s_rb = NULL;
static TaskHandle_t s_http_task = NULL;
static TaskHandle_t s_dec_task = NULL;
static TaskHandle_t s_fb_task = NULL;

static volatile audio_engine_state_t s_state = AUDIO_ENGINE_IDLE;
static volatile bool s_cancel_requested = false;

/* Per-track parameters (set before tasks launch, read-only while tasks run) */
static char s_url[256];
static char s_content_type[64];
static int s_volume_pct = -1;
static uint32_t s_fade_in_ms = 150;
static esp_audio_simple_dec_type_t s_codec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;

/* ── Codec registration (Kconfig-driven — dead-strips unused codecs) ── */
static esp_err_t register_codecs_once(void)
{
    if (s_codecs_registered) return ESP_OK;

    esp_audio_err_t rc = ESP_AUDIO_ERR_OK;
#if CONFIG_AUDIO_DECODER_MP3_SUPPORT
    rc |= esp_mp3_dec_register();
#endif
#if CONFIG_AUDIO_DECODER_AAC_SUPPORT
    rc |= esp_aac_dec_register();
#endif
#if CONFIG_AUDIO_DECODER_OPUS_SUPPORT
    rc |= esp_opus_dec_register();
#endif
#if CONFIG_AUDIO_DECODER_PCM_SUPPORT
    rc |= esp_pcm_dec_register();
#endif
#if CONFIG_AUDIO_SIMPLE_DEC_WAV_SUPPORT
    rc |= esp_wav_dec_register();
#endif
#if CONFIG_AUDIO_SIMPLE_DEC_OGG_SUPPORT
    rc |= esp_ogg_dec_register();
#endif
    if (rc != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Codec registration failed: %d", (int)rc);
        return ESP_FAIL;
    }
    s_codecs_registered = true;
    ESP_LOGI(TAG, "Registered esp_audio_codec decoders");
    return ESP_OK;
}

static esp_audio_simple_dec_type_t detect_codec_type(const char *ct, const char *url)
{
    if (ct && ct[0]) {
        if (strncasecmp(ct, "audio/aac", 9) == 0 ||
            strncasecmp(ct, "audio/x-aac", 11) == 0) {
            return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
        }
        if (strncasecmp(ct, "audio/wav", 9) == 0 ||
            strncasecmp(ct, "audio/x-wav", 11) == 0 ||
            strncasecmp(ct, "audio/wave", 10) == 0) {
            return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
        }
        if (strncasecmp(ct, "audio/ogg", 9) == 0 ||
            strncasecmp(ct, "application/ogg", 15) == 0 ||
            strncasecmp(ct, "audio/opus", 10) == 0) {
            return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
        }
        if (strncasecmp(ct, "audio/mpeg", 10) == 0 ||
            strncasecmp(ct, "audio/mp3", 9) == 0) {
            return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        }
    }

    if (url && url[0]) {
        const char *q = strchr(url, '?');
        size_t len = q ? (size_t)(q - url) : strlen(url);
        const char *dot = NULL;
        for (size_t i = len; i > 0; i--) {
            if (url[i - 1] == '.') { dot = &url[i]; break; }
            if (url[i - 1] == '/') break;
        }
        if (dot) {
            size_t elen = len - (size_t)(dot - url);
            if (elen == 3 && strncasecmp(dot, "aac", 3) == 0) return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            if (elen == 3 && strncasecmp(dot, "wav", 3) == 0) return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
            if ((elen == 3 && strncasecmp(dot, "ogg", 3) == 0) ||
                (elen == 4 && strncasecmp(dot, "opus", 4) == 0)) {
                return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
            }
        }
    }

    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
}

/* ── I2S & Amp helpers (called solely by active audio producer task) ── */
static void amp_set(bool on)
{
    gpio_set_level(CONFIG_PIN_NS4168_CTRL, on ? 1 : 0);
}

static void i2s_flush_silence_and_mute(void)
{
    if (s_i2s_tx) {
        int16_t zeros[128 * 2] = {0};
        size_t written = 0;
        i2s_channel_write(s_i2s_tx, zeros, sizeof(zeros), &written, 50);
    }
    amp_set(false);
}

static void i2s_ensure_sample_rate(uint32_t rate)
{
    if (!s_i2s_tx || rate == 0 || rate == s_i2s_rate) return;

    i2s_channel_disable(s_i2s_tx);
    i2s_std_clk_config_t clk_cfg = {
        .sample_rate_hz = rate,
        .clk_src = I2S_CLK_SRC_DEFAULT,
        .mclk_multiple = I2S_MCLK_MULTIPLE_256,
    };
    esp_err_t err = i2s_channel_reconfig_std_clock(s_i2s_tx, &clk_cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "I2S sample rate %lu -> %lu Hz",
                 (unsigned long)s_i2s_rate, (unsigned long)rate);
        s_i2s_rate = rate;
    } else {
        ESP_LOGW(TAG, "I2S reconfig to %lu Hz failed: %s",
                 (unsigned long)rate, esp_err_to_name(err));
    }
    i2s_channel_enable(s_i2s_tx);
}

/* In-place stereo Q15 volume scaling with linear fade-in ramp */
static void apply_pcm_gain(int16_t *pcm, size_t stereo_frames,
                           uint32_t gain_q15,
                           uint32_t *fade_done, uint32_t fade_total)
{
    if (gain_q15 == 0) {
        memset(pcm, 0, stereo_frames * 2 * sizeof(int16_t));
        return;
    }
    if (*fade_done >= fade_total) {
        if (gain_q15 >= 32768u) return;
        size_t n = stereo_frames * 2;
        for (size_t i = 0; i < n; i++) {
            pcm[i] = (int16_t)(((int32_t)pcm[i] * (int32_t)gain_q15) >> 15);
        }
        return;
    }

    for (size_t f = 0; f < stereo_frames; f++) {
        uint32_t eff = gain_q15;
        if (*fade_done < fade_total) {
            eff = (gain_q15 * (*fade_done)) / fade_total;
            (*fade_done)++;
        }
        pcm[f * 2]     = (int16_t)(((int32_t)pcm[f * 2]     * (int32_t)eff) >> 15);
        pcm[f * 2 + 1] = (int16_t)(((int32_t)pcm[f * 2 + 1] * (int32_t)eff) >> 15);
    }
}

/* ── Task 1: HTTP Downloader (prio 6) -> 24 KB RingBuffer ── */
static esp_err_t stream_http_event_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Content-Type") == 0) {
            strncpy(s_content_type, evt->header_value, sizeof(s_content_type) - 1);
            s_content_type[sizeof(s_content_type) - 1] = '\0';
        }
    }
    return ESP_OK;
}

static bool stop_signaled(void)
{
    return (xEventGroupGetBits(s_ev) & EV_STOP) != 0;
}

static bool feed_ringbuf(const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len && !stop_signaled()) {
        size_t chunk = len - sent;
        if (chunk > 512) chunk = 512;
        if (xRingbufferSend(s_rb, data + sent, chunk, pdMS_TO_TICKS(50)) == pdTRUE) {
            sent += chunk;
        }
    }
    return sent == len;
}

static void audio_http_task(void *arg)
{
    (void)arg;
    uint8_t *chunk_buf = malloc(AUDIO_HTTP_CHUNK_SIZE);
    if (!chunk_buf) {
        ESP_LOGE(TAG, "HTTP chunk alloc failed");
        xEventGroupSetBits(s_ev, EV_HTTP_ERR | EV_HTTP_DONE);
        s_http_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    size_t total_downloaded = 0;
    int total_content_length = -1;
    bool hdr_published = false;
    int retries = 0;

    while (!stop_signaled()) {
        s_content_type[0] = '\0';
        esp_http_client_config_t cfg = {
            .url = s_url,
            .timeout_ms = 20000,
            .buffer_size = 1024,
            .event_handler = stream_http_event_cb,
            .skip_cert_common_name_check = true,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            if (++retries > AUDIO_MAX_RECONNECTS) {
                xEventGroupSetBits(s_ev, EV_HTTP_ERR);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        bool using_range = false;
        if (total_downloaded > 0 && total_content_length > 0 &&
            (int)total_downloaded < total_content_length) {
            char range_hdr[48];
            snprintf(range_hdr, sizeof(range_hdr), "bytes=%u-",
                     (unsigned)total_downloaded);
            esp_http_client_set_header(client, "Range", range_hdr);
            using_range = true;
            ESP_LOGI(TAG, "HTTP Range resume: %s", range_hdr);
        }

        bool got_error = false;
        bool fatal = false;
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP open failed: %s", esp_err_to_name(err));
            got_error = true;
        } else {
            int cl = esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            ESP_LOGI(TAG, "HTTP status=%d len=%d ct='%s'", status, cl, s_content_type);

            if (status < 200 || status >= 400) {
                got_error = true;
                if (status == 404 || status == 403 || status == 416) fatal = true;
            } else if (using_range && status != 206) {
                ESP_LOGW(TAG, "Server returned %d instead of 206 for Range", status);
                got_error = true;
                fatal = true;
            } else {
                if (!using_range) {
                    total_content_length = cl;
                }
                if (!hdr_published) {
                    s_codec_type = detect_codec_type(s_content_type, s_url);
                    ESP_LOGI(TAG, "Selected codec: %s",
                             esp_audio_simple_dec_get_name(s_codec_type));
                    hdr_published = true;
                    xEventGroupSetBits(s_ev, EV_HDR_READY);
                }

                while (!stop_signaled()) {
                    int r = esp_http_client_read(client, (char *)chunk_buf, AUDIO_HTTP_CHUNK_SIZE);
                    if (r > 0) {
                        retries = 0;
                        if (!feed_ringbuf(chunk_buf, (size_t)r)) {
                            break; /* stopped while feeding */
                        }
                        total_downloaded += (size_t)r;
                    } else if (r == 0) {
                        if (esp_http_client_is_complete_data_received(client) ||
                            (total_content_length > 0 &&
                             (int)total_downloaded >= total_content_length)) {
                            break; /* clean EOF */
                        }
                        ESP_LOGW(TAG, "HTTP closed early (%u/%d bytes)",
                                 (unsigned)total_downloaded, total_content_length);
                        got_error = true;
                        break;
                    } else {
                        ESP_LOGW(TAG, "HTTP read error: %d", r);
                        got_error = true;
                        break;
                    }
                }
            }
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (stop_signaled()) break;

        if (!got_error) {
            ESP_LOGI(TAG, "HTTP stream EOF (%u bytes)", (unsigned)total_downloaded);
            xEventGroupSetBits(s_ev, EV_HTTP_EOF);
            break;
        }

        if (fatal || ++retries > AUDIO_MAX_RECONNECTS) {
            ESP_LOGW(TAG, "HTTP stream failed permanently (retries=%d)", retries);
            xEventGroupSetBits(s_ev, EV_HTTP_ERR);
            break;
        }

        ESP_LOGI(TAG, "HTTP reconnecting (%d/%d)...", retries, AUDIO_MAX_RECONNECTS);
        for (int w = 0; w < 10 && !stop_signaled(); w++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    free(chunk_buf);
    s_http_task = NULL;
    xEventGroupSetBits(s_ev, EV_HTTP_DONE);
    vTaskDelete(NULL);
}

/* ── Task 2: Direct Decoder + DSP + I2S Writer (prio 5) ── */
static void audio_dec_task(void *arg)
{
    (void)arg;
    esp_audio_simple_dec_handle_t dec = NULL;
    uint8_t *in_buf = NULL;
    uint8_t *out_buf = NULL;
    int16_t *mono_buf = NULL;
    size_t out_cap = AUDIO_DEC_OUT_INIT_SIZE;
    bool finished_cleanly = false;
    bool decode_error = false;

    /* 1. Wait for HTTP headers so we open the exact right codec */
    EventBits_t bits = xEventGroupWaitBits(s_ev,
                                           EV_HDR_READY | EV_HTTP_ERR | EV_STOP,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(25000));
    if ((bits & EV_STOP) || !(bits & EV_HDR_READY)) {
        if (!(bits & EV_STOP)) decode_error = true;
        goto cleanup;
    }

    /* 2. Wait for initial prebuffer (or early EOF on short clips) */
    while (!stop_signaled()) {
        UBaseType_t queued = 0;
        vRingbufferGetInfo(s_rb, NULL, NULL, NULL, NULL, &queued);
        EventBits_t cur = xEventGroupGetBits(s_ev);
        if (queued >= AUDIO_PREBUFFER_BYTES || (cur & EV_HTTP_EOF)) {
            break;
        }
        if ((cur & EV_HTTP_ERR) && queued == 0) {
            decode_error = true;
            goto cleanup;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (stop_signaled()) goto cleanup;

    /* 3. Open official esp_audio_simple_dec */
    esp_aac_dec_cfg_t aac_cfg = { .aac_plus_enable = true };
    esp_audio_simple_dec_cfg_t dec_cfg = {
        .dec_type = s_codec_type,
        .use_frame_dec = false,
    };
    if (s_codec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC) {
        dec_cfg.dec_cfg = &aac_cfg;
        dec_cfg.cfg_size = sizeof(aac_cfg);
    }

    esp_audio_err_t derr = esp_audio_simple_dec_open(&dec_cfg, &dec);
    if (derr != ESP_AUDIO_ERR_OK || !dec) {
        ESP_LOGE(TAG, "esp_audio_simple_dec_open failed: %d", (int)derr);
        decode_error = true;
        goto cleanup;
    }

    in_buf = malloc(AUDIO_DEC_IN_SIZE);
    out_buf = malloc(out_cap);
    if (!in_buf || !out_buf) {
        ESP_LOGE(TAG, "Decoder buffer alloc failed");
        decode_error = true;
        goto cleanup;
    }

    ESP_LOGI(TAG, "Heap during playback: free=%" PRIu32 " largest=%" PRIu32,
             esp_get_free_heap_size(),
             heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));

    bool info_applied = false;
    uint8_t src_channels = 2;
    uint32_t fade_done = 0;
    uint32_t fade_total = 1;
    int eff_vol = (s_volume_pct >= 0) ? s_volume_pct : CONFIG_AUDIO_VOLUME_PCT;
    uint32_t gain_q15 = audio_volume_pct_to_q15(eff_vol);
    size_t mono_buf_cap = 0;
    int consecutive_dec_errs = 0;

    /* 4. Direct decode -> DSP -> I2S loop */
    while (!stop_signaled()) {
        size_t got = 0;
        bool is_eos = false;
        void *item = xRingbufferReceiveUpTo(s_rb, &got, pdMS_TO_TICKS(100), AUDIO_DEC_IN_SIZE);
        if (item && got > 0) {
            memcpy(in_buf, item, got);
            vRingbufferReturnItem(s_rb, item);
        } else {
            if (item) vRingbufferReturnItem(s_rb, item);
            EventBits_t cur = xEventGroupGetBits(s_ev);
            if (cur & EV_HTTP_EOF) {
                is_eos = true;
            } else if (cur & EV_HTTP_ERR) {
                decode_error = true;
                break;
            } else {
                continue;
            }
        }

        if (is_eos && got == 0) {
            finished_cleanly = true;
            break;
        }

        esp_audio_simple_dec_raw_t raw = {
            .buffer = in_buf,
            .len = (uint32_t)got,
            .eos = is_eos,
        };

        while (raw.len > 0 && !stop_signaled()) {
            esp_audio_simple_dec_out_t out = {
                .buffer = out_buf,
                .len = (uint32_t)out_cap,
            };
            derr = esp_audio_simple_dec_process(dec, &raw, &out);

            if (derr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out.needed_size > out_cap) {
                uint8_t *nb = realloc(out_buf, out.needed_size);
                if (!nb) {
                    ESP_LOGE(TAG, "PCM realloc (%lu B) failed", (unsigned long)out.needed_size);
                    decode_error = true;
                    break;
                }
                out_buf = nb;
                out_cap = out.needed_size;
                continue;
            }

            if (derr != ESP_AUDIO_ERR_OK) {
                if (++consecutive_dec_errs > 20) {
                    ESP_LOGE(TAG, "Too many decode errors (last=%d)", (int)derr);
                    decode_error = true;
                    break;
                }
                /* Advance past corrupt bytes if decoder didn't consume */
                if (raw.consumed == 0) break;
                raw.buffer += raw.consumed;
                raw.len -= raw.consumed;
                continue;
            }
            consecutive_dec_errs = 0;

            if (out.decoded_size > 0) {
                if (!info_applied) {
                    esp_audio_simple_dec_info_t info = {0};
                    if (esp_audio_simple_dec_get_info(dec, &info) == ESP_AUDIO_ERR_OK &&
                        info.sample_rate > 0) {
                        src_channels = (info.channel == 1) ? 1 : 2;
                        i2s_ensure_sample_rate(info.sample_rate);
                        fade_total = (info.sample_rate * s_fade_in_ms) / 1000u;
                        if (fade_total == 0) fade_total = 1;
                        ESP_LOGI(TAG, "PCM started: %lu Hz, %u-bit, %u ch (vol=%d%%)",
                                 (unsigned long)info.sample_rate,
                                 info.bits_per_sample, info.channel, eff_vol);
                    }
                    amp_set(true);
                    vTaskDelay(pdMS_TO_TICKS(15));
                    info_applied = true;
                    s_state = AUDIO_ENGINE_PLAYING;
                }

                int16_t *pcm_out = NULL;
                size_t stereo_frames = 0;

                if (src_channels == 1) {
                    size_t mono_samples = out.decoded_size / sizeof(int16_t);
                    size_t need_bytes = mono_samples * 2 * sizeof(int16_t);
                    if (need_bytes > mono_buf_cap) {
                        int16_t *nb = realloc(mono_buf, need_bytes);
                        if (!nb) {
                            decode_error = true;
                            break;
                        }
                        mono_buf = nb;
                        mono_buf_cap = need_bytes;
                    }
                    const int16_t *src = (const int16_t *)out.buffer;
                    for (size_t i = 0; i < mono_samples; i++) {
                        mono_buf[i * 2]     = src[i];
                        mono_buf[i * 2 + 1] = src[i];
                    }
                    pcm_out = mono_buf;
                    stereo_frames = mono_samples;
                } else {
                    pcm_out = (int16_t *)out.buffer;
                    stereo_frames = out.decoded_size / (2 * sizeof(int16_t));
                }

                apply_pcm_gain(pcm_out, stereo_frames, gain_q15, &fade_done, fade_total);

                size_t bytes_to_write = stereo_frames * 2 * sizeof(int16_t);
                size_t offset = 0;
                while (offset < bytes_to_write && !stop_signaled()) {
                    size_t written = 0;
                    i2s_channel_write(s_i2s_tx, (const uint8_t *)pcm_out + offset,
                                      bytes_to_write - offset, &written, 100);
                    offset += written;
                }
            }

            if (raw.consumed == 0) break;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }

        if (decode_error || is_eos) {
            if (is_eos && !decode_error) finished_cleanly = true;
            break;
        }
    }

cleanup:
    i2s_flush_silence_and_mute();
    if (dec) esp_audio_simple_dec_close(dec);
    free(in_buf);
    free(out_buf);
    free(mono_buf);

    if (stop_signaled()) {
        s_state = AUDIO_ENGINE_IDLE;
    } else if (finished_cleanly) {
        s_state = AUDIO_ENGINE_FINISHED;
    } else {
        s_state = AUDIO_ENGINE_ERROR;
    }

    if (wifi_is_connected()) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }

    ESP_LOGI(TAG, "Decoder task exited (state=%d)", (int)s_state);
    s_dec_task = NULL;
    xEventGroupSetBits(s_ev, EV_DEC_DONE);
    vTaskDelete(NULL);
}

/* ── Local synthesized gentle fallback alarm chime ── */
static void fallback_chime_task(void *arg)
{
    (void)arg;
    static const float NOTE_HZ[4] = { 523.25f, 659.25f, 783.99f, 1046.50f };
    const uint32_t sr = 44100;
    const uint32_t chunk = 256;
    int16_t pcm[256 * 2];

    i2s_ensure_sample_rate(sr);
    amp_set(true);
    vTaskDelay(pdMS_TO_TICKS(15));

    const float two_pi = 6.283185307f;
    const uint32_t max_frames    = sr * 180u;
    const uint32_t cycle_frames  = sr * 3u;
    const uint32_t note_frames   = sr / 4u;
    const uint32_t fadein_frames = sr * 8u;

    int vol = (s_volume_pct >= 0) ? s_volume_pct : CONFIG_AUDIO_VOLUME_PCT;
    if (vol < 25) vol = 25;
    uint32_t target_q15 = audio_volume_pct_to_q15(vol);

    uint32_t total = 0;
    float phase = 0.0f;
    int last_note = -1;

    ESP_LOGI(TAG, "Local fallback alarm chime started (vol=%d%%)", vol);
    while (!stop_signaled() && total < max_frames) {
        for (uint32_t f = 0; f < chunk; f++, total++) {
            uint32_t pos = total % cycle_frames;
            int16_t sample = 0;
            if (pos < note_frames * 4u) {
                int idx = (int)(pos / note_frames);
                uint32_t np = pos % note_frames;
                if (idx != last_note) {
                    phase = 0.0f;
                    last_note = idx;
                }
                float t = (float)np / (float)note_frames;
                float env = (t < 0.05f) ? (t / 0.05f) : expf(-3.5f * (t - 0.05f));
                float ramp = (total < fadein_frames)
                             ? ((float)total / (float)fadein_frames)
                             : 1.0f;
                int32_t v = ((int32_t)(sinf(phase) * env * ramp * 16000.0f) *
                             (int32_t)target_q15) >> 15;
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                sample = (int16_t)v;
                phase += two_pi * NOTE_HZ[idx] / (float)sr;
                if (phase >= two_pi) phase -= two_pi;
            } else {
                last_note = -1;
            }
            pcm[f * 2]     = sample;
            pcm[f * 2 + 1] = sample;
        }
        size_t written = 0;
        i2s_channel_write(s_i2s_tx, pcm, sizeof(pcm), &written, 100);
    }

    i2s_flush_silence_and_mute();
    s_state = stop_signaled() ? AUDIO_ENGINE_IDLE : AUDIO_ENGINE_FINISHED;
    ESP_LOGI(TAG, "Local fallback alarm chime stopped");
    s_fb_task = NULL;
    xEventGroupSetBits(s_ev, EV_FB_DONE);
    vTaskDelete(NULL);
}

/* ── Public API ── */

esp_err_t audio_engine_init(void)
{
    if (!s_ev) {
        s_ev = xEventGroupCreate();
        if (!s_ev) return ESP_ERR_NO_MEM;
    }

    esp_err_t err = register_codecs_once();
    if (err != ESP_OK) return err;

    if (s_i2s_ready) return ESP_OK;

    ESP_LOGI(TAG, "Init I2S (SDIN=%d SCLK=%d WS=%d)",
             CONFIG_PIN_I2S_SDIN, CONFIG_PIN_I2S_SCLK, CONFIG_PIN_I2S_LROUT);

    amp_set(false);
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    err = i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_PIN_I2S_SCLK,
            .ws   = CONFIG_PIN_I2S_LROUT,
            .dout = CONFIG_PIN_I2S_SDIN,
            .din  = I2S_GPIO_UNUSED,
        },
    };
    err = i2s_channel_init_std_mode(s_i2s_tx, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_i2s_tx);
        s_i2s_tx = NULL;
        return err;
    }

    err = i2s_channel_enable(s_i2s_tx);
    if (err != ESP_OK) {
        i2s_del_channel(s_i2s_tx);
        s_i2s_tx = NULL;
        return err;
    }

    s_i2s_rate = 44100;
    s_i2s_ready = true;
    ESP_LOGI(TAG, "I2S ready");
    return ESP_OK;
}

esp_err_t audio_engine_stop(bool keep_light_on)
{
    if (s_ev) {
        xEventGroupSetBits(s_ev, EV_STOP);
        EventBits_t wait_bits = 0;
        if (s_http_task) wait_bits |= EV_HTTP_DONE;
        if (s_dec_task)  wait_bits |= EV_DEC_DONE;
        if (s_fb_task)   wait_bits |= EV_FB_DONE;
        if (wait_bits) {
            xEventGroupWaitBits(s_ev, wait_bits, pdFALSE, pdTRUE, pdMS_TO_TICKS(3000));
        }
    }

    if (s_rb) {
        vRingbufferDelete(s_rb);
        s_rb = NULL;
    }

    amp_set(false);
    s_state = AUDIO_ENGINE_IDLE;

    if (!keep_light_on && wifi_is_connected()) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }

#if CONFIG_BLE_LIGHT_ENABLE
    if (!keep_light_on) {
        (void)ble_light_turn_off();
    }
#endif
    return ESP_OK;
}

esp_err_t audio_engine_play_url(const char *url, int volume_pct, uint32_t fade_in_ms)
{
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;

    esp_err_t err = audio_engine_init();
    if (err != ESP_OK) return err;

    /* Stop any previous track while keeping I2S initialized */
    audio_engine_stop(true);

    strncpy(s_url, url, sizeof(s_url) - 1);
    s_url[sizeof(s_url) - 1] = '\0';
    s_volume_pct = volume_pct;
    s_fade_in_ms = fade_in_ms;

    if (wifi_is_connected()) {
        esp_wifi_set_ps(WIFI_PS_NONE);
    }

    ESP_LOGI(TAG, "Heap before stream: free=%" PRIu32 " largest=%" PRIu32,
             esp_get_free_heap_size(),
             heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));

    s_rb = xRingbufferCreate(AUDIO_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (!s_rb) {
        ESP_LOGE(TAG, "Failed to create %uB ringbuf", (unsigned)AUDIO_RINGBUF_SIZE);
        return ESP_ERR_NO_MEM;
    }

    xEventGroupClearBits(s_ev, EV_STOP | EV_HDR_READY | EV_HTTP_EOF |
                               EV_HTTP_ERR | EV_HTTP_DONE | EV_DEC_DONE);
    s_state = AUDIO_ENGINE_BUFFERING;

    if (xTaskCreate(audio_dec_task, "audio_dec", 6144, NULL, 5, &s_dec_task) != pdPASS) {
        s_dec_task = NULL;
        audio_engine_stop(false);
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(audio_http_task, "audio_http", 4096, NULL, 6, &s_http_task) != pdPASS) {
        s_http_task = NULL;
        audio_engine_stop(false);
        return ESP_ERR_NO_MEM;
    }

    /* Wait until PCM starts playing, fails, or user cancels (up to 30 s) */
    for (int i = 0; i < 600; i++) {
        if (s_cancel_requested) {
            audio_engine_stop(false);
            return ESP_ERR_INVALID_STATE;
        }
        audio_engine_state_t st = s_state;
        if (st == AUDIO_ENGINE_PLAYING) {
#if CONFIG_BLE_LIGHT_ENABLE
            (void)ble_light_turn_on();
#endif
            return ESP_OK;
        }
        if (st == AUDIO_ENGINE_ERROR || st == AUDIO_ENGINE_IDLE) {
            audio_engine_stop(false);
            return ESP_FAIL;
        }
        if (st == AUDIO_ENGINE_FINISHED) {
            return ESP_OK; /* Very short clip already finished cleanly */
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    ESP_LOGW(TAG, "Timeout waiting for playback start");
    audio_engine_stop(false);
    return ESP_ERR_TIMEOUT;
}

esp_err_t audio_engine_play_fallback(int volume_pct)
{
    esp_err_t err = audio_engine_init();
    if (err != ESP_OK) return err;

    audio_engine_stop(true);
    s_volume_pct = volume_pct;
    xEventGroupClearBits(s_ev, EV_STOP | EV_FB_DONE);
    s_state = AUDIO_ENGINE_FALLBACK;

    if (xTaskCreate(fallback_chime_task, "alarm_tone", 3072, NULL, 5, &s_fb_task) != pdPASS) {
        s_fb_task = NULL;
        s_state = AUDIO_ENGINE_IDLE;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void audio_engine_deinit(void)
{
    audio_engine_stop(false);
    if (s_i2s_tx) {
        i2s_channel_disable(s_i2s_tx);
        i2s_del_channel(s_i2s_tx);
        s_i2s_tx = NULL;
    }
    amp_set(false);
    s_i2s_ready = false;
    ESP_LOGI(TAG, "Audio engine deinitialized");
}

void audio_engine_request_cancel(void)
{
    s_cancel_requested = true;
    if (s_ev) xEventGroupSetBits(s_ev, EV_STOP);
}

void audio_engine_clear_cancel(void)
{
    s_cancel_requested = false;
}

audio_engine_state_t audio_engine_get_state(void)
{
    return s_state;
}

bool audio_engine_is_active(void)
{
    audio_engine_state_t st = s_state;
    return st == AUDIO_ENGINE_BUFFERING ||
           st == AUDIO_ENGINE_PLAYING ||
           st == AUDIO_ENGINE_FALLBACK;
}
