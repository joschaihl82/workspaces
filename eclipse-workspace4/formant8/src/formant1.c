#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>
#include <alsa/asoundlib.h>

#define SR 32000
#define PI 3.141592653589793
#define PITCH_BASE 105.0
#define PRE_EMPH 0.96
#define TARGET_RMS 0.12
#define SPEED_FACTOR 1.7

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];

void bq_init(BQ *b, double freq, double bw) {
    b->f = freq; b->bw = bw;
    b->r = exp(-PI * bw / SR);
    b->theta = 2.0 * PI * freq / SR;
    b->s1 = b->s2 = 0.0;
}

double bq_process(BQ *b, double in) {
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1; b->s1 = out;
    return out * (1.0 - b->r);
}

double glottal_next(double *phase, double f0) {
    *phase += f0 / SR;
    if (*phase >= 1.0) *phase -= 1.0;
    double p = *phase;
    double wave = (p < 0.3) ? sin(PI * (p / 0.3)) : -0.1 * sin(PI * (p - 0.3) / 0.7);
    return wave + ((rand() % 100) / 10000.0);
}

double noise_shaped() {
    return ((rand() / (double)RAND_MAX) * 2.0 - 1.0);
}

void normalize_rms(int16_t *buf, int n, double target) {
    double sum = 0;
    for (int i = 0; i < n; i++) { double v = buf[i] / 32768.0; sum += v * v; }
    double rms = sqrt(sum / n);
    if (rms < 1e-6) return;
    double scale = target / rms;
    for (int i = 0; i < n; i++) {
        double v = buf[i] * scale;
        if (v > 32767) v = 32767; if (v < -32768) v = -32768;
        buf[i] = (int16_t)v;
    }
}

SyllEntry syll_table[] = {
    {"ge",  {300,1600,2400,1,2,0.5}, {500,1500,2500,1,0,1.0}, {0}, 0},
    {"be",  {300,900,2200,1,2,0.5},  {350,2100,2900,1,0,0.9}, {0}, 0},
    {"ver", {400,3000,5000,0,1,0.4}, {500,1500,2500,1,0,0.9}, {250,1200,2400,1,0,0.7}, 0},
    {"ung", {0}, {350,600,2700,1,0,0.9}, {250,1500,2600,1,3,0.8}, 1},
    {"ich", {300,2200,3000,1,0,0.9}, {3000,5000,7500,0,1,0.5}, {0}, 1},
    {"ach", {750,1200,2600,1,0,1.2}, {1500,2500,4500,0,1,0.4}, {0}, 1},
    {"au",  {750,1200,2600,1,0,1.2}, {350,600,2700,1,0,0.9},  {0}, 1},
    {"ei",  {750,1200,2600,1,0,1.2}, {300,2200,3000,1,0,0.9}, {0}, 1},
    {"der", {300,1600,2600,1,2,0.5}, {500,1500,2500,1,0,1.0}, {250,1200,2400,1,0,0.7}, 0}
};

void init_map() {
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){550, 1550, 2550, 1, 0, 0.7};
    map_ph['A'] = (Ph){780, 1250, 2650, 1, 0, 1.2};
    map_ph['E'] = (Ph){520, 1750, 2550, 1, 0, 1.0};
    map_ph['I'] = (Ph){320, 2250, 3050, 1, 0, 0.9};
    map_ph['O'] = (Ph){420, 850, 2650, 1, 0, 1.0};
    map_ph['U'] = (Ph){370, 650, 2750, 1, 0, 0.9};
    map_ph['['] = (Ph){620, 1650, 2450, 1, 0, 1.0};
    map_ph['\\'] = (Ph){470, 1450, 2350, 1, 0, 0.9};
    map_ph[']'] = (Ph){320, 1550, 2250, 1, 0, 0.8};
    map_ph['S'] = (Ph){4500, 6500, 8500, 0, 1, 0.6};
    map_ph['F'] = (Ph){3500, 4500, 6500, 0, 1, 0.5};
    map_ph['R'] = (Ph){250, 1250, 2450, 1, 0, 0.7};
    map_ph['M'] = (Ph){280, 650, 2450, 1, 3, 0.7};
    map_ph['N'] = (Ph){280, 1550, 2650, 1, 3, 0.7};
    map_ph['L'] = (Ph){380, 1150, 2650, 1, 0, 0.8};
    map_ph['T'] = (Ph){3500, 5500, 7500, 0, 2, 1.0};
    map_ph['D'] = (Ph){350, 1650, 2650, 1, 2, 0.6};
}

void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    int samples = (int)((dur / SPEED_FACTOR) * SR);
    int16_t *buf = malloc(samples * sizeof(int16_t));
    double phase = 0, prev_in = 0;

    for (int i = 0; i < samples; i++) {
        double t = (double)i / samples;
        double jitter = 1.0 + ((rand() % 100) / 5000.0 - 0.01);
        double pitch = PITCH_BASE * jitter;

        if (mode == 1 && t_sent > 0.6) pitch *= (1.0 + (t_sent - 0.6) * 0.5);
        else if (mode == 0) pitch *= (1.0 - t_sent * 0.1);

        double f1 = (p1.f1 * (1.0 - t) + p2.f1 * t) * jitter;
        double f2 = (p1.f2 * (1.0 - t) + p2.f2 * t) * jitter;
        double f3 = (p1.f3 * (1.0 - t) + p2.f3 * t) * jitter;
        double g = p1.gain * (1.0 - t) + p2.gain * t;

        BQ b1, b2, b3;
        bq_init(&b1, f1, 100); bq_init(&b2, f2, 150); bq_init(&b3, f3, 200);

        double src = p1.voiced ? glottal_next(&phase, pitch) : noise_shaped() * 0.5;
        if (p1.f1 == 250) src *= (0.7 + 0.3 * sin(2 * PI * 25.0 * i / SR));

        double in_pe = src - PRE_EMPH * prev_in; prev_in = src;
        double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe)*0.8 + bq_process(&b3, in_pe)*0.6;

        double env = (t < 0.12) ? t / 0.12 : (t > 0.85 ? (1.0 - t) / 0.15 : 1.0);
        if (p1.type == 2) { if (t < 0.1) y *= (t/0.1); else if (t > 0.3) env *= 0.2; }

        buf[i] = (int16_t)(y * env * g * 18000);
    }
    normalize_rms(buf, samples, TARGET_RMS);
    snd_pcm_writei(h, buf, samples);
    free(buf);
}

int main() {
    snd_pcm_t *h;
    snd_pcm_open(&h, "default", SND_PCM_STREAM_PLAYBACK, 0);
    snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, SR, 1, 500000);
    init_map(); srand(time(NULL));
    char text[1024]; printf("> "); fgets(text, 1024, stdin);
    char *word = strtok(text, " ");
    while (word) {
        int len = strlen(word), mode = 0;
        if (word[len-1] == '?') mode = 1;
        for (int i = 0; i < len; i++) {
            int found = 0;
            for (int s = 0; s < sizeof(syll_table)/sizeof(SyllEntry); s++) {
                int sl = strlen(syll_table[s].str);
                if (strncasecmp(&word[i], syll_table[s].str, sl) == 0) {
                    play_ph(h, syll_table[s].onset, syll_table[s].nucleus, 0.13, mode, (float)i/len);
                    play_ph(h, syll_table[s].nucleus, syll_table[s].coda, 0.16, mode, (float)i/len);
                    i += sl - 1; found = 1; break;
                }
            }
            if (!found) {
                char c = toupper(word[i]);
                if (c >= 'A' && c <= 'Z' || c == '[' || c == '\\' || c == ']')
                    play_ph(h, map_ph[c], map_ph[c], 0.13, mode, (float)i/len);
            }
        }
        int16_t p[2400] = {0}; snd_pcm_writei(h, p, 2400);
        word = strtok(NULL, " ");
    }
    snd_pcm_drain(h); snd_pcm_close(h);
    return 0;
}
