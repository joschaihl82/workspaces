/*
 * megaphone_dynamic_owner.c
 *
 * PulseAudio megaphone with NLMS AEC + double-talk detection + NLP,
 * plus dynamic optimization using a simple owner-speaker enrollment
 * and block-wise spectral similarity. If the input does not match the
 * owner's voice, the output is faded out automatically.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_dynamic_owner.c -o megaphone_dynamic_owner \
 *     $(pkg-config --cflags --libs libpulse-simple) -lm
 *
 * Notes:
 * - Mono, 16-bit PCM.
 * - Enrollment: press Enter when prompted and speak for ENROLL_SECONDS.
 * - Simple spectral features: log band energies from a small DFT.
 * - Tuning parameters below.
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
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Configuration --- */
#define SAMPLE_RATE         16000      /* 16000 or 44100 */
#define CHANNELS            1
#define BUFSIZE             160        /* frames per block (10 ms @16k) */
#define FILTER_LEN          4096       /* adaptive filter length (samples) */

#define ENROLL_SECONDS      3          /* seconds to record owner's voice at start */
#define ENROLL_BLOCKS       ((ENROLL_SECONDS * SAMPLE_RATE) / BUFSIZE)

#define FFT_SIZE            256        /* small DFT size (>= BUFSIZE) */
#define NUM_BANDS           12         /* number of log-frequency bands for features */

/* NLMS / Adaptation */
#define MU_MAX              0.12f
#define MU_MIN              0.002f
#define EPSILON             1e-8f
#define LEAKAGE             0.9995f
#define MAX_COEF            1e6f

/* Double-talk detection */
#define DT_THRESHOLD_RATIO  0.5f
#define FAR_ENERGY_THRESH   1e-8f

/* Residual echo suppression (NLP-like) */
#define NLP_ALPHA           0.92f
#define NLP_SUPPRESSION_MAX 0.85f
#define NOISE_FLOOR         1e-6f

/* Owner similarity thresholds */
#define SIMILARITY_THRESHOLD 0.70f   /* above -> owner speaking */
#define SIMILARITY_FADE_OUT  0.55f   /* below -> start fade out */

/* Fade parameters */
#define FADE_STEP            0.05f   /* per block fade step when not owner */
#define UNFADE_STEP          0.10f   /* per block restore step when owner */

/* Reference delay blocks (if system latency) */
#define REF_DELAY_BLOCKS     0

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

/* --- Simple DFT (real) for small FFT_SIZE --- */
/* Computes magnitude spectrum (only first half) */
static void compute_magnitude_spectrum(const float *x, int N, float *mag, int mag_len) {
    /* zero-pad or truncate to N */
    for (int k = 0; k < mag_len; ++k) mag[k] = 0.0f;
    for (int k = 0; k < mag_len; ++k) {
        float re = 0.0f, im = 0.0f;
        for (int n = 0; n < N; ++n) {
            float angle = 2.0f * M_PI * k * n / (float)N;
            re += x[n] * cosf(angle);
            im -= x[n] * sinf(angle);
        }
        mag[k] = sqrtf(re*re + im*im);
    }
}

/* --- Build log-band features from magnitude spectrum --- */
static void compute_log_band_features(const float *mag, int mag_len, float *feat, int bands, int sr, int fft_size) {
    /* bands spaced roughly on mel/log scale between 50 Hz and sr/2 */
    float fmin = 50.0f;
    float fmax = sr / 2.0f;
    for (int b = 0; b < bands; ++b) {
        float frac = (float)b / (float)(bands - 1);
        /* log spacing */
        float f1 = fmin * powf(fmax / fmin, frac);
        float f2 = fmin * powf(fmax / fmin, (float)(b+1) / (float)(bands));
        if (f2 <= f1) f2 = f1 + 1.0f;
        int k1 = (int)(f1 * fft_size / sr);
        int k2 = (int)(f2 * fft_size / sr);
        if (k1 < 0) k1 = 0;
        if (k2 >= mag_len) k2 = mag_len - 1;
        float sum = 0.0f;
        for (int k = k1; k <= k2; ++k) sum += mag[k];
        feat[b] = logf(sum + 1e-9f);
    }
}

/* --- Cosine similarity between two feature vectors --- */
static float cosine_similarity(const float *a, const float *b, int len) {
    float da = 0.0f, db = 0.0f, dab = 0.0f;
    for (int i = 0; i < len; ++i) {
        dab += a[i] * b[i];
        da += a[i] * a[i];
        db += b[i] * b[i];
    }
    if (da <= 0.0f || db <= 0.0f) return 0.0f;
    return dab / (sqrtf(da) * sqrtf(db));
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

    s_in = pa_simple_new(NULL, "Megaphone-Dyn", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) { fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error)); return 1; }
    s_out = pa_simple_new(NULL, "Megaphone-Dyn", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);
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

    /* Create AEC */
    nlms_aec_t *aec = nlms_aec_create(FILTER_LEN);
    if (!aec) { fprintf(stderr, "AEC create failed\n"); return 1; }

    /* Enrollment: collect ENROLL_BLOCKS blocks and compute average feature vector */
    printf("\n=== Enrollment: Bitte drücken Sie Enter und sprechen Sie %d Sekunden klar ins Laptop-Mikrofon ===\n", ENROLL_SECONDS);
    printf("Drücken Sie Enter, wenn Sie bereit sind...\n");
    getchar();
    printf("Aufnahme startet...\n");

    /* buffers for FFT and features */
    float fft_in[FFT_SIZE];
    int mag_len = FFT_SIZE / 2;
    float mag[FFT_SIZE/2];
    float feat[NUM_BANDS];
    float owner_feat[NUM_BANDS];
    for (int i = 0; i < NUM_BANDS; ++i) owner_feat[i] = 0.0f;

    for (int b = 0; b < ENROLL_BLOCKS; ++b) {
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed during enrollment: %s\n", pa_strerror(error));
            goto cleanup;
        }
        /* prepare FFT input (zero-pad) */
        for (int i = 0; i < FFT_SIZE; ++i) {
            if (i < BUFSIZE) fft_in[i] = (float)mic_buf[i] / 32768.0f;
            else fft_in[i] = 0.0f;
        }
        compute_magnitude_spectrum(fft_in, FFT_SIZE, mag, mag_len);
        compute_log_band_features(mag, mag_len, feat, NUM_BANDS, SAMPLE_RATE, FFT_SIZE);
        for (int i = 0; i < NUM_BANDS; ++i) owner_feat[i] += feat[i];
    }
    for (int i = 0; i < NUM_BANDS; ++i) owner_feat[i] /= (float)ENROLL_BLOCKS;
    printf("Enrollment abgeschlossen. Besitzer-Profil gespeichert.\n\n");

    /* runtime state */
    float echo_power_est = 0.0f;
    float out_fade = 1.0f; /* 1.0 = full, 0.0 = muted */
    int ui_tick = 0;

    printf("Megaphone mit dynamischer Optimierung läuft. Ctrl-C zum Beenden.\n");

    while (!stop_flag) {
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        /* select reference block with delay compensation */
        int ref_index = (ref_ring_pos + 1) % ref_ring_len;
        int16_t *ref_block = ref_ring[ref_index];

        /* compute far/near energies for double-talk detection */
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

        /* compute spectral feature for current block */
        for (int i = 0; i < FFT_SIZE; ++i) {
            if (i < BUFSIZE) fft_in[i] = (float)mic_buf[i] / 32768.0f;
            else fft_in[i] = 0.0f;
        }
        compute_magnitude_spectrum(fft_in, FFT_SIZE, mag, mag_len);
        compute_log_band_features(mag, mag_len, feat, NUM_BANDS, SAMPLE_RATE, FFT_SIZE);

        /* similarity to owner profile */
        float sim = cosine_similarity(feat, owner_feat, NUM_BANDS);

        /* dynamic optimization: choose mu and nlp based on sim and double-talk */
        float mu = double_talk ? MU_MIN : MU_MAX;
        /* if similarity low, reduce adaptation aggressively */
        if (sim < SIMILARITY_THRESHOLD) mu *= 0.5f;
        if (mu < MU_MIN) mu = MU_MIN;

        float nlp_supp = NLP_SUPPRESSION_MAX * (1.0f - sim); /* more suppression when less similar */
        if (nlp_supp < 0.0f) nlp_supp = 0.0f;
        if (nlp_supp > NLP_SUPPRESSION_MAX) nlp_supp = NLP_SUPPRESSION_MAX;

        /* per-sample AEC + NLP */
        for (int n = 0; n < BUFSIZE; ++n) {
            float far = (float)ref_block[n] / 32768.0f;
            nlms_aec_push_far(aec, far);
            float y_hat = nlms_aec_estimate(aec);
            float near = (float)mic_buf[n] / 32768.0f;
            float e = near - y_hat;
            if (far_energy > FAR_ENERGY_THRESH && sim > 0.2f) {
                nlms_aec_update(aec, e, mu);
            }
            /* update echo power estimate */
            float y2 = y_hat * y_hat;
            echo_power_est = NLP_ALPHA * echo_power_est + (1.0f - NLP_ALPHA) * y2;
            float near_power = e * e + NOISE_FLOOR;
            float ratio = echo_power_est / near_power;
            float gain = 1.0f / (1.0f + nlp_supp * ratio);
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;
            float out = e * gain;
            /* apply owner fade: if sim low, fade out gradually */
            if (sim < SIMILARITY_THRESHOLD) {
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

        /* write to playback */
        if (pa_simple_write(s_out, play_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_write() failed: %s\n", pa_strerror(error));
            break;
        }

        /* push current played block into ref ring */
        memcpy(ref_ring[ref_ring_pos], play_buf, bytes);
        ref_ring_pos = (ref_ring_pos + 1) % ref_ring_len;

        /* UI */
        if (++ui_tick % 20 == 0) {
            double rms_out = compute_rms_int16(play_buf, BUFSIZE);
            printf("\rSIM: %.3f  FAR_E: %.6f  NEAR_E: %.6f  OUT_FADE: %.2f  RMS_out: %.4f   ",
                   sim, far_energy, near_energy, out_fade, rms_out);
            fflush(stdout);
        }
    }

    /* drain and cleanup */
    if (s_out) pa_simple_drain(s_out, &error);
cleanup:
    nlms_aec_destroy(aec);
    free(mic_buf); free(play_buf);
    for (int i = 0; i < ref_ring_len; ++i) free(ref_ring[i]);
    free(ref_ring);
    if (s_in) pa_simple_free(s_in);
    if (s_out) pa_simple_free(s_out);

    printf("\nStopped.\n");
    return 0;
}


