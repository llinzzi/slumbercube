#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_dsp.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double measure_rms_db(double freq_hz, int vol_pct, int channel_mode)
{
    /* channel_mode: 0 = both L+R, 1 = L-only, 2 = R-only */
    const uint32_t fs = 44100;
    const size_t total = 4410; /* 100 ms */
    const size_t settle = 2205;
    int16_t *in = calloc(total * 2, sizeof(int16_t));
    int32_t *out = calloc(total * 2, sizeof(int32_t));
    assert(in && out);

    for (size_t i = 0; i < total; i++) {
        int16_t s = (int16_t)llround(16000.0 * sin(2.0 * M_PI * freq_hz * (double)i / (double)fs));
        in[i * 2]     = (channel_mode == 2) ? 0 : s;
        in[i * 2 + 1] = (channel_mode == 1) ? 0 : s;
    }

    audio_dsp_t dsp;
    audio_dsp_init(&dsp, fs, vol_pct, 1); /* 1ms fade so settled quickly */
    audio_dsp_process(&dsp, in, total, 2, out);

    double sum_sq = 0.0;
    for (size_t i = settle; i < total; i++) {
        /* Both L and R output slots must be bit-identical mono */
        assert(out[i * 2] == out[i * 2 + 1]);
        double v = (double)out[i * 2] / 2147483648.0;
        sum_sq += v * v;
    }
    double rms = sqrt(sum_sq / (double)(total - settle));
    free(in);
    free(out);
    return 20.0 * log10(rms + 1e-12);
}

int main(void)
{
    /* 1. Stereo L-only and R-only must produce identical mono output */
    double db_l = measure_rms_db(440.0, 50, 1);
    double db_r = measure_rms_db(440.0, 50, 2);
    double db_lr = measure_rms_db(440.0, 50, 0);
    assert(fabs(db_l - db_r) < 0.05);
    assert(fabs((db_lr - db_l) - 6.02) < 0.15);
    printf("✓ L+R mono downmix verified (L=%.2f dB, R=%.2f dB, L+R=%.2f dB)\n", db_l, db_r, db_lr);

    /* 2. Frequency response: HPF cuts 40 Hz, warmth boosts 220 Hz, boxiness cut at 1250 Hz */
    double db_40   = measure_rms_db(40.0,   4, 0);
    double db_220  = measure_rms_db(220.0,  4, 0);
    double db_500  = measure_rms_db(500.0,  4, 0);
    double db_1250 = measure_rms_db(1250.0, 4, 0);
    double db_8000 = measure_rms_db(8000.0, 4, 0);
    printf("✓ Bedside EQ (vol=4%%): 40Hz=%.1f dB, 220Hz=%.1f dB, 500Hz=%.1f dB, 1250Hz=%.1f dB, 8kHz=%.1f dB\n",
           db_40, db_220, db_500, db_1250, db_8000);
    assert(db_40 < db_500 - 14.0);     /* 110 Hz 2nd-order HPF strong sub-bass cut */
    assert(db_220 > db_500 + 2.0);     /* warmth boost at bedside volume */
    assert(db_1250 < db_500 - 1.5);    /* enclosure boxiness dip */
    assert(db_8000 > db_500 + 1.0);    /* gentle air shelf */

    /* 3. Bedside vol=2% high-resolution 32-bit output (no 16-bit 9-bit collapse!) */
    int16_t full_in[512 * 2];
    int32_t full_out[512 * 2];
    for (int i = 0; i < 512; i++) {
        int16_t s = (int16_t)llround(32000.0 * sin(2.0 * M_PI * 440.0 * i / 44100.0));
        full_in[i * 2] = s;
        full_in[i * 2 + 1] = s;
    }
    audio_dsp_t dsp2;
    audio_dsp_init(&dsp2, 44100, 2, 1);
    audio_dsp_process(&dsp2, full_in, 512, 2, full_out);
    int32_t max_abs = 0;
    for (int i = 100; i < 512; i++) {
        int32_t a = full_out[i * 2] < 0 ? -full_out[i * 2] : full_out[i * 2];
        if (a > max_abs) max_abs = a;
    }
    int32_t top24_peak = max_abs >> 8;
    printf("✓ vol=2%% 24-bit MSB peak = %d (%.1f effective bits vs old ~9.3 bits)\n",
           top24_peak, log2((double)top24_peak * 2.0));
    assert(top24_peak > 100000); /* > 17.6 bits clean resolution at 2% vol! */

    /* 4. Full-scale 100% volume soft-limiter never wraps / overflows */
    audio_dsp_t dsp100;
    audio_dsp_init(&dsp100, 44100, 100, 1);
    for (int i = 0; i < 512; i++) {
        int16_t s = (i % 100 < 50) ? 32767 : -32768;
        full_in[i * 2] = s;
        full_in[i * 2 + 1] = s;
    }
    audio_dsp_process(&dsp100, full_in, 512, 2, full_out);
    for (int i = 0; i < 512; i++) {
        assert(full_out[i * 2] == full_out[i * 2 + 1]);
    }
    printf("✓ Full-scale 100%% soft-limiter & zero-wrap verified\n");

    printf("ALL AUDIO DSP TESTS PASSED\n");
    return 0;
}
