#include "audio_dsp.h"
#include "product_utils.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define Q30_SCALE (1073741824.0) /* 2^30 */
#define Q23_FULL_SCALE 8388608
#define Q23_SOFT_KNEE  7549747   /* 0.90 * 2^23 */

static int32_t double_to_q30(double v)
{
    double scaled = v * Q30_SCALE;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)llround(scaled);
}

static void biquad_set_passthrough(audio_biquad_q30_t *bq)
{
    bq->b0 = (int32_t)(1 << 30);
    bq->b1 = 0;
    bq->b2 = 0;
    bq->a1 = 0;
    bq->a2 = 0;
    bq->z1 = 0;
    bq->z2 = 0;
}

static void biquad_design_hpf(audio_biquad_q30_t *bq, double fs, double fc, double q)
{
    if (fs <= 0.0 || fc <= 0.0 || fc >= fs * 0.45) {
        biquad_set_passthrough(bq);
        return;
    }
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0);
    double sw = sin(w0);
    double alpha = sw / (2.0 * q);

    double a0 = 1.0 + alpha;
    bq->b0 = double_to_q30(((1.0 + cw) * 0.5) / a0);
    bq->b1 = double_to_q30((-(1.0 + cw)) / a0);
    bq->b2 = double_to_q30(((1.0 + cw) * 0.5) / a0);
    bq->a1 = double_to_q30((-2.0 * cw) / a0);
    bq->a2 = double_to_q30((1.0 - alpha) / a0);
    bq->z1 = 0;
    bq->z2 = 0;
}

static void biquad_design_peaking(audio_biquad_q30_t *bq, double fs, double fc, double q, double gain_db)
{
    if (fs <= 0.0 || fc <= 0.0 || fc >= fs * 0.45 || fabs(gain_db) < 0.05) {
        biquad_set_passthrough(bq);
        return;
    }
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * fc / fs;
    double cw = cos(w0);
    double sw = sin(w0);
    double alpha = sw / (2.0 * q);

    double a0 = 1.0 + alpha / A;
    bq->b0 = double_to_q30((1.0 + alpha * A) / a0);
    bq->b1 = double_to_q30((-2.0 * cw) / a0);
    bq->b2 = double_to_q30((1.0 - alpha * A) / a0);
    bq->a1 = double_to_q30((-2.0 * cw) / a0);
    bq->a2 = double_to_q30((1.0 - alpha / A) / a0);
    bq->z1 = 0;
    bq->z2 = 0;
}

static inline int32_t biquad_step_q30(audio_biquad_q30_t *bq, int32_t x)
{
    int64_t acc = (int64_t)bq->b0 * (int64_t)x + ((int64_t)bq->z1 << 30);
    int32_t y = (int32_t)(acc >> 30);

    int64_t z1_acc = (int64_t)bq->b1 * (int64_t)x - (int64_t)bq->a1 * (int64_t)y + ((int64_t)bq->z2 << 30);
    int64_t z2_acc = (int64_t)bq->b2 * (int64_t)x - (int64_t)bq->a2 * (int64_t)y;

    bq->z1 = (int32_t)(z1_acc >> 30);
    bq->z2 = (int32_t)(z2_acc >> 30);
    return y;
}

static inline int32_t soft_limit_q23(int32_t x)
{
    if (x > Q23_SOFT_KNEE) {
        int32_t over = x - Q23_SOFT_KNEE;
        int32_t room = (Q23_FULL_SCALE - 1) - Q23_SOFT_KNEE;
        x = Q23_SOFT_KNEE + (int32_t)(((int64_t)over * room) / (over + room));
    } else if (x < -Q23_SOFT_KNEE) {
        int32_t over = (-x) - Q23_SOFT_KNEE;
        int32_t room = (Q23_FULL_SCALE - 1) - Q23_SOFT_KNEE;
        x = -(Q23_SOFT_KNEE + (int32_t)(((int64_t)over * room) / (over + room)));
    }
    return x;
}

void audio_dsp_init(audio_dsp_t *dsp, uint32_t sample_rate,
                    int volume_pct, uint32_t fade_in_ms)
{
    if (!dsp) return;
    memset(dsp, 0, sizeof(*dsp));

    if (sample_rate == 0) sample_rate = 44100;
    dsp->sample_rate = sample_rate;
    dsp->volume_pct = volume_pct;
    dsp->gain_q15 = audio_volume_pct_to_q15(volume_pct);
    dsp->fade_done = 0;
    dsp->fade_total = (uint32_t)(((uint64_t)sample_rate * fade_in_ms) / 1000ULL);
    if (dsp->fade_total == 0) dsp->fade_total = 1;

    /* Subtle warmth boost at quiet bedside levels; keep treble completely flat
     * so MP3 high-frequency artifacts are never accentuated. */
    double low_factor = 0.0;
    if (volume_pct <= 10) {
        low_factor = 1.0;
    } else if (volume_pct < 50) {
        low_factor = (50.0 - (double)volume_pct) / 40.0;
    }
    double warmth_db = 1.0 + 2.0 * low_factor; /* +3.0 dB at bedside, +1.0 dB loud */

    double fs = (double)sample_rate;
    biquad_design_hpf(&dsp->bq[0],     fs,  110.0, 0.7071);
    biquad_design_peaking(&dsp->bq[1], fs,  220.0, 1.1,  warmth_db);
    biquad_design_peaking(&dsp->bq[2], fs, 1250.0, 1.4, -2.0);
}

void audio_dsp_process(audio_dsp_t *dsp,
                       const int16_t *in_pcm,
                       size_t frames,
                       uint8_t src_channels,
                       int16_t *out_i2s16)
{
    if (!dsp || !in_pcm || !out_i2s16 || frames == 0) return;

    if (dsp->gain_q15 == 0) {
        memset(out_i2s16, 0, frames * 2 * sizeof(int16_t));
        return;
    }

    const uint32_t gain_q15 = dsp->gain_q15;
    uint32_t fade_done = dsp->fade_done;
    const uint32_t fade_total = dsp->fade_total;

    for (size_t i = 0; i < frames; i++) {
        /* 1. Promote to Q23 with exact (L + R)/2 mono downmix */
        int32_t x;
        if (src_channels == 1) {
            x = ((int32_t)in_pcm[i]) << 8;
        } else {
            int32_t sum = (int32_t)in_pcm[i * 2] + (int32_t)in_pcm[i * 2 + 1];
            x = sum << 7;
        }

        /* 2. 3-band Q30 biquad EQ (HPF + gentle warmth + boxiness cut) */
        x = biquad_step_q30(&dsp->bq[0], x);
        x = biquad_step_q30(&dsp->bq[1], x);
        x = biquad_step_q30(&dsp->bq[2], x);

        /* 3. Soft limiter in Q23 headroom */
        x = soft_limit_q23(x);

        /* 4. Smooth fade-in + volume scaling back to 16-bit with symmetric rounding */
        uint32_t eff = gain_q15;
        if (fade_done < fade_total) {
            eff = (uint32_t)(((uint64_t)gain_q15 * fade_done) / fade_total);
            fade_done++;
        }

        /* Q23 * Q15 = Q38; round to Q15 by adding/subtracting 2^22 then >> 23 */
        int64_t prod = (int64_t)x * (int64_t)eff;
        int64_t rounded = (prod >= 0) ? ((prod + (1LL << 22)) >> 23)
                                      : -(((-prod) + (1LL << 22)) >> 23);

        int16_t y16;
        if (rounded > 32767) y16 = 32767;
        else if (rounded < -32768) y16 = -32768;
        else y16 = (int16_t)rounded;

        /* 5. Duplicate clean mono to both L and R 16-bit I2S slots */
        out_i2s16[i * 2]     = y16;
        out_i2s16[i * 2 + 1] = y16;
    }

    dsp->fade_done = fade_done;
}
