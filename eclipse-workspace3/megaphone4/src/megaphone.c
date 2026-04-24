/*
 * megaphone_nlms_aec.c
 *
 * PulseAudio megaphone with a simple time-domain NLMS adaptive echo canceller.
 *
 * Notes:
 * - This is a simplified, original NLMS-based AEC implementation.
 * - Not as robust as WebRTC AEC, but effective in many rooms.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_nlms_aec.c -o megaphone_nlms_aec \
 *     $(pkg-config --cflags --libs libpulse-simple) -lm
 *
 * Run:
 *   ./megaphone_nlms_aec
 *
 * Tuning:
 * - SAMPLE_RATE: 16000 or 44100
 * - BUFSIZE: frames per block (e.g., 160 for 10 ms @16k)
 * - FILTER_LEN: adaptive filter length in samples (e.g., 4096)
 * - MU: adaptation step size (0.01..0.5 typical; smaller for long filters)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <stdint.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Configuration --- */
#define SAMPLE_RATE   16000        /* set to 16000 or 44100 */
#define CHANNELS      1            /* mono for AEC */
#define BUFSIZE       160          /* frames per block (10 ms @16k) */
#define FILTER_LEN    4096         /* adaptive filter length in samples */
#define MU            0.05f        /* NLMS step size (0..1) */
#define EPSILON       1e-8f        /* regularization to avoid div by zero */
#define LEAKAGE       0.999f       /* small leakage to stabilize coefficients */
#define MAX_COEF      1e6f         /* safety clamp for coefficients */

/* --- Globals --- */
static volatile sig_atomic_t stop_flag = 0;
static void handle_sigint(int sig) { (void)sig; stop_flag = 1; }

/* --- NLMS AEC structure --- */
typedef struct {
    int filter_len;      /* L */
    float *h;            /* filter coefficients [0..L-1] */
    float *xbuf;         /* circular buffer of far-end samples (most recent at index 0) */
    int xbuf_pos;        /* write position (circular) */
} nlms_aec_t;

/* Initialize NLMS AEC */
static nlms_aec_t* nlms_aec_create(int filter_len) {
    nlms_aec_t *aec = (nlms_aec_t*)calloc(1, sizeof(nlms_aec_t));
    if (!aec) return NULL;
    aec->filter_len = filter_len;
    aec->h = (float*)calloc(filter_len, sizeof(float));
    aec->xbuf = (float*)calloc(filter_len, sizeof(float));
    aec->xbuf_pos = 0;
    if (!aec->h || !aec->xbuf) {
        free(aec->h); free(aec->xbuf); free(aec);
        return NULL;
    }
    return aec;
}

/* Free AEC */
static void nlms_aec_destroy(nlms_aec_t *aec) {
    if (!aec) return;
    free(aec->h);
    free(aec->xbuf);
    free(aec);
}

/* Push far-end samples into x buffer (called per-sample) */
static inline void nlms_aec_push_far(nlms_aec_t *aec, float x) {
    /* circular buffer: xbuf_pos points to oldest sample; we overwrite oldest */
    aec->xbuf[aec->xbuf_pos] = x;
    aec->xbuf_pos++;
    if (aec->xbuf_pos >= aec->filter_len) aec->xbuf_pos = 0;
}

/* Read x[n-k] where k=0 is most recent sample */
static inline float nlms_aec_x_at(nlms_aec_t *aec, int k) {
    int idx = aec->xbuf_pos - 1 - k;
    if (idx < 0) idx += aec->filter_len;
    return aec->xbuf[idx];
}

/* Estimate echo y_hat = sum h[k]*x[n-k] */
static float nlms_aec_estimate(nlms_aec_t *aec) {
    float y = 0.0f;
    int L = aec->filter_len;
    /* simple loop; can be optimized with SIMD */
    for (int k = 0; k < L; ++k) {
        y += aec->h[k] * nlms_aec_x_at(aec, k);
    }
    return y;
}

/* Update filter coefficients using NLMS for one sample */
static void nlms_aec_update(nlms_aec_t *aec, float e, float mu) {
    /* compute energy of x vector */
    float energy = 0.0f;
    int L = aec->filter_len;
    for (int k = 0; k < L; ++k) {
        float xv = nlms_aec_x_at(aec, k);
        energy += xv * xv;
    }
    float norm = energy + EPSILON;
    float factor = mu / norm;
    /* update h: h[k] += factor * e * x[n-k] */
    for (int k = 0; k < L; ++k) {
        float xv = nlms_aec_x_at(aec, k);
        float delta = factor * e * xv;
        /* leakage for stability */
        aec->h[k] = aec->h[k] * LEAKAGE + delta;
        /* clamp */
        if (aec->h[k] > MAX_COEF) aec->h[k] = MAX_COEF;
        if (aec->h[k] < -MAX_COEF) aec->h[k] = -MAX_COEF;
    }
}

/* Reset filter coefficients */
static void nlms_aec_reset(nlms_aec_t *aec) {
    memset(aec->h, 0, sizeof(float) * aec->filter_len);
    memset(aec->xbuf, 0, sizeof(float) * aec->filter_len);
    aec->xbuf_pos = 0;
}

/* --- Utility: compute RMS --- */
static double compute_rms_int16(const int16_t *buf, int n) {
    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        double s = buf[i] / 32768.0;
        sum += s * s;
    }
    return sqrt(sum / (double)n + 1e-12);
}

/* --- Main program: PulseAudio I/O + NLMS AEC --- */
int main(void) {
    /* PulseAudio sample spec */
    static const pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = SAMPLE_RATE,
        .channels = CHANNELS
    };

    pa_simple *s_in = NULL, *s_out = NULL;
    int error = 0;

    /* signal handler */
    struct sigaction sa;
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        perror("sigaction");
        return 1;
    }

    /* open PulseAudio streams */
    s_in = pa_simple_new(NULL, "Megaphone-NLMS-AEC", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) {
        fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error));
        return 1;
    }
    s_out = pa_simple_new(NULL, "Megaphone-NLMS-AEC", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);
    if (!s_out) {
        fprintf(stderr, "pa_simple_new (playback) failed: %s\n", pa_strerror(error));
        pa_simple_free(s_in);
        return 1;
    }

    /* allocate buffers */
    const size_t bytes = BUFSIZE * sizeof(int16_t);
    int16_t *mic_buf = (int16_t*)malloc(bytes);
    int16_t *play_buf = (int16_t*)malloc(bytes);
    int16_t *ref_buf = (int16_t*)malloc(bytes); /* what we actually played last iteration */

    if (!mic_buf || !play_buf || !ref_buf) {
        fprintf(stderr, "Allocation failed\n");
        free(mic_buf); free(play_buf); free(ref_buf);
        pa_simple_free(s_in); pa_simple_free(s_out);
        return 1;
    }
    memset(ref_buf, 0, bytes);

    /* create NLMS AEC */
    nlms_aec_t *aec = nlms_aec_create(FILTER_LEN);
    if (!aec) {
        fprintf(stderr, "Failed to create AEC\n");
        free(mic_buf); free(play_buf); free(ref_buf);
        pa_simple_free(s_in); pa_simple_free(s_out);
        return 1;
    }

    printf("Megaphone NLMS AEC running\n");
    printf("Sample rate: %d, BUFSIZE: %d, FILTER_LEN: %d, MU: %.4f\n",
           SAMPLE_RATE, BUFSIZE, FILTER_LEN, MU);
    printf("Press Ctrl+C to stop\n");

    double chunk_time = (double)BUFSIZE / (double)SAMPLE_RATE;
    double silence_timer = 0.0;
    float gate_val = 0.0f;
    float current_gain = 1.0f;
    int ui_tick = 0;

    while (!stop_flag) {
        /* 1) Read mic */
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        /* 2) For each sample in block: push far-end (ref) samples into x buffer,
         *    estimate echo, subtract from mic, update filter (NLMS).
         *
         *    Note: we use the ref_buf (what we played previously) as far-end.
         *    This assumes the playback we wrote in the previous loop is the
         *    signal that arrives at the loudspeaker (no extra system delay).
         *    If your system adds latency, you may need to shift ref_buf accordingly.
         */

        for (int n = 0; n < BUFSIZE; ++n) {
            /* push far-end sample (convert to float) */
            float far = (float)ref_buf[n] / 32768.0f;
            nlms_aec_push_far(aec, far);

            /* estimate echo */
            float y_hat = nlms_aec_estimate(aec);

            /* near-end sample */
            float near = (float)mic_buf[n] / 32768.0f;

            /* error = near - y_hat (this is the cleaned signal) */
            float e = near - y_hat;

            /* update filter with NLMS using error e */
            nlms_aec_update(aec, e, MU);

            /* apply simple AGC/gain/gate if desired (here we keep unity) */
            float out = e * current_gain * gate_val;
            /* for now, open gate fully to hear result; you can integrate gate logic */
            out = e;

            /* limiter and convert back to int16 */
            if (out > 0.9999f) out = 0.9999f;
            if (out < -0.9999f) out = -0.9999f;
            play_buf[n] = (int16_t)lrintf(out * 32767.0f);
        }

        /* 3) Playback processed block */
        if (pa_simple_write(s_out, play_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_write() failed: %s\n", pa_strerror(error));
            break;
        }

        /* 4) Update ref_buf with what we actually played (for next AEC iteration) */
        memcpy(ref_buf, play_buf, bytes);

        /* 5) Optional UI / diagnostics */
        if (++ui_tick % 20 == 0) {
            double rms = compute_rms_int16(play_buf, BUFSIZE);
            printf("\rRMS(out)=%.4f  ", rms);
            fflush(stdout);
        }
    }

    /* drain and cleanup */
    if (s_out) pa_simple_drain(s_out, &error);
    nlms_aec_destroy(aec);
    free(mic_buf); free(play_buf); free(ref_buf);
    if (s_in) pa_simple_free(s_in);
    if (s_out) pa_simple_free(s_out);

    printf("\nStopped.\n");
    return 0;
}
