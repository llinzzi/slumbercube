#include "audio_dsp.h"
#include "product_utils.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Q30 coefficient scale (1.0 == 1 << 30). Fits [-2.0, +2.0) safely in int32_t
 * (Audio EQ Cookbook normalized biquad coefficients satisfy |b|, |a| <= 2.0
 * for all standard HPF / gentle peaking / gentle shelf filters). */
#define Q30_SCALE (1073741824.0) /* 2^30 */

/* Internal sample representation: Q23 (16-bit input << 8 => +/- 8,388,608).
 * Leaves 7 bits of headroom inside int32_t for EQ gain peaks. */
#define Q23_FULL_SCALE 8388608
#define Q23_SOFT_KNEE  7549747 /* 0.90 * 2^23 */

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

static void biquad_design_high_shelf(audio_biquad_q30_t *bq, double fs, double fc, double q, double gain_db)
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
    double two_sqrtA_alpha = 2.0 * sqrt(A) * alpha;

    double a0 = (A + 1.0) - (A - 1.0) * cw + two_sqrtA_alpha;
    bq->b0 = double_to_q30((A * ((A + 1.0) + (A - 1.0) * cw + two_sqrtA_alpha)) / a0);
    bq->b1 = double_to_q30((-2.0 * A * ((A - 1.0) + (A + 1.0) * cw)) / a0);
    bq->b2 = double_to_q30((A * ((A + 1.0) + (A - 1.0) * cw - two_sqrtA_alpha)) / a0);
    bq->a1 = double_to_q30((2.0 * ((A - 1.0) - (A + 1.0) * cw)) / a0);
    bq->a2 = double_to_q30(((A + 1.0) - (A - 1.0) * cw - two_sqrtA_alpha) / a0);
    bq->z1 = 0;
    bq->z2 = 0;
}

static inline int32_t biquad_step_q30(audio_biquad_q30_t *bq, int32_t x)
{
    /* Direct Form II Transposed with 64-bit MAC for zero internal overflow */
    int64_t acc = (int64_t)bq->b0 * (int64_t)x + ((int64_t)bq->z1 << 30);
    int32_t y = (int32_t)(acc >> 30);

    int64_t z1_acc = (int64_t)bq->b1 * (int64_t)x - (int64_t)bq->a1 * (int64_t)y + ((int64_t)bq->z2 << 30);
    int64_t z2_acc = (int64_t)bq->b2 * (int64_t)x - (int64_t)bq->a2 * (int64_t)y;

    bq->z1 = (int32_t)(z1_acc >> 30);
    bq->z2 = (int32_t)(z2_acc >> 30);
    return y;
}

/* Smooth soft-knee saturator in Q23 so +3..4 dB EQ boosts on loud masters
 * compress gently instead of hard-clipping. */
static inline int32_t soft_limit_q23(int32_t x)
{
    if (x > Q23_SOFT_KNEE) {
        int32_t over = x - Q23_SOFT_KNEE;
        /* Asymptotic bend toward Q23_FULL_SCALE - 1 */
        int32_t room = (Q23_FULL_SCALE - 1) - Q23_SOFT_KNEE;
        x = Q23_SOFT_KNEE + (int32_t)(((int64_t)over * room) / (over + room));
    } else if (x < -Q23_SOFT_KNEE) {
        int32_t over = (-x) - Q23_SOFT_KNEE;
        int32_t room = (Q23_FULL_SCALE - 1) - Q23_SOFT_KNEE;
        x = -(Q23_SOFT_KNEE + (int32_t)(((int64_t)over * room) / (over + room)));
    }
    return x;
}

static inline uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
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
    dsp->rng_state = 0x2468ACE1u;

    /* Adaptive Fletcher-Munson loudness compensation:
     * At quiet bedside volumes (<= 15%), add warmth & gentle air so piano and
     * soft vocals sound full rather than thin/telephonic. At higher volumes,
     * dial back boosts to preserve headroom and prevent small-driver distortion. */
    double low_factor = 0.0;
    if (volume_pct <= 10) {
        low_factor = 1.0;
    } else if (volume_pct < 50) {
        low_factor = (50.0 - (double)volume_pct) / 40.0;
    }

    double warmth_db = 1.5 + 2.5 * low_factor; /* +4.0 dB at bedside, +1.5 dB loud */
    double air_db    = 1.0 + 1.5 * low_factor; /* +2.5 dB at bedside, +1.0 dB loud */

    double fs = (double)sample_rate;
    biquad_design_hpf(&dsp->bq[0],        fs,  110.0, 0.7071);
    biquad_design_peaking(&dsp->bq[1],    fs,  220.0, 1.1,  warmth_db);
    biquad_design_peaking(&dsp->bq[2],    fs, 1250.0, 1.4, -2.5);
    biquad_design_high_shelf(&dsp->bq[3], fs, 6500.0, 0.7071, air_db);
}

void audio_dsp_process(audio_dsp_t *dsp,
                       const int16_t *in_pcm,
                       size_t frames,
                       uint8_t src_channels,
                       int32_t *out_i2s32)
{
    if (!dsp || !in_pcm || !out_i2s32 || frames == 0) return;

    if (dsp->gain_q15 == 0) {
        memset(out_i2s32, 0, frames * 2 * sizeof(int32_t));
        return;
    }

    const uint32_t gain_q15 = dsp->gain_q15;
    uint32_t fade_done = dsp->fade_done;
    const uint32_t fade_total = dsp->fade_total;
    uint32_t rng = dsp->rng_state;

    for (size_t i = 0; i < frames; i++) {
        /* 1. Promote to Q23 with exact (L + R)/2 mono downmix (no dropped channel!) */
        int32_t x;
        if (src_channels == 1) {
            x = ((int32_t)in_pcm[i]) << 8;
        } else {
            int32_t sum = (int32_t)in_pcm[i * 2] + (int32_t)in_pcm[i * 2 + 1];
            x = sum << 7; /* ((L + R) / 2) << 8, preserves 0.5-LSB sum precision */
        }

        /* 2. 4-band Q30 biquad EQ (HPF + warmth + boxiness cut + air shelf) */
        x = biquad_step_q30(&dsp->bq[0], x);
        x = biquad_step_q30(&dsp->bq[1], x);
        x = biquad_step_q30(&dsp->bq[2], x);
        x = biquad_step_q30(&dsp->bq[3], x);

        /* 3. Soft limiter before volume scaling */
        x = soft_limit_q23(x);

        /* 4. Smooth fade-in + volume scaling into full 32-bit (24-bit MSB) I2S range */
        uint32_t eff = gain_q15;
        if (fade_done < fade_total) {
            eff = (uint32_t)(((uint64_t)gain_q15 * fade_done) / fade_total);
            fade_done++;
        }

        /* Q23 * Q15 = Q38; >> 7 yields Q31 (full int32_t range for 32-bit I2S) */
        int64_t scaled = ((int64_t)x * (int64_t)eff) >> 7;

        /* 5. 1-LSB TPDF dither at 24-bit boundary (bit 8 of 32-bit word) */
        uint32_t r = xorshift32(&rng);
        int32_t d1 = (int32_t)(r & 0xFFu);
        int32_t d2 = (int32_t)((r >> 8) & 0xFFu);
        scaled += (int64_t)(d1 - d2); /* triangular PDF in [-255, +255] */

        int32_t y32;
        if (scaled >= (int64_t)INT32_MAX) y32 = INT32_MAX;
        else if (scaled <= (int64_t)INT32_MIN) y32 = INT32_MIN;
        else y32 = (int32_t)scaled;

        /* 6. Duplicate mono to both L and R 32-bit I2S slots */
        out_i2s32[i * 2]     = y32;
        out_i2s32[i * 2 + 1] = y32;
    }

    dsp->fade_done = fade_done;
    dsp->rng_state = rng;
}
