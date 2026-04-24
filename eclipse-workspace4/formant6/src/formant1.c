// tts_extended.c
// Erweiterter TTS Synthesizer mit Subbands, LF-Glottis, Formants, Aspiration, Bursts,
// Soft limiter, ALSA handling und CLI-Parametern.
// Default SR 32000 für Kompatibilität mit deinem Original.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>
#include <alsa/asoundlib.h>
#include <unistd.h>
#include <getopt.h>

#ifndef SR
#define SR 32000
#endif

#define PI 3.141592653589793
#define DEFAULT_PITCH 110.0
#define DEFAULT_PRE_EMPH 0.97
#define DEFAULT_TARGET_RMS 0.08
#define DEFAULT_SPEED_FACTOR 1.8

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];

// ---------- Biquad-like resonator ----------
void bq_init(BQ *b, double freq, double bw) {
    if (freq <= 0.0) { b->f = 0; b->bw = bw; b->r = 0; b->theta = 0; b->s1 = b->s2 = 0.0; return; }
    b->f = freq; b->bw = bw;
    b->r = exp(-PI * bw / SR);
    b->theta = 2.0 * PI * freq / SR;
    b->s1 = b->s2 = 0.0;
}
double bq_process(BQ *b, double in) {
    if (b->f <= 0.0) return 0.0;
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1; b->s1 = out;
    return out * (1.0 - b->r);
}

// ---------- LF-like glottal model ----------
double lf_glottal(double *phase, double f0, double oq) {
    double T = SR / f0;
    *phase += 1.0 / T;
    if (*phase >= 1.0) *phase -= 1.0;
    double t = *phase;
    double OQ = fmax(0.2, fmin(0.75, oq));
    double ta = OQ;
    double Ee = 1.0;
    if (t < ta) {
        double x = t / ta;
        return Ee * (2.0*x - x*x);
    } else {
        double x = (t - ta) / (1.0 - ta);
        return Ee * (1.0 - x) * exp(-5.0 * x);
    }
}

// ---------- Noise and bursts ----------
static inline double white_noise() { return (rand() / (double)RAND_MAX) * 2.0 - 1.0; }
double burst_impulse(int i, double dur_sec) {
    double env = exp(-30.0 * (i / (dur_sec * SR)));
    return white_noise() * env;
}

// ---------- Harmonic additive source ----------
static inline double harmonic_amp(int n, double tilt) {
    return pow(1.0 / (double)n, tilt);
}
double harmonic_source(double *phase, double f0, int max_harm, double tilt, int i) {
    double out = 0.0;
    double base_inc = f0 / SR;
    for (int h = 1; h <= max_harm; ++h) {
        double ph = *phase * h;
        double frac = ph - floor(ph);
        double angle = 2.0 * PI * frac;
        double jitter = 1.0 + 0.0006 * sin(2.0 * PI * 5.0 * i / SR) + 0.0004 * (white_noise());
        out += harmonic_amp(h, tilt) * sin(angle * jitter);
    }
    *phase += base_inc;
    if (*phase >= 1.0) *phase -= 1.0;
    return out / (double)max_harm;
}

// ---------- RMS normalization and soft limiter ----------
void normalize_rms(int16_t *buf, int n, double target) {
    double sum = 0.0, peak = 0.0;
    for (int i = 0; i < n; ++i) {
        double v = buf[i] / 32768.0;
        sum += v * v;
        if (fabs(v) > peak) peak = fabs(v);
    }
    double rms = sqrt(sum / (n > 0 ? n : 1));
    if (rms < 1e-8) return;
    double scale = target / rms;
    if (peak * scale > 0.98) scale = 0.98 / peak;
    for (int i = 0; i < n; ++i) {
        double v = buf[i] * scale;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        buf[i] = (int16_t)v;
    }
}
void apply_soft_limiter(int16_t *buf, int n, double threshold) {
    for (int i = 0; i < n; ++i) {
        double x = buf[i] / 32768.0;
        double ax = fabs(x);
        if (ax > threshold) {
            double sign = (x > 0.0) ? 1.0 : -1.0;
            double exceeded = (ax - threshold) / (1.0 - threshold);
            double compressed = threshold + exceeded / (1.0 + exceeded);
            x = sign * compressed;
        }
        double out = x * 32768.0;
        if (out > 32767.0) out = 32767.0;
        if (out < -32768.0) out = -32768.0;
        buf[i] = (int16_t)out;
    }
}

// ---------- Subband filters ----------
typedef struct { BQ low, mid, high; } SubbandFilters;
void subbands_init(SubbandFilters *s, double lowf, double midf, double highf) {
    bq_init(&s->low, lowf, 120.0);
    bq_init(&s->mid, midf, 300.0);
    bq_init(&s->high, highf, 1200.0);
}
double aspiration_noise(double *lastn) {
    double n = white_noise();
    *lastn = 0.94 * (*lastn) + 0.06 * n;
    return *lastn;
}

// ---------- Phoneme table (erweitert, deutsch) ----------
SyllEntry syll_table[] = {
    {"ge",  {300,1600,2400,1,2,0.45}, {500,1500,2500,1,0,0.95}, {0}, 0},
    {"be",  {300,900,2200,1,2,0.45},  {350,2100,2900,1,0,0.85}, {0}, 0},
    {"ver", {400,3000,5000,0,1,0.25}, {500,1500,2500,1,0,0.85}, {250,1200,2400,1,0,0.55}, 0},
    {"ung", {0}, {350,600,2700,1,0,0.85}, {250,1500,2600,1,3,0.55}, 1},
    {"ich", {300,2200,3000,1,0,0.85}, {2500,4000,6000,0,1,0.25}, {0}, 1},
    {"ach", {750,1200,2600,1,0,1.05}, {1200,2200,4000,0,1,0.25}, {0}, 1},
    {"au",  {700,1200,2600,1,0,1.05}, {350,600,2700,1,0,0.85},  {0}, 1},
    {"ei",  {700,1200,2600,1,0,1.05}, {300,2200,3000,1,0,0.85}, {0}, 1},
    {"der", {300,1600,2600,1,2,0.45}, {500,1500,2500,1,0,0.85}, {250,1200,2400,1,0,0.55}, 0},
    {"die", {300,1600,2600,1,2,0.45}, {300,2200,3000,1,0,0.85}, {0}, 0},
    {"das", {300,1600,2600,1,2,0.45}, {750,1200,2600,1,0,1.05}, {4000,6000,8000,0,1,0.18}, 1},
    {"sch", {4000,6000,8000,0,1,0.22}, {4000,6000,8000,0,1,0.22}, {0}, 0},
    {"ng",  {250,1500,2600,1,3,0.6}, {250,1500,2600,1,3,0.6}, {0}, 0},
    {"sp",  {800,1500,3000,0,2,0.5}, {800,1500,3000,0,2,0.5}, {0}, 0}
};

// ---------- Phoneme map ----------
void init_map() {
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){500, 1500, 2500, 1, 0, 0.8};
    // Vowels
    map_ph['A'] = (Ph){700,1200,2600,1,0,1.1};
    map_ph['E'] = (Ph){500,1700,2500,1,0,0.95};
    map_ph['I'] = (Ph){300,2200,3000,1,0,0.9};
    map_ph['O'] = (Ph){400,800,2600,1,0,0.95};
    map_ph['U'] = (Ph){350,600,2700,1,0,0.9};
    map_ph['['] = (Ph){650,1700,2400,1,0,1.0}; // ä
    map_ph['\\'] = (Ph){450,900,2600,1,0,0.95}; // ö
    map_ph[']'] = (Ph){350,600,2200,1,0,0.9}; // ü
    // sibilants/fricatives
    map_ph['S'] = (Ph){4000,6000,8000,0,1,0.22};
    map_ph['F'] = (Ph){3000,4000,6000,0,1,0.16};
    // liquids/nasals
    map_ph['R'] = (Ph){250,1200,2400,1,0,0.6};
    map_ph['M'] = (Ph){250,600,2400,1,3,0.6};
    map_ph['N'] = (Ph){250,1500,2600,1,3,0.6};
    map_ph['L'] = (Ph){350,1100,2600,1,0,0.65};
    // plosives
    map_ph['T'] = (Ph){3000,5000,7000,0,2,0.5};
    map_ph['P'] = (Ph){800,1500,3000,0,2,0.5};
    map_ph['K'] = (Ph){1500,3000,5000,0,2,0.5};
    map_ph['D'] = (Ph){300,1600,2600,1,2,0.4};
    map_ph['B'] = (Ph){200,800,2200,1,2,0.4};
    // ascii lowercase map
    map_ph['a'] = map_ph['A']; map_ph['e'] = map_ph['E']; map_ph['i'] = map_ph['I'];
    map_ph['o'] = map_ph['O']; map_ph['u'] = map_ph['U'];
}

// ---------- Global synth parameters (modifiable via CLI) ----------
double g_pitch_base = DEFAULT_PITCH;
double g_pre_emph = DEFAULT_PRE_EMPH;
double g_target_rms = DEFAULT_TARGET_RMS;
double g_speed_factor = DEFAULT_SPEED_FACTOR;
double g_roughness = 0.6; // 0..1, 1 = sehr rau
int g_sr = SR;

// ---------- play_ph with subbands, LF and harmonics ----------
void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    if (dur <= 0.0) return;
    int samples = (int)((dur / g_speed_factor) * g_sr);
    if (samples < 16) samples = 16;
    int16_t *buf = calloc(samples, sizeof(int16_t));
    if (!buf) return;

    double phase = 0.0, prev_in = 0.0;
    double pitch = g_pitch_base;
    if (mode == 1 && t_sent > 0.7) pitch *= (1.0 + (t_sent - 0.7) * 0.9);
    else if (mode == 0) pitch *= (1.0 - t_sent * 0.12);
    pitch *= 1.0 + 0.01 * (t_sent - 0.5);

    // Subband and formant initialization
    SubbandFilters sb; subbands_init(&sb, 200.0, 1000.0, 4000.0);
    BQ f1, f2, f3;
    bq_init(&f1, p1.f1, 80.0); bq_init(&f2, p1.f2, 120.0); bq_init(&f3, p1.f3, 200.0);

    double low_gain = p1.gain * 1.0;
    double mid_gain = p1.gain * 1.05;
    double high_gain = p1.gain * 0.7;
    if (p1.f2 > 1500.0 && p1.f3 > 2500.0) { mid_gain *= 1.08; high_gain *= 1.15; }

    int max_harm = (g_sr/2) / (int)fmax(50.0, pitch);
    if (max_harm > 80) max_harm = 80;
    double lastn = 0.0;
    double tilt = 1.0 + 0.06 * (1.0 - g_roughness); // rougher -> less tilt (more high)
    int update_interval = 32;

    for (int i = 0; i < samples; ++i) {
        double t = (double)i / (double)samples;
        double f1c = p1.f1 * (1.0 - t) + p2.f1 * t;
        double f2c = p1.f2 * (1.0 - t) + p2.f2 * t;
        double f3c = p1.f3 * (1.0 - t) + p2.f3 * t;
        if ((i % update_interval) == 0) {
            bq_init(&f1, f1c, 80.0);
            bq_init(&f2, f2c, 120.0);
            bq_init(&f3, f3c, 200.0);
        }

        double attack = 0.05, release = 0.06;
        double env;
        if (t < attack) env = 0.5 * (1.0 - cos(PI * t / attack));
        else if (t > 1.0 - release) env = 0.5 * (1.0 - cos(PI * (1.0 - t) / release));
        else env = 1.0;

        double src = 0.0;
        if (p1.voiced) {
            src = harmonic_source(&phase, pitch, max_harm, tilt, i);
            src *= 1.0 + 0.003 * sin(2.0 * PI * 5.0 * i / g_sr) + 0.0015 * white_noise();
            // mix LF glottal for realism
            src = 0.6 * src + 0.4 * lf_glottal(&phase, pitch, 0.55 + 0.2 * (1.0 - g_roughness));
        } else {
            double n = white_noise();
            lastn = 0.95 * lastn + 0.05 * n;
            src = lastn;
        }

        // pre-emphasis
        double in_pe = src - g_pre_emph * prev_in;
        prev_in = src;

        // formant shaping
        double y1 = bq_process(&f1, in_pe);
        double y2 = bq_process(&f2, in_pe);
        double y3 = bq_process(&f3, in_pe);

        // combine subbands
        double vowel_out = low_gain * y1 + mid_gain * y2 + high_gain * y3;

        // aspiration scaled by roughness and voicing
        double asp = aspiration_noise(&lastn) * (0.08 + 0.25 * g_roughness) * (p1.voiced ? 0.4 : 1.0);
        vowel_out += asp;

        // plosive burst
        if (p1.type == 2 && i < (int)(0.02 * g_sr)) vowel_out += 2.0 * burst_impulse(i, 0.02);

        // fricative extra energy
        if (p1.type == 1) vowel_out += 0.35 * white_noise() * (0.8 + 0.6 * g_roughness);

        double sample = vowel_out * env * p1.gain * 24000.0;

        // soft pre-clipping
        if (sample > 32767.0) sample = 32767.0;
        if (sample < -32768.0) sample = -32768.0;
        buf[i] = (int16_t)sample;
    }

    // normalize and limiter
    normalize_rms(buf, samples, g_target_rms);
    apply_soft_limiter(buf, samples, 0.96);

    // write to ALSA with underrun handling
    int written = 0;
    while (written < samples) {
        int to_write = samples - written;
        int w = snd_pcm_writei(h, buf + written, to_write);
        if (w < 0) {
            if (w == -EPIPE) { snd_pcm_prepare(h); continue; }
            else if (w == -ESTRPIPE) { while ((w = snd_pcm_resume(h)) == -EAGAIN) sleep(1); if (w < 0) snd_pcm_prepare(h); continue; }
            else break;
        }
        written += w;
    }

    free(buf);
}

// ---------- Main with CLI options ----------
void usage(const char *p) {
    printf("Usage: %s [-r rms] [-p pitch] [-s speed] [-R roughness] [-S samplerate]\n", p);
    printf(" -r target RMS (0.01..0.2) default %.3f\n", DEFAULT_TARGET_RMS);
    printf(" -p pitch base Hz default %.1f\n", DEFAULT_PITCH);
    printf(" -s speed factor default %.2f (smaller = faster)\n", DEFAULT_SPEED_FACTOR);
    printf(" -R roughness 0..1 default 0.6\n");
    printf(" -S samplerate default %d\n", SR);
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "r:p:s:R:S:h")) != -1) {
        switch (opt) {
            case 'r': g_target_rms = atof(optarg); break;
            case 'p': g_pitch_base = atof(optarg); break;
            case 's': g_speed_factor = atof(optarg); break;
            case 'R': g_roughness = atof(optarg); if (g_roughness < 0) g_roughness = 0; if (g_roughness > 1) g_roughness = 1; break;
            case 'S': g_sr = atoi(optarg); break;
            case 'h': usage(argv[0]); return 0;
            default: usage(argv[0]); return 1;
        }
    }

    // If samplerate changed, recompile or adjust constants would be needed.
    // For simplicity we only support the compile-time SR constant in filters.
    // Warn if mismatch
    if (g_sr != SR) {
        fprintf(stderr, "Warning: runtime samplerate %d differs from compile-time SR %d. Recompile with desired SR for best results.\n", g_sr, SR);
    }

    // ALSA open
    snd_pcm_t *h;
    int err = snd_pcm_open(&h, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) { fprintf(stderr, "ALSA open error: %s\n", snd_strerror(err)); return 1; }
    err = snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, SR, 1, 500000);
    if (err < 0) { fprintf(stderr, "ALSA set params error: %s\n", snd_strerror(err)); snd_pcm_close(h); return 1; }

    init_map();
    srand((unsigned int)time(NULL));

    // Read input line(s)
    char text[8192];
    printf("Text: ");
    if (!fgets(text, sizeof(text), stdin)) { snd_pcm_close(h); return 0; }

    // Tokenize by whitespace
    char *saveptr;
    char *token = strtok_r(text, " \t\n\r", &saveptr);
    while (token) {
        int len = strlen(token);
        if (len == 0) { token = strtok_r(NULL, " \t\n\r", &saveptr); continue; }

        int mode = 0;
        if (token[len-1] == '?' || token[len-1] == '!') mode = 1;

        for (int i = 0; i < len; ++i) {
            int found = 0;
            // syllable table match
            for (int s = 0; s < (int)(sizeof(syll_table)/sizeof(SyllEntry)); ++s) {
                int slen = strlen(syll_table[s].str);
                if (i + slen <= len) {
                    int match = 1;
                    for (int k = 0; k < slen; ++k) {
                        char a = tolower(token[i+k]);
                        char b = tolower(syll_table[s].str[k]);
                        if (a != b) { match = 0; break; }
                    }
                    if (match) {
                        float t_sent = (float)i / (float)len;
                        play_ph(h, syll_table[s].onset, syll_table[s].nucleus, 0.12, mode, t_sent);
                        play_ph(h, syll_table[s].nucleus, syll_table[s].coda, 0.16, mode, t_sent);
                        i += slen - 1;
                        found = 1;
                        break;
                    }
                }
            }
            if (found) continue;

            unsigned char c = (unsigned char)token[i];
            char up = (char)toupper(c);
            // naive UTF-8 handling for ä ö ü
            if ((unsigned char)token[i] == 0xC3 && i + 1 < len) {
                unsigned char c2 = (unsigned char)token[i+1];
                if (c2 == 0xA4 || c2 == 0x84) { up = '['; i++; } // ä
                else if (c2 == 0xB6 || c2 == 0x96) { up = '\\'; i++; } // ö
                else if (c2 == 0xBC || c2 == 0x9C) { up = ']'; i++; } // ü
                else up = '?';
            }

            if (isalpha((unsigned char)up) || up == '[' || up == '\\' || up == ']') {
                float t_sent = (float)i / (float)len;
                Ph ph = map_ph[(unsigned char)up];
                play_ph(h, ph, ph, 0.12, mode, t_sent);
            } else {
                // punctuation -> short pause
                int pause_samples = (int)(0.02 * SR);
                int16_t *pausebuf = calloc(pause_samples, sizeof(int16_t));
                if (pausebuf) { snd_pcm_writei(h, pausebuf, pause_samples); free(pausebuf); }
            }
        }

        // inter-word pause
        int pause_samples = (int)(0.03 * SR);
        int16_t *pausebuf = calloc(pause_samples, sizeof(int16_t));
        if (pausebuf) { snd_pcm_writei(h, pausebuf, pause_samples); free(pausebuf); }

        token = strtok_r(NULL, " \t\n\r", &saveptr);
    }

    snd_pcm_drain(h);
    snd_pcm_close(h);
    return 0;
}
