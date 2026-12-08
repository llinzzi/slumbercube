#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_DSP_NUM_BIQUADS 4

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
    uint32_t rng_state; /* xorshift32 state for 24-bit TPDF dither */
    audio_biquad_q30_t bq[AUDIO_DSP_NUM_BIQUADS];
} audio_dsp_t;

/**
 * Initialize or reconfigure the DSP pipeline for a new track / sample rate.
 * Configures:
 *   1. 110 Hz 2nd-order Butterworth HPF (protects 40mm driver from sub-bass IMD)
 *   2. 220 Hz peaking warmth boost (adaptive loudness compensation at low vol)
 *   3. 1250 Hz peaking cut (-2.5 dB to tame small 3D-printed enclosure boxiness)
 *   4. 6500 Hz gentle high-shelf air boost (compensates back-firing roll-off)
 */
void audio_dsp_init(audio_dsp_t *dsp, uint32_t sample_rate,
                    int volume_pct, uint32_t fade_in_ms);

/**
 * Process decoded 16-bit PCM (mono or stereo) into 32-bit stereo I2S frames:
 *   - Downmixes stereo (L+R)/2 to mono so single-channel NS4168 never drops a channel
 *   - Runs 4-band Q30 biquad EQ in 24-bit internal headroom
 *   - Soft-clips peaks above -0.7 dBFS so EQ boosts never hard-clip
 *   - Applies smooth fade-in and volume scaling into full 32-bit (24-bit MSB) I2S range
 *   - Adds 24-bit LSB TPDF dither so bedside vol=2% retains 18+ bits of clean resolution
 *   - Duplicates mono output to both L and R I2S slots
 *
 * `in_pcm`:      interleaved 16-bit PCM (`frames * src_channels` int16_t values)
 * `frames`:      number of sample frames to process
 * `src_channels`: 1 (mono) or 2 (stereo)
 * `out_i2s32`:   output buffer of `frames * 2` int32_t values (L, R, L, R...)
 */
void audio_dsp_process(audio_dsp_t *dsp,
                       const int16_t *in_pcm,
                       size_t frames,
                       uint8_t src_channels,
                       int32_t *out_i2s32);

#ifdef __cplusplus
}
#endif
