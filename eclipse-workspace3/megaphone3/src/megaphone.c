/*
 * megaphone_aec_improved.c
 *
 * Verbesserte PulseAudio Megaphone mit Speex AEC + Preprocessor,
 * Notch, AGC und Gate. Fokus: stabilere Echo-Cancellation.
 *
 * Mono, 16-bit PCM, 44100 Hz, BUFSIZE frames per block.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall megaphone_aec_improved.c -o megaphone_aec_improved \
 *     $(pkg-config --cflags --libs libpulse-simple) -lspeexdsp -lspeex
 *
 * Hinweise:
 * - Mono ist erforderlich für Speex AEC in diesem Beispiel.
 * - Für beste Ergebnisse: moderate Lautstärke, Abstand/Orientierung Mikrofon->Lautsprecher.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Configuration --- */
#define SAMPLE_RATE     44100
#define CHANNELS        1           /* Mono required for Speex AEC */
#define BUFSIZE         512         /* frames per block (~11.6 ms) */
#define TAIL_LENGTH     8192        /* echo tail length in samples (increased) */

/* Filter Settings */
#define NOTCH_FREQ      6000.0      /* Frequency to kill (Hz) */
#define NOTCH_Q         0.5         /* Bandwidth (Q) */

/* Gate & AGC Settings */
#define GATE_THRESH     0.015       /* Silence threshold (RMS) */
#define GATE_ATTACK     0.15        /* Fade in/out speed */
#define HOLD_TIME_SEC   0.05        /* Time to wait before cutting audio */
#define TARGET_RMS      0.15        /* Target loudness for AGC */
#define MAX_GAIN        5.0
#define GAIN_SMOOTH     0.05

/* --- Notch filter structure --- */
typedef struct {
    double b0, b1, b2, a1, a2;
    double x1, x2, y1, y2;
} NotchFilter;

/* Initialize a second-order notch (band-stop) using biquad design */
static void init_notch(NotchFilter* f, double freq, double q, double fs) {
    double omega = 2.0 * M_PI * freq / fs;
    double alpha = sin(omega) / (2.0 * q);
    double cs = cos(omega);
    double a0 = 1.0 + alpha;

    /* Band-stop (notch) coefficients (RBJ cookbook) */
    f->b0 = (1.0) / a0;
    f->b1 = (-2.0 * cs) / a0;
    f->b2 = (1.0) / a0;
    f->a1 = (-2.0 * cs) / a0;
    f->a2 = (1.0 - alpha) / a0;

    f->x1 = f->x2 = f->y1 = f->y2 = 0.0;
}

/* Process one sample through the notch filter */
static int16_t process_notch(NotchFilter* f, int16_t input) {
    double x0 = (double)input;
    double y0 = f->b0 * x0 + f->b1 * f->x1 + f->b2 * f->x2
                - f->a1 * f->y1 - f->a2 * f->y2;
    f->x2 = f->x1; f->x1 = x0;
    f->y2 = f->y1; f->y1 = y0;

    /* Clamp to int16 range */
    if (y0 > 32767.0) y0 = 32767.0;
    if (y0 < -32768.0) y0 = -32768.0;
    return (int16_t)lrint(y0);
}

/* --- Signal handling --- */
static volatile sig_atomic_t stop_flag = 0;
static void handle_sigint(int sig) {
    (void)sig;
    stop_flag = 1;
}

/* --- Utility: compute RMS safely --- */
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
    static const pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = SAMPLE_RATE,
        .channels = CHANNELS
    };

    pa_simple *s_in = NULL, *s_out = NULL;
    int error = 0;

    /* Install SIGINT handler */
    struct sigaction sa;
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        perror("sigaction");
        return 1;
    }

    /* Open PulseAudio streams */
    s_in = pa_simple_new(NULL, "Megaphone-AEC", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    if (!s_in) {
        fprintf(stderr, "pa_simple_new (record) failed: %s\n", pa_strerror(error));
        return 1;
    }
    s_out = pa_simple_new(NULL, "Megaphone-AEC", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);
    if (!s_out) {
        fprintf(stderr, "pa_simple_new (playback) failed: %s\n", pa_strerror(error));
        pa_simple_free(s_in);
        return 1;
    }

    /* Initialize Speex AEC and preprocess */
    SpeexEchoState *echo_state = speex_echo_state_init(BUFSIZE, TAIL_LENGTH);
    if (!echo_state) {
        fprintf(stderr, "Failed to init Speex echo state\n");
        pa_simple_free(s_in); pa_simple_free(s_out);
        return 1;
    }
    /* Tell Speex the sampling rate (important) */
    speex_echo_ctl(echo_state, SPEEX_ECHO_SET_SAMPLING_RATE, & (int){ SAMPLE_RATE });

    SpeexPreprocessState *preprocess = speex_preprocess_state_init(BUFSIZE, SAMPLE_RATE);
    if (!preprocess) {
        fprintf(stderr, "Failed to init Speex preprocess state\n");
        speex_echo_state_destroy(echo_state);
        pa_simple_free(s_in); pa_simple_free(s_out);
        return 1;
    }

    /* Link preprocess with echo state */
    speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_ECHO_STATE, echo_state);

    /* Configure preprocess: denoise on, VAD on, AGC off (we use custom AGC) */
    {
        int denoise = 1;
        speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_DENOISE, &denoise);
        int vad = 1;
        speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_VAD, &vad);
        int agc = 0;
        speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_AGC, &agc);
        int noise_suppress = -30; /* dB, tune if needed */
        speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &noise_suppress);
    }

    /* Notch filter */
    NotchFilter notch;
    init_notch(&notch, NOTCH_FREQ, NOTCH_Q, (double)SAMPLE_RATE);

    /* Buffers */
    const size_t bytes = BUFSIZE * sizeof(int16_t);
    int16_t *mic_buf = (int16_t*)malloc(bytes);
    int16_t *aec_out = (int16_t*)malloc(bytes);   /* output of AEC / preprocess */
    int16_t *play_buf = (int16_t*)malloc(bytes);  /* buffer to send to PA (after processing) */
    int16_t *ref_buf = (int16_t*)malloc(bytes);   /* reference: what was actually played previously */

    if (!mic_buf || !aec_out || !play_buf || !ref_buf) {
        fprintf(stderr, "Allocation failed\n");
        free(mic_buf); free(aec_out); free(play_buf); free(ref_buf);
        speex_preprocess_state_destroy(preprocess);
        speex_echo_state_destroy(echo_state);
        pa_simple_free(s_in); pa_simple_free(s_out);
        return 1;
    }
    memset(ref_buf, 0, bytes);

    /* AGC / Gate state */
    float current_gain = 1.0f;
    float gate_val = 0.0f;          /* 0.0 = muted, 1.0 = open */
    double silence_timer = 0.0;
    double chunk_time = (double)BUFSIZE / (double)SAMPLE_RATE;

    printf("\033[2J\033[H");
    printf("=== Megaphone AEC Improved ===\n");
    printf(" [Speex AEC] [Notch @ %.0fHz] [AGC] [Gate]\n\n", NOTCH_FREQ);
    printf("Press Ctrl+C to stop.\n\n");

    int ui_tick = 0;
    double last_gain = current_gain;

    while (!stop_flag) {
        /* A. Read microphone input */
        if (pa_simple_read(s_in, mic_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_read() failed: %s\n", pa_strerror(error));
            break;
        }

        /* B. AEC: mic_buf (capture), ref_buf (what was played previously), aec_out (cleaned) */
        speex_echo_cancellation(echo_state, mic_buf, ref_buf, aec_out);

        /* C. Preprocess (denoise, VAD) in-place on aec_out */
        speex_preprocess_run(preprocess, aec_out);

        /* D. Compute RMS */
        double rms = compute_rms_int16(aec_out, BUFSIZE);

        /* E. Gate logic */
        if (rms > GATE_THRESH) {
            silence_timer = 0.0;
            gate_val += (1.0f - gate_val) * GATE_ATTACK;
        } else {
            silence_timer += chunk_time;
            if (silence_timer >= HOLD_TIME_SEC) {
                gate_val += (0.0f - gate_val) * GATE_ATTACK;
            }
        }

        /* F. Simple AGC */
        if (gate_val > 0.1f && rms > 1e-6) {
            float target = (float)(TARGET_RMS / (rms + 1e-9));
            current_gain += (target - current_gain) * GAIN_SMOOTH;
            if (current_gain > MAX_GAIN) current_gain = MAX_GAIN;
            if (current_gain < 0.01f) current_gain = 0.01f;
        }

        /* If gain jumped too much, reset AEC to avoid divergence */
        if (fabs(current_gain - last_gain) > 2.0f) {
            speex_echo_state_reset(echo_state);
            /* also reset preprocess internal state if desired */
            /* speex_preprocess_state_reset(preprocess); -- not always available */
        }
        last_gain = current_gain;

        /* G. Per-sample processing: notch -> gain -> gate -> limiter
         * We produce play_buf which is written to PA and then copied to ref_buf
         * for the next AEC call (one-frame delay). */
        for (int i = 0; i < BUFSIZE; ++i) {
            int16_t s_notch = process_notch(&notch, aec_out[i]);
            float scaled = (float)s_notch * current_gain * gate_val;
            if (scaled > 32767.0f) scaled = 32767.0f;
            if (scaled < -32768.0f) scaled = -32768.0f;
            play_buf[i] = (int16_t)lrintf(scaled);
        }

        /* H. Playback */
        if (pa_simple_write(s_out, play_buf, bytes, &error) < 0) {
            fprintf(stderr, "pa_simple_write() failed: %s\n", pa_strerror(error));
            break;
        }

        /* I. Update reference buffer for next AEC iteration:
         * Use the exact samples we wrote to the sink (play_buf). */
        memcpy(ref_buf, play_buf, bytes);

        /* J. UI */
        if (++ui_tick % 20 == 0) {
            printf("\rSTATUS: [%s]  HOLD: %4.2fs  GAIN: x%.2f  RMS: %.3f   ",
                   (gate_val > 0.1f) ? "LIVE " : "MUTED",
                   (silence_timer > HOLD_TIME_SEC) ? 0.0 : (HOLD_TIME_SEC - silence_timer),
                   current_gain, rms);
            fflush(stdout);
        }
    }

    /* Drain playback */
    if (s_out) {
        if (pa_simple_drain(s_out, &error) < 0) {
            fprintf(stderr, "pa_simple_drain() failed: %s\n", pa_strerror(error));
        }
    }

    /* Cleanup */
    free(mic_buf);
    free(aec_out);
    free(play_buf);
    free(ref_buf);
    speex_preprocess_state_destroy(preprocess);
    speex_echo_state_destroy(echo_state);
    if (s_in) pa_simple_free(s_in);
    if (s_out) pa_simple_free(s_out);

    printf("\n\nStopped.\n");
    return 0;
}
