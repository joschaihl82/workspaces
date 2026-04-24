/*
 * megaphone_nlms_aec_record.c
 *
 * PulseAudio recorder with a simple time-domain NLMS adaptive echo canceller.
 * Records processed audio to out.wav until Ctrl+C is pressed.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_nlms_aec_record.c -o megaphone_nlms_aec_record \
 *     $(pkg-config --cflags --libs libpulse-simple) -lm
 *
 * Run:
 *   ./megaphone_nlms_aec_record
 *
 * Notes:
 * - The program no longer opens a playback stream. The far-end is assumed silent.
 * - WAV file is written as 16-bit PCM, mono, SAMPLE_RATE.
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
#define CHANNELS      1            /* mono for AEC and WAV */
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
    for (int k = 0; k < L; ++k) {
        y += aec->h[k] * nlms_aec_x_at(aec, k);
    }
    return y;
}

/* Update filter coefficients using NLMS for one sample */
static void nlms_aec_update(nlms_aec_t *aec, float e, float mu) {
    float energy = 0.0f;
    int L = aec->filter_len;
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

/* --- WAV helper --- */
static int write_wav_header(FILE *f, uint32_t sample_rate, uint16_t channels, uint16_t bits_per_sample, uint32_t data_bytes) {
    if (!f) return -1;
    uint32_t byte_rate = sample_rate * channels * (bits_per_sample / 8);
    uint16_t block_align = channels * (bits_per_sample / 8);
    uint32_t chunk_size = 36 + data_bytes;

    /* RIFF header */
    fwrite("RIFF", 1, 4, f);
    fwrite(&chunk_size, 4, 1, f); /* placeholder, will be updated on close */
    fwrite("WAVE", 1, 4, f);

    /* fmt subchunk */
    fwrite("fmt ", 1, 4, f);
    uint32_t subchunk1_size = 16;
    fwrite(&subchunk1_size, 4, 1, f);
    uint16_t audio_format = 1; /* PCM */
    fwrite(&audio_format, 2, 1, f);
    fwrite(&channels, 2, 1, f);
    fwrite(&sample_rate, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits_per_sample, 2, 1, f);

    /* data subchunk */
    fwrite("data", 1, 4, f);
    fwrite(&data_bytes, 4, 1, f); /* placeholder, will be updated on close */

    return 0;
}

/* Update WAV sizes (seek back and write correct sizes) */
static int update_wav_header_sizes(FILE *f) {
    if (!f) return -1;
    long file_size;
    if (fflush(f) != 0) return -1;
    file_size = ftell(f);
    if (file_size < 0) return -1;

    uint32_t data_bytes = (uint32_t)(file_size - 44);
    uint32_t chunk_size = 36 + data_bytes;

    /* update chunk size at offset 4 */
    if (fseek(f, 4, SEEK_SET) != 0) return -1;
    fwrite(&chunk_size, 4, 1, f);

    /* update data subchunk size at offset 40 */
    if (fseek(f, 40, SEEK_SET) != 0) return -1;
    fwrite(&data_bytes, 4, 1, f);

    return 0;
}

/* --- Main program: PulseAudio record + NLMS AEC -> out.wav --- */
int main(void) {
    static const pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = SAMPLE_RATE,
        .channels = CHANNELS
    };

    pa_simple *s_in = NULL;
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

    /* open PulseAudio record stream */
    s_in = pa_simple_new(NULL, "Megaphone-NLMS-AEC-Record", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) {
        fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error));
        return 1;
    }

    /* allocate buffers */
    const size_t bytes = BUFSIZE * sizeof(int16_t);
    int16_t *mic_buf = (int16_t*)malloc(bytes);
    int16_t *out_buf = (int16_t*)malloc(bytes);

    if (!mic_buf || !out_buf) {
        fprintf(stderr, "Allocation failed\n");
        free(mic_buf); free(out_buf);
        pa_simple_free(s_in);
        return 1;
    }

    /* create NLMS AEC */
    nlms_aec_t *aec = nlms_aec_create(FILTER_LEN);
    if (!aec) {
        fprintf(stderr, "Failed to create AEC\n");
        free(mic_buf); free(out_buf);
        pa_simple_free(s_in);
        return 1;
    }

    /* Open WAV file and write placeholder header */
    FILE *wf = fopen("out.wav", "wb");
    if (!wf) {
        perror("fopen out.wav");
        nlms_aec_destroy(aec);
        free(mic_buf); free(out_buf);
        pa_simple_free(s_in);
        return 1;
    }
    /* initial header with zero data length */
    write_wav_header(wf, SAMPLE_RATE, CHANNELS, 16, 0);

    printf("Recording to out.wav (press Ctrl+C to stop)\n");
    printf("Sample rate: %d, BUFSIZE: %d, FILTER_LEN: %d, MU: %.4f\n",
           SAMPLE_RATE, BUFSIZE, FILTER_LEN, MU);

    /* Since we don't playback anything, far-end is silence (zeros).
     * We still push zeros into the AEC far-end buffer so the filter state evolves.
     */

    int ui_tick = 0;

    while (!stop_flag) {
        /* 1) Read mic */
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        /* 2) Process each sample with AEC (far-end = 0) */
        for (int n = 0; n < BUFSIZE; ++n) {
            /* push far-end sample (silence) */
            nlms_aec_push_far(aec, 0.0f);

            /* estimate echo (should be ~0 since far-end is 0) */
            float y_hat = nlms_aec_estimate(aec);

            /* near-end sample */
            float near = (float)mic_buf[n] / 32768.0f;

            /* error = near - y_hat (cleaned signal) */
            float e = near - y_hat;

            /* update filter with NLMS using error e */
            nlms_aec_update(aec, e, MU);

            /* output is the error (no additional gain/gate applied) */
            float out = e;

            /* limiter and convert back to int16 */
            if (out > 0.9999f) out = 0.9999f;
            if (out < -0.9999f) out = -0.9999f;
            out_buf[n] = (int16_t)lrintf(out * 32767.0f);
        }

        /* 3) Write processed block to WAV file */
        size_t written = fwrite(out_buf, bytes, 1, wf);
        if (written != 1) {
            perror("fwrite");
            break;
        }

        /* 4) Optional UI / diagnostics */
        if (++ui_tick % 20 == 0) {
            double rms = compute_rms_int16(out_buf, BUFSIZE);
            printf("\rRMS(out)=%.4f  ", rms);
            fflush(stdout);
        }
    }

    /* cleanup */
    printf("\nStopping, finalizing WAV header...\n");
    if (wf) {
        if (update_wav_header_sizes(wf) != 0) {
            fprintf(stderr, "Failed to update WAV header sizes\n");
        }
        fclose(wf);
    }

    nlms_aec_destroy(aec);
    free(mic_buf); free(out_buf);
    if (s_in) pa_simple_free(s_in);

    printf("Stopped. out.wav written.\n");
    return 0;
}
