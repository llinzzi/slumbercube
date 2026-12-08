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
    const uint32_t fs = 44100;
    const size_t total = 4410;
    const size_t settle = 2205;
    int16_t *in = calloc(total * 2, sizeof(int16_t));
    int16_t *out = calloc(total * 2, sizeof(int16_t));
    assert(in && out);

    for (size_t i = 0; i < total; i++) {
        int16_t s = (int16_t)llround(16000.0 * sin(2.0 * M_PI * freq_hz * (double)i / (double)fs));
        in[i * 2]     = (channel_mode == 2) ? 0 : s;
        in[i * 2 + 1] = (channel_mode == 1) ? 0 : s;
    }

    audio_dsp_t dsp;
    audio_dsp_init(&dsp, fs, vol_pct, 1);
    audio_dsp_process(&dsp, in, total, 2, out);

    double sum_sq = 0.0;
    for (size_t i = settle; i < total; i++) {
        assert(out[i * 2] == out[i * 2 + 1]);
        double v = (double)out[i * 2] / 32768.0;
        sum_sq += v * v;
    }
    double rms = sqrt(sum_sq / (double)(total - settle));
    free(in);
    free(out);
    return 20.0 * log10(rms + 1e-12);
}

int main(void)
{
    double db_l = measure_rms_db(440.0, 50, 1);
    double db_r = measure_rms_db(440.0, 50, 2);
    double db_lr = measure_rms_db(440.0, 50, 0);
    assert(fabs(db_l - db_r) < 0.05);
    assert(fabs((db_lr - db_l) - 6.02) < 0.15);
    printf("✓ L+R mono downmix verified (L=%.2f dB, R=%.2f dB, L+R=%.2f dB)\n", db_l, db_r, db_lr);

    double db_40   = measure_rms_db(40.0,   10, 0);
    double db_220  = measure_rms_db(220.0,  10, 0);
    double db_500  = measure_rms_db(500.0,  10, 0);
    double db_1250 = measure_rms_db(1250.0, 10, 0);
    double db_8000 = measure_rms_db(8000.0, 10, 0);
    printf("✓ Native 16-bit DSP EQ (vol=10%%): 40Hz=%.1f dB, 220Hz=%.1f dB, 500Hz=%.1f dB, 1250Hz=%.1f dB, 8kHz=%.1f dB\n",
           db_40, db_220, db_500, db_1250, db_8000);
    assert(db_40 < db_500 - 14.0);
    assert(db_220 > db_500 + 1.5);
    assert(db_1250 < db_500 - 1.2);
    assert(fabs(db_8000 - db_500) < 0.8); /* flat treble, no hiss boost */

    /* Pure silence must output exact zeros (zero cici/hiss) */
    int16_t zeros[512 * 2] = {0};
    int16_t zout[512 * 2];
    audio_dsp_t dsp0;
    audio_dsp_init(&dsp0, 44100, 2, 1);
    audio_dsp_process(&dsp0, zeros, 512, 2, zout);
    for (int i = 0; i < 1024; i++) assert(zout[i] == 0);
    printf("✓ Pure silence outputs exact zero (zero dither hiss)\n");

    printf("ALL AUDIO DSP TESTS PASSED\n");
    return 0;
}
