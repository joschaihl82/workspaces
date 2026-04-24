#include <stdio.h>
#include <string.h>
#include <math.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>

// --- Configuration ---
#define SAMPLE_RATE     44100
#define CHANNELS        1           // Mono is required for robust AEC
#define BUFSIZE         512         // ~11ms latency
#define TAIL_LENGTH     2048        // Echo tail length (~46ms)

// Filter Settings
#define NOTCH_FREQ      6000.0      // Frequency to kill (Hz)
#define NOTCH_WIDTH     0.5         // Bandwidth

// Gate & AGC Settings
#define GATE_THRESH     0.015       // Silence threshold
#define GATE_ATTACK     0.15        // Fade in/out speed
#define HOLD_TIME_SEC   0.05         // Time to wait before cutting audio
#define TARGET_RMS      0.15        // Target loudness
#define MAX_GAIN        5.0
#define GAIN_SMOOTH     0.05

// --- Structures ---
typedef struct {
    double b0, b1, b2, a1, a2;
    double x1, x2, y1, y2;
} NotchFilter;

// --- Helper Functions ---

void init_notch(NotchFilter* f, double freq, double q) {
    double omega = 2.0 * M_PI * freq / SAMPLE_RATE;
    double alpha = sin(omega) / (2.0 * q);
    double cs = cos(omega);
    double a0 = 1.0 + alpha;

    f->b0 = 1.0 / a0;
    f->b1 = (-2.0 * cs) / a0;
    f->b2 = 1.0 / a0;
    f->a1 = (-2.0 * cs) / a0;
    f->a2 = (1.0 - alpha) / a0;
    f->x1 = f->x2 = f->y1 = f->y2 = 0;
}

int16_t process_notch(NotchFilter* f, int16_t input) {
    double x0 = (double)input;
    double y0 = f->b0*x0 + f->b1*f->x1 + f->b2*f->x2 - f->a1*f->y1 - f->a2*f->y2;
    f->x2 = f->x1; f->x1 = x0;
    f->y2 = f->y1; f->y1 = y0;
    return (int16_t)y0;
}

// --- Main Program ---

int main() {
    // 1. Setup PulseAudio (Mono)
    static const pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = SAMPLE_RATE,
        .channels = CHANNELS
    };
    pa_simple *s_in, *s_out;
    int error;

    s_in = pa_simple_new(NULL, "Megaphone", PA_STREAM_RECORD, NULL, "mic", &ss, NULL, NULL, &error);
    s_out = pa_simple_new(NULL, "Megaphone", PA_STREAM_PLAYBACK, NULL, "spk", &ss, NULL, NULL, &error);

    if (!s_in || !s_out) {
        fprintf(stderr, "Audio Error: %s\n", pa_strerror(error));
        return 1;
    }

    // 2. Setup Speex AEC & Preprocessor
    SpeexEchoState *echo_state = speex_echo_state_init(BUFSIZE, TAIL_LENGTH);
    SpeexPreprocessState *preprocess = speex_preprocess_state_init(BUFSIZE, SAMPLE_RATE);

    // *** FIX IS HERE ***
    // The function name is speex_preprocess_ctl (not state_ctl)
    speex_preprocess_ctl(preprocess, SPEEX_PREPROCESS_SET_ECHO_STATE, echo_state);

    // 3. Setup Notch Filter
    NotchFilter notch;
    init_notch(&notch, NOTCH_FREQ, NOTCH_WIDTH);

    // 4. Buffers & State
    int16_t mic_buf[BUFSIZE];       // Raw Input
    int16_t out_buf[BUFSIZE];       // Processed Output
    int16_t ref_buf[BUFSIZE];       // Reference (Last Output)

    memset(ref_buf, 0, sizeof(ref_buf)); // Clear reference initially

    float current_gain = 1.0f;
    float gate_val = 0.0f;          // 0.0 = Muted, 1.0 = Open
    double silence_timer = 0.0;
    double chunk_time = (double)BUFSIZE / SAMPLE_RATE;

    printf("\033[2J\033[H"); // Clear Terminal
    printf("=== ULTIMATE MEGAPHONE ACTIVE ===\n");
    printf(" [AEC] + [Notch @ %.0fHz] + [AGC] + [Gate 2s]\n\n", NOTCH_FREQ);

    // --- Audio Loop ---
    while (1) {
        // A. Capture Audio
        if (pa_simple_read(s_in, mic_buf, sizeof(mic_buf), &error) < 0) break;

        // B. Apply Acoustic Echo Cancellation (Capture, Reference, Output)
        speex_echo_cancellation(echo_state, mic_buf, ref_buf, out_buf);
        speex_preprocess_run(preprocess, out_buf);

        // C. Analyze Volume (RMS)
        double sum_sq = 0;
        for (int i = 0; i < BUFSIZE; i++) {
            double s = out_buf[i] / 32768.0;
            sum_sq += s * s;
        }
        double rms = sqrt(sum_sq / BUFSIZE);

        // D. Gate Logic (Timer)
        if (rms > GATE_THRESH) {
            silence_timer = 0.0; // Reset timer on sound
            gate_val += (1.0f - gate_val) * GATE_ATTACK;
        } else {
            silence_timer += chunk_time;
            if (silence_timer >= HOLD_TIME_SEC) {
                gate_val += (0.0f - gate_val) * GATE_ATTACK; // Fade out
            }
        }

        // E. Auto-Gain Logic
        if (gate_val > 0.1 && rms > 0.001) {
            float target = TARGET_RMS / (rms + 0.0001);
            current_gain += (target - current_gain) * GAIN_SMOOTH;
            if (current_gain > MAX_GAIN) current_gain = MAX_GAIN;
        }

        // F. Apply Processing (Notch -> Gain -> Gate)
        for (int i = 0; i < BUFSIZE; i++) {
            // 1. Notch Filter
            int16_t sample = process_notch(&notch, out_buf[i]);

            // 2. Apply Gain & Gate
            float final = sample * current_gain * gate_val;

            // 3. Hard Limiter
            if (final > 32767) final = 32767;
            if (final < -32768) final = -32768;

            out_buf[i] = (int16_t)final;
        }

        // G. Play Audio
        if (pa_simple_write(s_out, out_buf, sizeof(out_buf), &error) < 0) break;

        // H. Update Reference for AEC (Crucial!)
        memcpy(ref_buf, out_buf, sizeof(out_buf));

        // I. Visual UI
        static int ui_tick = 0;
        if (ui_tick++ % 20 == 0) {
            printf("\rSTATUS: [%s]  TIMER: %3.1fs  GAIN: x%.1f  RMS: %.3f   ",
                (gate_val > 0.1) ? "\033[32m LIVE \033[0m" : "\033[31mMUTED \033[0m",
                (silence_timer > HOLD_TIME_SEC) ? 0.0 : HOLD_TIME_SEC - silence_timer,
                current_gain, rms);
            fflush(stdout);
        }
    }

    // Cleanup
    pa_simple_free(s_in);
    pa_simple_free(s_out);
    speex_echo_state_destroy(echo_state);
    speex_preprocess_state_destroy(preprocess);

    return 0;
}
