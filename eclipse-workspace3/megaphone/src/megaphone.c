#include <stdio.h>
#include <math.h>
#include <pulse/simple.h>
#include <pulse/error.h>

#define BUFSIZE 512
#define SAMPLING_RATE 44100
#define TARGET_FREQ 6000.0
#define BANDWIDTH 0.5

// AGC & Gate Constants
#define TARGET_RMS 0.15
#define GAIN_SPEED 0.05
#define MAX_GAIN 5.0
#define GATE_THRESHOLD 0.015
#define GATE_FADE_SPEED 0.15
#define HOLD_TIME_SEC 2.0

typedef struct {
    double b0, b1, b2, a1, a2;
    double x1, x2, y1, y2;
} NotchFilter;

void init_notch(NotchFilter* f, double freq, double q) {
    double omega = 2.0 * M_PI * freq / SAMPLING_RATE;
    double alpha = sin(omega) / (2.0 * q);
    double cs = cos(omega);
    double a0 = 1.0 + alpha;
    f->b0 = 1.0/a0; f->b1 = (-2.0*cs)/a0; f->b2 = 1.0/a0;
    f->a1 = (-2.0*cs)/a0; f->a2 = (1.0-alpha)/a0;
    f->x1 = f->x2 = f->y1 = f->y2 = 0;
}

int16_t apply_filter(NotchFilter* f, int16_t input) {
    double x0 = (double)input;
    double y0 = f->b0*x0 + f->b1*f->x1 + f->b2*f->x2 - f->a1*f->y1 - f->a2*f->y2;
    f->x2 = f->x1; f->x1 = x0;
    f->y2 = f->y1; f->y1 = y0;
    return (int16_t)y0;
}

int main() {
    static const pa_sample_spec ss = { .format = PA_SAMPLE_S16LE, .rate = SAMPLING_RATE, .channels = 2 };
    pa_simple *s_in, *s_out;
    int error;

    s_in = pa_simple_new(NULL, "Megaphone", PA_STREAM_RECORD, NULL, "re", &ss, NULL, NULL, &error);
    s_out = pa_simple_new(NULL, "Megaphone", PA_STREAM_PLAYBACK, NULL, "pb", &ss, NULL, NULL, &error);

    NotchFilter filterL, filterR;
    init_notch(&filterL, TARGET_FREQ, BANDWIDTH);
    init_notch(&filterR, TARGET_FREQ, BANDWIDTH);

    int16_t buffer[BUFSIZE];
    float current_gain = 1.0f;
    float gate_multiplier = 0.0f;
    double silence_timer = 0.0;
    double buffer_duration = (double)BUFSIZE / (SAMPLING_RATE * 2);

    printf("\033[2J\033[H"); // Clear screen
    printf("Megaphone Pro: Filter + AGC + 2s Auto-Shutoff\n");
    printf("----------------------------------------------\n");

    while (1) {
        if (pa_simple_read(s_in, buffer, sizeof(buffer), &error) < 0) break;

        double sum_sq = 0;
        for (int i = 0; i < BUFSIZE; i++) {
            double s = buffer[i] / 32768.0;
            sum_sq += s * s;
        }
        double rms = sqrt(sum_sq / BUFSIZE);

        // Timer and Gate Logic
        if (rms > GATE_THRESHOLD) {
            silence_timer = 0.0;
            gate_multiplier += (1.0f - gate_multiplier) * GATE_FADE_SPEED;
        } else {
            silence_timer += buffer_duration;
            if (silence_timer >= HOLD_TIME_SEC) {
                gate_multiplier += (0.0f - gate_multiplier) * GATE_FADE_SPEED;
            }
        }

        // Visual Indicator (Updates every ~50ms to avoid terminal flicker)
        static int frame_count = 0;
        if (frame_count++ % 10 == 0) {
            printf("\rStatus: [%s] | Timer: %.1fs | Vol: %3.0f%% ",
                (gate_multiplier > 0.1) ? "\033[32m  ON  \033[0m" : "\033[31m MUTED \033[0m",
                (silence_timer > HOLD_TIME_SEC) ? 0.0 : (HOLD_TIME_SEC - silence_timer),
                current_gain * 100);
            fflush(stdout);
        }

        // Signal Processing
        for (int i = 0; i < BUFSIZE; i += 2) {
            int16_t fl = apply_filter(&filterL, buffer[i]);
            int16_t fr = apply_filter(&filterR, buffer[i+1]);

            float finalL = fl * current_gain * gate_multiplier;
            float finalR = fr * current_gain * gate_multiplier;

            if (finalL > 32767) finalL = 32767; else if (finalL < -32768) finalL = -32768;
            if (finalR > 32767) finalR = 32767; else if (finalR < -32768) finalR = -32768;

            buffer[i] = (int16_t)finalL;
            buffer[i+1] = (int16_t)finalR;
        }

        if (pa_simple_write(s_out, buffer, sizeof(buffer), &error) < 0) break;
    }
    return 0;
}
