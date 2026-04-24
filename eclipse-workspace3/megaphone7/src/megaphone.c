/*
 * megaphone_aec_vad.c
 *
 * PulseAudio megaphone with NLMS AEC + VAD-based fade-out (no owner detection).
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_aec_vad.c -o megaphone_aec_vad \
 *     $(pkg-config --cflags --libs libpulse-simple) -lm
 *
 * Notes:
 * - Mono, 16-bit PCM.
 * - Tune SAMPLE_RATE, BUFSIZE, FILTER_LEN, thresholds to your hardware/room.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Configuration --- */
#define SAMPLE_RATE       8000      /* 16000 or 44100 */
#define CHANNELS          1
#define BUFSIZE           160        /* frames per block (10 ms @16k) */
#define FILTER_LEN        256       /* adaptive filter length (samples) */

#define MU_MAX            0.12f      /* step size when far-end active and no double-talk */
#define MU_MIN            0.002f     /* step size during double-talk */
#define EPSILON           1e-8f
#define LEAKAGE           0.9995f
#define MAX_COEF          1e6f

/* Double-talk detection */
#define DT_THRESHOLD_RATIO 0.5f
#define FAR_ENERGY_THRESH  1e-8f

/* Residual echo suppression (NLP-like) */
#define NLP_ALPHA         0.92f
#define NLP_SUPPRESSION   0.6f
#define NOISE_FLOOR       1e-6f

/* VAD (energy + spectral flatness) */
#define VAD_RMS_THRESH    0.01f      /* RMS threshold for speech (tune) */
#define VAD_SF_THRESH     0.5f       /* spectral flatness threshold (lower -> tonal) */

/* Fade parameters */
#define FADE_STEP         0.08f      /* per block fade step when not speech */
#define UNFADE_STEP       0.20f      /* per block restore step when speech */

/* Reference delay blocks (if system latency) */
#define REF_DELAY_BLOCKS  0

/* --- Globals --- */
static volatile sig_atomic_t stop_flag = 0;
static void handle_sigint(int sig) { (void)sig; stop_flag = 1; }

/* --- NLMS AEC structure --- */
typedef struct {
    int filter_len;
    float *h;
    float *xbuf;
    int xbuf_pos;
} nlms_aec_t;

static nlms_aec_t* nlms_aec_create(int filter_len) {
    nlms_aec_t *aec = (nlms_aec_t*)calloc(1, sizeof(nlms_aec_t));
    if (!aec) return NULL;
    aec->filter_len = filter_len;
    aec->h = (float*)calloc(filter_len, sizeof(float));
    aec->xbuf = (float*)calloc(filter_len, sizeof(float));
    aec->xbuf_pos = 0;
    if (!aec->h || !aec->xbuf) { free(aec->h); free(aec->xbuf); free(aec); return NULL; }
    return aec;
}

static void nlms_aec_destroy(nlms_aec_t *aec) {
    if (!aec) return;
    free(aec->h); free(aec->xbuf); free(aec);
}

static inline void nlms_aec_push_far(nlms_aec_t *aec, float x) {
    aec->xbuf[aec->xbuf_pos] = x;
    aec->xbuf_pos++;
    if (aec->xbuf_pos >= aec->filter_len) aec->xbuf_pos = 0;
}

static inline float nlms_aec_x_at(nlms_aec_t *aec, int k) {
    int idx = aec->xbuf_pos - 1 - k;
    if (idx < 0) idx += aec->filter_len;
    return aec->xbuf[idx];
}

static float nlms_aec_estimate(nlms_aec_t *aec) {
    float y = 0.0f;
    int L = aec->filter_len;
    for (int k = 0; k < L; ++k) {
        y += aec->h[k] * nlms_aec_x_at(aec, k);
    }
    return y;
}

static void nlms_aec_update(nlms_aec_t *aec, float e, float mu) {
    int L = aec->filter_len;
    float energy = 0.0f;
    for (int k = 0; k < L; ++k) {
        float xv = nlms_aec_x_at(aec, k);
        energy += xv * xv;
    }
    float norm = energy + EPSILON;
    float factor = mu / norm;
    for (int k = 0; k < L; ++k) {
        float xv = nlms_aec_x_at(aec, k);
        float delta = factor * e * xv;
        aec->h[k] = aec->h[k] * LEAKAGE + delta;
        if (aec->h[k] > MAX_COEF) aec->h[k] = MAX_COEF;
        if (aec->h[k] < -MAX_COEF) aec->h[k] = -MAX_COEF;
    }
}

static void nlms_aec_reset(nlms_aec_t *aec) {
    memset(aec->h, 0, sizeof(float) * aec->filter_len);
    memset(aec->xbuf, 0, sizeof(float) * aec->filter_len);
    aec->xbuf_pos = 0;
}

/* --- Small DFT for spectral flatness (real input) --- */
static void compute_mag_spectrum(const float *x, int N, float *mag, int mag_len) {
    for (int k = 0; k < mag_len; ++k) {
        float re = 0.0f, im = 0.0f;
        for (int n = 0; n < N; ++n) {
            float angle = 2.0f * M_PI * k * n / (float)N;
            re += x[n] * cosf(angle);
            im -= x[n] * sinf(angle);
        }
        mag[k] = sqrtf(re*re + im*im) + 1e-12f;
    }
}

/* spectral flatness: geometric mean / arithmetic mean */
static float spectral_flatness(const float *mag, int len) {
    double geo = 1.0;
    double arith = 0.0;
    for (int i = 0; i < len; ++i) {
        geo *= mag[i];
        arith += mag[i];
    }
    geo = pow(geo, 1.0 / (double)len);
    arith = arith / (double)len;
    if (arith <= 0.0) return 0.0f;
    return (float)(geo / arith);
}

/* --- Utility RMS --- */
static double compute_rms_int16(const int16_t *buf, int n) {
    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        double s = buf[i] / 32768.0;
        sum += s * s;
    }
    return sqrt(sum / (double)n + 1e-12);
}

/* --- Main --- */
int main(void) {
    static const pa_sample_spec ss = { PA_SAMPLE_S16LE, SAMPLE_RATE, CHANNELS };
    pa_simple *s_in = NULL, *s_out = NULL;
    int error = 0;

    struct sigaction sa;
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0) { perror("sigaction"); return 1; }

    s_in = pa_simple_new(NULL, "Megaphone-AEC-VAD", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) { fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error)); return 1; }
    s_out = pa_simple_new(NULL, "Megaphone-AEC-VAD", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);
    if (!s_out) { fprintf(stderr, "pa_simple_new (playback) failed: %s\n", pa_strerror(error)); pa_simple_free(s_in); return 1; }

    const size_t bytes = BUFSIZE * sizeof(int16_t);
    int16_t *mic_buf = (int16_t*)malloc(bytes);
    int16_t *play_buf = (int16_t*)malloc(bytes);

    if (!mic_buf || !play_buf) { fprintf(stderr, "Allocation failed\n"); return 1; }

    /* Reference ring for delay compensation */
    int delay_blocks = REF_DELAY_BLOCKS;
    int ref_ring_len = (delay_blocks > 0) ? (delay_blocks + 1) : 1;
    int16_t **ref_ring = (int16_t**)malloc(sizeof(int16_t*) * ref_ring_len);
    for (int i = 0; i < ref_ring_len; ++i) ref_ring[i] = (int16_t*)calloc(BUFSIZE, sizeof(int16_t));
    int ref_ring_pos = 0;

    nlms_aec_t *aec = nlms_aec_create(FILTER_LEN);
    if (!aec) { fprintf(stderr, "AEC create failed\n"); return 1; }

    /* FFT buffers */
    const int FFT_SIZE = 256;
    const int MAG_LEN = FFT_SIZE / 2;
    float fft_in[FFT_SIZE];
    float mag[MAG_LEN];

    float echo_power_est = 0.0f;
    float out_fade = 1.0f; /* 1.0 = full, 0.0 = muted */
    int ui_tick = 0;

    printf("Megaphone AEC with VAD fade-out (no owner detection)\n");
    printf("SR=%d BUFSIZE=%d FILTER_LEN=%d\n", SAMPLE_RATE, BUFSIZE, FILTER_LEN);
    printf("Ctrl-C to stop\n");

    while (!stop_flag) {
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        int ref_index = (ref_ring_pos + 1) % ref_ring_len;
        int16_t *ref_block = ref_ring[ref_index];

        /* energies for double-talk detection */
        double far_energy = 0.0, near_energy = 0.0;
        for (int i = 0; i < BUFSIZE; ++i) {
            double f = ref_block[i] / 32768.0;
            double n = mic_buf[i] / 32768.0;
            far_energy += f * f;
            near_energy += n * n;
        }
        far_energy /= BUFSIZE;
        near_energy /= BUFSIZE;

        int double_talk = 0;
        if (far_energy > FAR_ENERGY_THRESH) {
            if (near_energy > DT_THRESHOLD_RATIO * far_energy) double_talk = 1;
        } else {
            double_talk = 0;
        }

        /* VAD: RMS + spectral flatness */
        double rms = compute_rms_int16(mic_buf, BUFSIZE);
        /* prepare FFT input (zero-pad) */
        for (int i = 0; i < FFT_SIZE; ++i) {
            if (i < BUFSIZE) fft_in[i] = (float)mic_buf[i] / 32768.0f;
            else fft_in[i] = 0.0f;
        }
        compute_mag_spectrum(fft_in, FFT_SIZE, mag, MAG_LEN);
        float sf = spectral_flatness(mag, MAG_LEN); /* 0..1, speech tends to be less flat than noise */

        int is_speech = 0;
        if (rms > VAD_RMS_THRESH && sf > VAD_SF_THRESH) is_speech = 1;

        /* adaptive mu */
        float mu = double_talk ? MU_MIN : MU_MAX;
        if (!is_speech) mu = MU_MIN; /* be conservative when no speech */

        /* per-sample processing */
        for (int n = 0; n < BUFSIZE; ++n) {
            float far = (float)ref_block[n] / 32768.0f;
            nlms_aec_push_far(aec, far);
            float y_hat = nlms_aec_estimate(aec);
            float near = (float)mic_buf[n] / 32768.0f;
            float e = near - y_hat;
            if (far_energy > FAR_ENERGY_THRESH && is_speech) {
                nlms_aec_update(aec, e, mu);
            }
            /* update echo power estimate */
            float y2 = y_hat * y_hat;
            echo_power_est = NLP_ALPHA * echo_power_est + (1.0f - NLP_ALPHA) * y2;
            float near_power = e * e + NOISE_FLOOR;
            float ratio = echo_power_est / near_power;
            float gain = 1.0f / (1.0f + NLP_SUPPRESSION * ratio);
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;
            float out = e * gain;
            /* fade-out when not speech */
            if (!is_speech) {
                out_fade -= FADE_STEP;
                if (out_fade < 0.0f) out_fade = 0.0f;
            } else {
                out_fade += UNFADE_STEP;
                if (out_fade > 1.0f) out_fade = 1.0f;
            }
            out *= out_fade;
            /* limiter */
            if (out > 0.9999f) out = 0.9999f;
            if (out < -0.9999f) out = -0.9999f;
            play_buf[n] = (int16_t)lrintf(out * 32767.0f);
        }

        /* playback */
        if (pa_simple_write(s_out, play_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_write() failed: %s\n", pa_strerror(error));
            break;
        }

        /* update reference ring */
        memcpy(ref_ring[ref_ring_pos], play_buf, bytes);
        ref_ring_pos = (ref_ring_pos + 1) % ref_ring_len;

        if (++ui_tick % 20 == 0) {
            printf("\rVAD:%d  RMS:%.4f  SF:%.3f  DT:%d  OUT_FADE:%.2f   ",
                   is_speech, rms, sf, double_talk, out_fade);
            fflush(stdout);
        }
    }

    if (s_out) pa_simple_drain(s_out, &error);
    nlms_aec_destroy(aec);
    free(mic_buf); free(play_buf);
    for (int i = 0; i < ref_ring_len; ++i) free(ref_ring[i]);
    free(ref_ring);
    if (s_in) pa_simple_free(s_in);
    if (s_out) pa_simple_free(s_out);

    printf("\nStopped.\n");
    return 0;
}
