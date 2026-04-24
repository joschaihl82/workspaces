// tts.c
// Einfacher deutscher Formant-basierter TTS-Prototyp (komplettierte Version)
// Kompiliere mit: gcc -o tts tts.c -lasound -lm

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
#define PRE_EMPH 0.98
#define TARGET_RMS 0.15
#define SPEED_FACTOR 1.7

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];

void bq_init(BQ *b, double freq, double bw) {
    b->f = freq; b->bw = bw;
    if (freq <= 0.0) {
        b->r = 0.0;
        b->theta = 0.0;
    } else {
        b->r = exp(-PI * bw / SR);
        b->theta = 2.0 * PI * freq / SR;
    }
    b->s1 = b->s2 = 0.0;
}

double bq_process(BQ *b, double in) {
    if (b->r == 0.0) return 0.0;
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
    double wave;
    if (p < 0.25) wave = 1.2 * sin(PI * (p / 0.25));
    else wave = -0.2 * sin(PI * (p - 0.25) / 0.75);
    // small jitter to avoid perfectly periodic tone
    wave += ((rand() % 100) / 8000.0);
    return wave;
}

double noise_shaped() {
    static double last_n = 0;
    double n = ((rand() / (double)RAND_MAX) * 2.0 - 1.0);
    double out = n - 0.5 * last_n;
    last_n = n;
    return out;
}

void normalize_rms(int16_t *buf, int n, double target) {
    if (n <= 0) return;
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

/*
 * Erweiterte deutsche Silbentabelle (plausible Formantenwerte)
 * Onset, Nucleus, Coda jeweils: f1,f2,f3,voiced,type,gain
 * type: 0=vokal,1=frikativ,2=plosiv/stop,3=nasal/approximant
 */
SyllEntry syll_table[] = {
    {"ge",  {300,1600,2400,1,0,0.6}, {500,1500,2500,1,0,1.0}, {300,900,2200,1,2,0.5}, 0},
    {"be",  {300,900,2200,1,2,0.6},  {350,2100,2900,1,0,0.9}, {200,700,2000,1,2,0.45}, 0},
    {"ver", {450,3200,5500,0,1,0.5}, {500,1500,2500,1,0,0.9}, {250,1200,2400,1,0,0.7}, 0},
    {"ung", {220,700,1600,1,3,0.6},  {350,600,2700,1,0,0.9}, {280,1550,2650,1,3,0.8}, 1},
    {"ich", {320,2250,3050,1,0,1.0}, {3200,5500,8000,0,1,0.6}, {200,800,2000,1,0,0.4}, 1},
    {"ach", {800,1250,2650,1,0,1.3}, {1600,2600,4800,0,1,0.5}, {300,900,2200,1,0,0.5}, 1},
    {"au",  {780,1250,2650,1,0,1.3}, {380,650,2750,1,0,1.0},  {250,1200,2400,1,0,0.5}, 1},
    {"ei",  {780,1250,2650,1,0,1.3}, {320,2250,3050,1,0,1.0}, {200,800,2000,1,0,0.5}, 1},
    {"der", {300,1600,2600,1,0,0.6}, {520,1550,2550,1,0,1.1}, {250,1250,2450,1,0,0.8}, 0},
    {"die", {300,1600,2600,1,0,0.6}, {300,2200,3000,1,0,1.0}, {200,800,2000,1,0,0.5}, 0},
    {"das", {300,1600,2600,1,0,0.6}, {750,1200,2600,1,0,1.0}, {4000,6000,8000,0,1,0.25}, 1},
    {"ist", {250,1400,2400,1,0,0.6}, {300,2200,3000,1,0,0.9}, {3000,5000,7000,0,1,0.6}, 0},
    {"und", {220,1200,2200,1,0,0.6}, {400,1500,2600,1,0,0.9}, {300,900,2200,1,2,0.5}, 0},
    {"nicht",{300,1600,2600,1,0,0.6}, {3200,5200,7800,0,1,0.6}, {250,1200,2400,1,0,0.6}, 1},
    {"ein", {400,1200,2600,1,0,1.0}, {350,600,2700,1,0,0.9}, {0}, 0},
    {"zu",  {300,1200,2400,1,0,0.8}, {350,600,2700,1,0,0.9}, {0}, 0},
    {"mit", {250,1200,2400,1,0,0.6}, {300,2200,3000,1,0,0.9}, {3000,5000,7000,0,1,0.5}, 0},
    {"auf", {300,1600,2600,1,0,0.7}, {750,1200,2600,1,0,1.0}, {0}, 0},
    {"für", {300,1600,2600,1,0,0.7}, {500,1500,2500,1,0,0.9}, {0}, 0}
};

void init_map() {
    // Default neutral vowel-like phoneme
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){550, 1550, 2550, 1, 0, 0.8};

    // Vokale (groß)
    map_ph['A'] = (Ph){820, 1280, 2700, 1, 0, 1.4}; // a
    map_ph['E'] = (Ph){540, 1800, 2600, 1, 0, 1.2}; // e
    map_ph['I'] = (Ph){340, 2300, 3100, 1, 0, 1.1}; // i
    map_ph['O'] = (Ph){440, 880, 2700, 1, 0, 1.1};  // o
    map_ph['U'] = (Ph){390, 680, 2800, 1, 0, 1.0};  // u

    // Umlaute (Platzhalter-Zeichen [, \, ])
    map_ph['['] = (Ph){650, 1700, 2500, 1, 0, 1.2}; // Ä/ä
    map_ph['\\'] = (Ph){490, 1480, 2400, 1, 0, 1.1}; // Ö/ö
    map_ph[']'] = (Ph){340, 1580, 2300, 1, 0, 1.0}; // Ü/ü

    // Frikative / Sibilanten
    map_ph['S'] = (Ph){4800, 6800, 8800, 0, 1, 0.7}; // s
    map_ph['F'] = (Ph){3800, 4800, 6800, 0, 1, 0.6}; // f
    map_ph['Z'] = (Ph){2600, 4200, 6200, 0, 1, 0.5}; // z (stimmhaftes s)

    // Konsonanten (stops, nasals, liquids)
    map_ph['P'] = (Ph){800, 1500, 3000, 0, 2, 0.6};
    map_ph['T'] = (Ph){3800, 5800, 7800, 0, 2, 1.2};
    map_ph['K'] = (Ph){1500, 3000, 5000, 0, 2, 0.9};
    map_ph['B'] = (Ph){200, 800, 2200, 1, 2, 0.6};
    map_ph['D'] = (Ph){380, 1680, 2700, 1, 2, 0.7};
    map_ph['G'] = (Ph){250, 1200, 2400, 1, 2, 0.6};

    map_ph['M'] = (Ph){300, 680, 2500, 1, 3, 0.8};
    map_ph['N'] = (Ph){300, 1580, 2700, 1, 3, 0.8};
    map_ph['L'] = (Ph){400, 1180, 2700, 1, 0, 0.9};
    map_ph['R'] = (Ph){280, 1300, 2500, 1, 0, 0.8};
    map_ph['H'] = (Ph){1200, 3000, 5000, 0, 1, 0.5};
    map_ph['W'] = (Ph){500, 1400, 2600, 1, 0, 0.7};
    map_ph['Y'] = (Ph){420, 2000, 3000, 1, 0, 0.6};
    map_ph['X'] = (Ph){3000, 5000, 8000, 0, 1, 0.5};
    map_ph['Q'] = (Ph){600, 1600, 3000, 0, 2, 0.5};
    map_ph['C'] = (Ph){600, 1400, 2600, 0, 1, 0.5};
    map_ph['V'] = (Ph){1200, 2500, 4000, 0, 1, 0.45};
    map_ph['J'] = (Ph){2500, 3500, 5000, 0, 1, 0.4};

    // Default punctuation mapping left as neutral vowel-like
}

/*
 * play_ph:
 * - einfache Formant-Synthese mit drei Biquad-Resonatoren
 * - p1 = start-phonem, p2 = end-phonem (für einfache Interpolation)
 * - dur in Sekunden (wird durch SPEED_FACTOR skaliert)
 */
void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    int samples = (int)((dur / SPEED_FACTOR) * SR);
    if (samples <= 0) return;
    int16_t *buf = malloc(samples * sizeof(int16_t));
    if (!buf) return;

    double phase = 0.0, prev_in = 0.0;
    double pitch_base = PITCH_BASE;

    for (int i = 0; i < samples; i++) {
        double t = (double)i / (double)samples;
        double jit = 1.0 + (((rand() % 100) / 4000.0) - 0.0125);
        double pitch = pitch_base * jit;

        if (mode == 1 && t_sent > 0.6) pitch *= (1.0 + (t_sent - 0.6) * 0.6);
        else if (mode == 0) pitch *= (1.0 - t_sent * 0.12);

        double f1 = (p1.f1 * (1.0 - t) + p2.f1 * t) * jit;
        double f2 = (p1.f2 * (1.0 - t) + p2.f2 * t) * jit;
        double f3 = (p1.f3 * (1.0 - t) + p2.f3 * t) * jit;
        double g  = (p1.gain * (1.0 - t) + p2.gain * t);

        BQ b1, b2, b3;
        bq_init(&b1, f1, 80.0);
        bq_init(&b2, f2, 120.0);
        bq_init(&b3, f3, 160.0);

        double src = p1.voiced ? glottal_next(&phase, pitch) : noise_shaped() * 0.6;

        // small nasal modulation for low f1 voiced phonemes
        if (p1.f1 < 300 && p1.voiced) src *= (0.6 + 0.4 * sin(2.0 * PI * 30.0 * i / SR));

        double in_pe = src - PRE_EMPH * prev_in;
        prev_in = src;

        double y = 0.0;
        y += bq_process(&b1, in_pe);
        y += 0.75 * bq_process(&b2, in_pe);
        y += 0.55 * bq_process(&b3, in_pe);

        double env;
        if (p1.type == 2) {
            // plosive: short attack, then drop
            if (t < 0.08) y *= (t / 0.08);
            if (t > 0.25) env = 0.15;
            else env = 1.0;
        } else {
            env = (t < 0.1) ? (t / 0.1) : ((t > 0.8) ? ((1.0 - t) / 0.2) : 1.0);
        }

        double sample = y * env * g * 20000.0;
        if (sample > 32767.0) sample = 32767.0;
        if (sample < -32768.0) sample = -32768.0;
        buf[i] = (int16_t)sample;
    }

    normalize_rms(buf, samples, TARGET_RMS);

    // robust ALSA write loop
    int written = 0;
    while (written < samples) {
        int ret = snd_pcm_writei(h, buf + written, samples - written);
        if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
        if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
        written += ret;
    }

    free(buf);
}

int main() {
    snd_pcm_t *h;
    int err = snd_pcm_open(&h, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) { fprintf(stderr, "Cannot open audio device: %s\n", snd_strerror(err)); return 1; }
    err = snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, SR, 1, 500000);
    if (err < 0) { fprintf(stderr, "Cannot set audio params: %s\n", snd_strerror(err)); snd_pcm_close(h); return 1; }

    init_map();
    srand((unsigned)time(NULL));

    char text[2048];
    printf("> ");
    if (!fgets(text, sizeof(text), stdin)) {
        snd_pcm_close(h);
        return 0;
    }

    // ensure trailing whitespace so last word is processed
    size_t tlen = strlen(text);
    if (tlen == 0 || text[tlen-1] != '\n') {
        // nothing
    } else {
        text[tlen-1] = ' ';
    }

    char *word = strtok(text, " ");
    while (word) {
        int len = (int)strlen(word);
        if (len == 0) { word = strtok(NULL, " "); continue; }
        int mode = 0;
        unsigned char lastch = (unsigned char)word[len-1];
        if (lastch == '?') mode = 1;
        else if (lastch == '.') mode = 0;

        for (int i = 0; i < len; i++) {
            // try to match syllables (case-insensitive)
            int found = 0;
            for (int s = 0; s < (int)(sizeof(syll_table)/sizeof(SyllEntry)); s++) {
                int sl = (int)strlen(syll_table[s].str);
                if (sl <= 0) continue;
                if (i + sl <= len) {
                    if (strncasecmp(&word[i], syll_table[s].str, sl) == 0) {
                        play_ph(h, syll_table[s].onset, syll_table[s].nucleus, 0.13, mode, (float)i / (float)len);
                        play_ph(h, syll_table[s].nucleus, syll_table[s].coda, 0.17, mode, (float)i / (float)len);
                        i += sl - 1;
                        found = 1;
                        break;
                    }
                }
            }
            if (found) continue;

            unsigned char c = (unsigned char)word[i];
            // handle simple UTF-8 umlaut bytes (common case: user types ISO-8859-1 or single-byte)
            // If input is UTF-8 multi-byte, this simple approach will treat bytes individually.
            // Map common ASCII letters and placeholders for umlauts if user used bracket placeholders.
            if (c >= 'a' && c <= 'z') c = (unsigned char)toupper(c);
            if (c == 0xC4 || c == 0xE4) c = '['; // Ä/ä in Latin1
            if (c == 0xD6 || c == 0xF6) c = '\\'; // Ö/ö in Latin1
            if (c == 0xDC || c == 0xFC) c = ']'; // Ü/ü in Latin1
            if (c == 0xDF) c = 'S'; // ß -> s-like

            if ((c >= 'A' && c <= 'Z') || c == '[' || c == '\\' || c == ']') {
                play_ph(h, map_ph[c], map_ph[c], 0.14, mode, (float)i / (float)len);
            } else {
                // punctuation or unknown: short pause
                int16_t pausebuf[160] = {0};
                snd_pcm_writei(h, pausebuf, 160);
            }
        }

        // short pause between words
        int16_t pbuf[2400] = {0};
        snd_pcm_writei(h, pbuf, 2400);

        word = strtok(NULL, " ");
    }

    snd_pcm_drain(h);
    snd_pcm_close(h);
    return 0;
}
