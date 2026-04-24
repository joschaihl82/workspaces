/*
 * megaphone_nlms_aec_improved2.c
 *
 * PulseAudio megaphone with NLMS AEC + double-talk detection + adaptive mu
 * + simple residual-echo suppression (NLP-like).
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_nlms_aec_improved2.c -o megaphone_nlms_aec_improved2 \
 *     $(pkg-config --cflags --libs libpulse-simple) -lm
 *
 * Hinweise:
 * - Mono, 16-bit PCM.
 * - Tune FILTER_LEN, MU_MAX, MU_MIN, NLP_SUPPRESSION, REF_DELAY_BLOCKS.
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

/* --- Konfiguration --- */
#define SAMPLE_RATE       16000      /* 16000 oder 44100 */
#define CHANNELS          1
#define BUFSIZE           160        /* frames per block (10 ms @16k) */
#define FILTER_LEN        4096       /* adaptive filter length (samples) */

/* NLMS / Adaptation */
#define MU_MAX            0.15f      /* maximale Schrittweite (bei nur Fernsignal) */
#define MU_MIN            0.001f     /* minimale Schrittweite (bei Doubletalk) */
#define EPSILON           1e-8f
#define LEAKAGE           0.9995f    /* leichte Vergessensrate */
#define MAX_COEF          1e6f

/* Double-talk detection */
#define DT_THRESHOLD_RATIO 0.5f      /* near_energy > ratio * far_energy => double-talk */
#define FAR_ENERGY_THRESH  1e-8f

/* Residual echo suppression (NLP-like) */
#define NLP_ALPHA         0.9f       /* Glättungsfaktor für Echo-Power-Schätzung (0..1) */
#define NLP_SUPPRESSION   0.6f       /* zusätzliche Dämpfung bei hohem Echo (0..1, 1=stark) */
#define NOISE_FLOOR       1e-6f

/* Referenz-Delay (in Blöcken) falls Systemlatenz vorhanden */
#define REF_DELAY_BLOCKS  0          /* z.B. 1 oder 2, experimentell einstellen */

/* --- Globals --- */
static volatile sig_atomic_t stop_flag = 0;
static void handle_sigint(int sig) { (void)sig; stop_flag = 1; }

/* --- NLMS AEC Struktur --- */
typedef struct {
    int filter_len;
    float *h;        /* Koeffizienten */
    float *xbuf;     /* circular buffer far-end samples */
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

    s_in = pa_simple_new(NULL, "Megaphone-NLMS-AEC2", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) { fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error)); return 1; }
    s_out = pa_simple_new(NULL, "Megaphone-NLMS-AEC2", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);
    if (!s_out) { fprintf(stderr, "pa_simple_new (playback) failed: %s\n", pa_strerror(error)); pa_simple_free(s_in); return 1; }

    const size_t bytes = BUFSIZE * sizeof(int16_t);
    int16_t *mic_buf = (int16_t*)malloc(bytes);
    int16_t *play_buf = (int16_t*)malloc(bytes);
    /* ring of reference blocks to implement REF_DELAY_BLOCKS */
    int delay_blocks = REF_DELAY_BLOCKS;
    int ref_ring_len = (delay_blocks > 0) ? (delay_blocks + 1) : 1;
    int16_t **ref_ring = (int16_t**)malloc(sizeof(int16_t*) * ref_ring_len);
    for (int i = 0; i < ref_ring_len; ++i) {
        ref_ring[i] = (int16_t*)calloc(BUFSIZE, sizeof(int16_t));
    }
    int ref_ring_pos = 0;

    if (!mic_buf || !play_buf || !ref_ring) {
        fprintf(stderr, "Allocation failed\n");
        return 1;
    }

    nlms_aec_t *aec = nlms_aec_create(FILTER_LEN);
    if (!aec) { fprintf(stderr, "AEC create failed\n"); return 1; }

    /* state for residual echo suppression */
    float echo_power_est = 0.0f;

    printf("Megaphone NLMS AEC v2\n");
    printf("SR=%d BUFSIZE=%d FILTER_LEN=%d REF_DELAY_BLOCKS=%d\n", SAMPLE_RATE, BUFSIZE, FILTER_LEN, REF_DELAY_BLOCKS);
    printf("Ctrl-C to stop\n");

    int ui_tick = 0;
    while (!stop_flag) {
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        /* select reference block with delay compensation */
        int ref_index = (ref_ring_pos + 1) % ref_ring_len; /* oldest available after write */
        int16_t *ref_block = ref_ring[ref_index];

        /* compute energies for double-talk detection */
        double far_energy = 0.0, near_energy = 0.0;
        for (int i = 0; i < BUFSIZE; ++i) {
            double f = ref_block[i] / 32768.0;
            double n = mic_buf[i] / 32768.0;
            far_energy += f * f;
            near_energy += n * n;
        }
        far_energy /= BUFSIZE;
        near_energy /= BUFSIZE;

        /* double-talk decision */
        int double_talk = 0;
        if (far_energy > FAR_ENERGY_THRESH) {
            if (near_energy > DT_THRESHOLD_RATIO * far_energy) double_talk = 1;
        } else {
            /* if far is very small, treat as no far-end */
            double_talk = 0;
        }

        /* adaptive mu */
        float mu = double_talk ? MU_MIN : MU_MAX;

        /* per-sample processing */
        for (int n = 0; n < BUFSIZE; ++n) {
            /* push far-end sample into AEC x buffer (use delayed ref sample) */
            float far = (float)ref_block[n] / 32768.0f;
            nlms_aec_push_far(aec, far);

            /* estimate echo */
            float y_hat = nlms_aec_estimate(aec);

            /* near-end sample */
            float near = (float)mic_buf[n] / 32768.0f;

            /* error = near - y_hat */
            float e = near - y_hat;

            /* update filter only if far-end active (helps stability) */
            if (far_energy > FAR_ENERGY_THRESH) {
                nlms_aec_update(aec, e, mu);
            }

            /* update echo power estimate (smoothed) from y_hat */
            float y2 = y_hat * y_hat;
            echo_power_est = NLP_ALPHA * echo_power_est + (1.0f - NLP_ALPHA) * y2;

            /* compute suppression gain based on echo-to-near ratio */
            float near_power = e * e + NOISE_FLOOR;
            float ratio = echo_power_est / near_power;
            /* gain in [0,1], stronger suppression when ratio large */
            float gain = 1.0f / (1.0f + NLP_SUPPRESSION * ratio);
            /* clamp gain */
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;

            /* apply gain to error (this is the NLP stage) */
            float out = e * gain;

            /* simple limiter */
            if (out > 0.9999f) out = 0.9999f;
            if (out < -0.9999f) out = -0.9999f;

            play_buf[n] = (int16_t)lrintf(out * 32767.0f);
        }

        /* write to playback */
        if (pa_simple_write(s_out, play_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_write() failed: %s\n", pa_strerror(error));
            break;
        }

        /* push current played block into ref ring (for future AEC calls) */
        memcpy(ref_ring[ref_ring_pos], play_buf, bytes);
        ref_ring_pos = (ref_ring_pos + 1) % ref_ring_len;

        /* UI */
        if (++ui_tick % 20 == 0) {
            double rms_out = compute_rms_int16(play_buf, BUFSIZE);
            printf("\rDT:%d  FAR_E:%.6f  NEAR_E:%.6f  RMS_out:%.4f  echo_pow:%.6e   ",
                   double_talk, far_energy, near_energy, rms_out, (double)echo_power_est);
            fflush(stdout);
        }
    }

    /* drain and cleanup */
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
