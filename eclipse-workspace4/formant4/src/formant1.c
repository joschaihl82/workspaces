// tts_improved.c
// Verbesserter TTS-Synthesizer: LF-Glottis, Formant-Biquads, soft limiter, plosive bursts,
// envelope crossfades, ALSA error handling, block buffering.
// Assumptions: male voice, SR=44100, TARGET_RMS=0.11

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>
#include <alsa/asoundlib.h>

#define SR 44100
#define PI 3.14159265358979323846
#define PITCH_BASE 120.0
#define PRE_EMPH 0.97
#define TARGET_RMS 0.11
#define SPEED_FACTOR 1.6

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { BQ b1, b2, b3; } Formants;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];

// ---------- Biquad (bandpass-like) ----------
void bq_init(BQ *b, double freq, double bw) {
    if (freq <= 0.0) {
        b->f = 0; b->bw = bw; b->r = 0; b->theta = 0; b->s1 = b->s2 = 0.0;
        return;
    }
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
    // scale by (1 - r) to approximate bandpass gain normalization
    return out * (1.0 - b->r);
}

// ---------- LF-like glottal model (simplified) ----------
double lf_glottal(double *phase, double f0, double oq) {
    // phase in [0,1)
    double T = SR / f0;
    *phase += 1.0 / T;
    if (*phase >= 1.0) *phase -= 1.0;
    double t = *phase;
    // open quotient controls open phase length
    double OQ = fmax(0.2, fmin(0.75, oq));
    double ta = OQ; // fraction of cycle open
    double Ee = 1.0;
    if (t < ta) {
        // smooth rising waveform (polynomial)
        double x = t / ta;
        return Ee * (2.0*x - x*x); // gentle rise and fall
    } else {
        // return phase: exponential decay to zero
        double x = (t - ta) / (1.0 - ta);
        return Ee * (1.0 - x) * exp(-5.0 * x);
    }
}

// ---------- Utility noise and burst ----------
double white_noise() {
    return (rand() / (double)RAND_MAX) * 2.0 - 1.0;
}

double burst_impulse(int i, double dur_sec) {
    // short band-limited noise burst envelope
    double env = exp(-30.0 * (i / (dur_sec * SR)));
    return white_noise() * env;
}

// ---------- RMS normalization and soft limiter ----------
void normalize_rms(int16_t *buf, int n, double target) {
    double sum = 0.0;
    double peak = 0.0;
    for (int i = 0; i < n; i++) {
        double v = buf[i] / 32768.0;
        sum += v * v;
        if (fabs(v) > peak) peak = fabs(v);
    }
    double rms = sqrt(sum / (n > 0 ? n : 1));
    if (rms < 1e-8) return;
    double scale = target / rms;
    if (peak * scale > 0.98) scale = 0.98 / peak;
    for (int i = 0; i < n; i++) {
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

// ---------- Formant helper ----------
void formants_init(Formants *f, Ph p) {
    bq_init(&f->b1, p.f1, 60);
    bq_init(&f->b2, p.f2, 90);
    bq_init(&f->b3, p.f3, 130);
}

// ---------- Phoneme table (simplified, reuse from original with minor tweaks) ----------
SyllEntry syll_table[] = {
    {"ge",  {300,1600,2400,1,2,0.45}, {500,1500,2500,1,0,0.95}, {0}, 0},
    {"be",  {300,900,2200,1,2,0.45},  {350,2100,2900,1,0,0.85}, {0}, 0},
    {"ver", {400,3000,5000,0,1,0.25}, {500,1500,2500,1,0,0.85}, {250,1200,2400,1,0,0.55}, 0},
    {"ung", {0}, {350,600,2700,1,0,0.85}, {250,1500,2600,1,3,0.55}, 1},
    {"ich", {300,2200,3000,1,0,0.85}, {2500,4000,6000,0,1,0.25}, {0}, 1},
    {"ach", {750,1200,2600,1,0,1.05}, {1200,2200,4000,0,1,0.25}, {0}, 1},
    {"au",  {750,1200,2600,1,0,1.05}, {350,600,2700,1,0,0.85},  {0}, 1},
    {"ei",  {750,1200,2600,1,0,1.05}, {300,2200,3000,1,0,0.85}, {0}, 1},
    {"der", {300,1600,2600,1,2,0.45}, {500,1500,2500,1,0,0.85}, {250,1200,2400,1,0,0.55}, 0},
    {"die", {300,1600,2600,1,2,0.45}, {300,2200,3000,1,0,0.85}, {0}, 0},
    {"das", {300,1600,2600,1,2,0.45}, {750,1200,2600,1,0,1.05}, {4000,6000,8000,0,1,0.18}, 1}
};

// ---------- Phoneme map ----------
void init_map() {
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){500, 1500, 2500, 1, 0, 0.6};
    map_ph['A'] = (Ph){750, 1200, 2600, 1, 0, 1.05};
    map_ph['E'] = (Ph){500, 1700, 2500, 1, 0, 0.95};
    map_ph['I'] = (Ph){300, 2200, 3000, 1, 0, 0.85};
    map_ph['O'] = (Ph){400, 800, 2600, 1, 0, 0.95};
    map_ph['U'] = (Ph){350, 600, 2700, 1, 0, 0.85};
    map_ph['['] = (Ph){600, 1600, 2400, 1, 0, 0.95};
    map_ph['\\'] = (Ph){450, 1400, 2300, 1, 0, 0.85};
    map_ph[']'] = (Ph){300, 1500, 2200, 1, 0, 0.75};
    map_ph['S'] = (Ph){4000, 6000, 8000, 0, 1, 0.18};
    map_ph['F'] = (Ph){3000, 4000, 6000, 0, 1, 0.14};
    map_ph['R'] = (Ph){250, 1200, 2400, 1, 0, 0.55};
    map_ph['M'] = (Ph){250, 600, 2400, 1, 3, 0.55};
    map_ph['N'] = (Ph){250, 1500, 2600, 1, 3, 0.55};
    map_ph['L'] = (Ph){350, 1100, 2600, 1, 0, 0.65};
    map_ph['T'] = (Ph){3000, 5000, 7000, 0, 2, 0.45};
    map_ph['P'] = (Ph){800, 1500, 3000, 0, 2, 0.45};
    map_ph['K'] = (Ph){1500, 3000, 5000, 0, 2, 0.45};
    map_ph['D'] = (Ph){300, 1600, 2600, 1, 2, 0.35};
    map_ph['B'] = (Ph){200, 800, 2200, 1, 2, 0.35};
}

// ---------- play_ph: synthesize one phoneme segment ----------
void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    if (dur <= 0.0) return;
    int samples = (int)((dur / SPEED_FACTOR) * SR);
    if (samples < 16) samples = 16;
    int16_t *buf = calloc(samples, sizeof(int16_t));
    if (!buf) return;

    double phase = 0.0, prev_in = 0.0;
    double pitch = PITCH_BASE;
    double oq = 0.60; // open quotient default (male)
    if (mode == 1 && t_sent > 0.7) pitch *= (1.0 + (t_sent - 0.7) * 0.9);
    else if (mode == 0) pitch *= (1.0 - t_sent * 0.12);

    // Slight pitch variation by syllable position
    pitch *= 1.0 + 0.01 * (t_sent - 0.5);

    // Precompute formants
    Formants fcur;
    formants_init(&fcur, p1);

    // We'll update filter centers every few samples to avoid zipper noise
    int update_interval = 32;

    // For aspiration noise smoothing
    double lastn = 0.0;

    for (int i = 0; i < samples; i++) {
        double t = (double)i / (double)samples;

        // crossfade formant center frequencies
        double f1 = p1.f1 * (1.0 - t) + p2.f1 * t;
        double f2 = p1.f2 * (1.0 - t) + p2.f2 * t;
        double f3 = p1.f3 * (1.0 - t) + p2.f3 * t;
        double g  = p1.gain * (1.0 - t) + p2.gain * t;

        if ((i % update_interval) == 0) {
            bq_init(&fcur.b1, f1, 60);
            bq_init(&fcur.b2, f2, 90);
            bq_init(&fcur.b3, f3, 130);
        }

        // Envelope: smooth attack/decay using raised-cosine edges
        double env;
        double attack = 0.06, release = 0.06;
        if (t < attack) env = 0.5 * (1.0 - cos(PI * t / attack));
        else if (t > 1.0 - release) env = 0.5 * (1.0 - cos(PI * (1.0 - t) / release));
        else env = 1.0;

        // Source: voiced LF or aspiration noise
        double src;
        if (p1.voiced) {
            src = lf_glottal(&phase, pitch, oq);
            // small natural vibrato and jitter
            src *= 1.0 + 0.002 * sin(2.0 * PI * 5.0 * i / SR) + 0.001 * (white_noise());
        } else {
            // aspiration noise with spectral tilt (lowpass)
            double nval = white_noise();
            lastn = 0.96 * lastn + 0.04 * nval;
            src = lastn * 0.7;
        }

        // Add plosive burst at start for type==2
        if (p1.type == 2 && i < (int)(0.02 * SR)) {
            src += 1.5 * burst_impulse(i, 0.02);
        }

        // Pre-emphasis
        double in_pe = src - PRE_EMPH * prev_in;
        prev_in = src;

        // Filter through formants
        double y = bq_process(&fcur.b1, in_pe) + bq_process(&fcur.b2, in_pe) + bq_process(&fcur.b3, in_pe);

        // Fricative boost for type==1
        if (p1.type == 1) {
            y += 0.25 * (white_noise());
        }

        // Apply envelope and gain
        double sample = y * env * g * 22000.0;

        // Soft pre-clipping
        if (sample > 32767.0) sample = 32767.0;
        if (sample < -32768.0) sample = -32768.0;
        buf[i] = (int16_t)sample;
    }

    // Normalize and limiter
    normalize_rms(buf, samples, TARGET_RMS);
    apply_soft_limiter(buf, samples, 0.96);

    // Write to ALSA in blocks to reduce underruns
    int written = 0;
    while (written < samples) {
        int to_write = samples - written;
        int w = snd_pcm_writei(h, buf + written, to_write);
        if (w < 0) {
            if (w == -EPIPE) {
                // underrun
                snd_pcm_prepare(h);
                continue;
            } else if (w == -ESTRPIPE) {
                // suspend
                while ((w = snd_pcm_resume(h)) == -EAGAIN) sleep(1);
                if (w < 0) snd_pcm_prepare(h);
                continue;
            } else {
                // other error
                break;
            }
        }
        written += w;
    }

    free(buf);
}

// ---------- Main program ----------
int main(int argc, char **argv) {
    // Seed RNG
    srand((unsigned int)time(NULL));

    // ALSA open and params
    snd_pcm_t *handle;
    int err = snd_pcm_open(&handle, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        fprintf(stderr, "ALSA open error: %s\n", snd_strerror(err));
        return 1;
    }
    err = snd_pcm_set_params(handle,
                             SND_PCM_FORMAT_S16_LE,
                             SND_PCM_ACCESS_RW_INTERLEAVED,
                             1, // mono
                             SR,
                             1, // allow resampling
                             500000); // 0.5s latency
    if (err < 0) {
        fprintf(stderr, "ALSA set params error: %s\n", snd_strerror(err));
        snd_pcm_close(handle);
        return 1;
    }

    init_map();

    // Read input text (single line)
    char text[4096];
    printf("Text: ");
    if (!fgets(text, sizeof(text), stdin)) {
        fprintf(stderr, "No input\n");
        snd_pcm_close(handle);
        return 1;
    }

    // Tokenize by spaces and punctuation
    char *saveptr;
    char *token = strtok_r(text, " \t\n\r", &saveptr);
    while (token) {
        int len = strlen(token);
        if (len == 0) { token = strtok_r(NULL, " \t\n\r", &saveptr); continue; }

        // Determine mode by punctuation at end
        int mode = 0; // 0 = statement, 1 = question
        if (token[len-1] == '?') mode = 1;
        else if (token[len-1] == '!') mode = 1;

        // Process characters and syllable table
        for (int i = 0; i < len; i++) {
            int found_syll = 0;
            // try match syllables (case-insensitive)
            for (int s = 0; s < (int)(sizeof(syll_table)/sizeof(SyllEntry)); s++) {
                int slen = strlen(syll_table[s].str);
                if (i + slen <= len) {
                    // compare lower-case
                    int match = 1;
                    for (int k = 0; k < slen; k++) {
                        char a = tolower(token[i+k]);
                        char b = tolower(syll_table[s].str[k]);
                        if (a != b) { match = 0; break; }
                    }
                    if (match) {
                        // play onset->nucleus and nucleus->coda with crossfade
                        float t_sent = (float)i / (float)len;
                        play_ph(handle, syll_table[s].onset, syll_table[s].nucleus, 0.12, mode, t_sent);
                        play_ph(handle, syll_table[s].nucleus, syll_table[s].coda, 0.16, mode, t_sent);
                        i += slen - 1;
                        found_syll = 1;
                        break;
                    }
                }
            }
            if (!found_syll) {
                // single character fallback
                unsigned char c = (unsigned char)token[i];
                // handle German umlauts in UTF-8 naive way: if high-bit set, map common sequences
                // For simplicity, map ASCII letters and a few placeholders
                char up = toupper(c);
                if ((unsigned char)token[i] >= 0x80) {
                    // try to detect common UTF-8 two-byte sequences for ä ö ü (quick heuristic)
                    if (i+1 < len) {
                        unsigned char c1 = (unsigned char)token[i];
                        unsigned char c2 = (unsigned char)token[i+1];
                        // ä (C3 A4), ö (C3 B6), ü (C3 BC), Ä (C3 84), Ö (C3 96), Ü (C3 9C)
                        if (c1 == 0xC3 && (c2 == 0xA4 || c2 == 0x84)) { up = '['; i++; }
                        else if (c1 == 0xC3 && (c2 == 0xB6 || c2 == 0x96)) { up = '\\'; i++; }
                        else if (c1 == 0xC3 && (c2 == 0xBC || c2 == 0x9C)) { up = ']'; i++; }
                        else up = '?';
                    } else up = '?';
                }
                if (isalpha(up) || up == '[' || up == '\\' || up == ']' || up == '?') {
                    float t_sent = (float)i / (float)len;
                    Ph ph = map_ph[(unsigned char)up];
                    play_ph(handle, ph, ph, 0.12, mode, t_sent);
                } else {
                    // for punctuation or unknown, small pause
                    int16_t pausebuf[512] = {0};
                    snd_pcm_writei(handle, pausebuf, 512);
                }
            }
        }

        // short inter-word pause
        int pause_samples = (int)(0.03 * SR);
        int16_t *pausebuf = calloc(pause_samples, sizeof(int16_t));
        if (pausebuf) {
            snd_pcm_writei(handle, pausebuf, pause_samples);
            free(pausebuf);
        }

        token = strtok_r(NULL, " \t\n\r", &saveptr);
    }

    snd_pcm_drain(handle);
    snd_pcm_close(handle);
    return 0;
}
