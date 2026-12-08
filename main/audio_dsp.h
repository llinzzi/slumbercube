#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_DSP_NUM_BIQUADS 3

typedef struct {
    int32_t b0, b1, b2; /* Q30 coefficients */
    int32_t a1, a2;     /* Q30 coefficients (normalized by a0) */
    int32_t z1, z2;     /* Direct Form II Transposed state (Q23) */
} audio_biquad_q30_t;

typedef struct {
    uint32_t sample_rate;
    int      volume_pct;
    uint32_t gain_q15;
    uint32_t fade_done;
    uint32_t fade_total;
    audio_biquad_q30_t bq[AUDIO_DSP_NUM_BIQUADS];
} audio_dsp_t;

/**
 * Initialize or reconfigure the DSP pipeline for a new track / sample rate.
 * Tuned for 40mm micro-speaker driven by native 16-bit I2S NS4168:
 *   1. 110 Hz 2nd-order Butterworth HPF (protects 40mm driver from sub-bass IMD)
 *   2. 220 Hz gentle warmth peaking EQ (bedside body without muddiness)
 *   3. 1250 Hz gentle cut (-2.0 dB to tame small 3D-printed enclosure boxiness)
 * Highs are left flat (no shelf boost / no dither hiss).
 */
void audio_dsp_init(audio_dsp_t *dsp, uint32_t sample_rate,
                    int volume_pct, uint32_t fade_in_ms);

/**
 * Process decoded 16-bit PCM (mono or stereo) into native 16-bit stereo I2S frames:
 *   - Exact (L+R)/2 mono downmix so single-channel NS4168 never drops a channel
 *   - 3-band Q30 biquad EQ in 24-bit internal headroom
 *   - Soft limiter + smooth fade-in + exact symmetric-rounded 16-bit output
 *   - Duplicates mono output to both L and R 16-bit I2S slots
 */
void audio_dsp_process(audio_dsp_t *dsp,
                       const int16_t *in_pcm,
                       size_t frames,
                       uint8_t src_channels,
                       int16_t *out_i2s16);

#ifdef __cplusplus
}
#endif
