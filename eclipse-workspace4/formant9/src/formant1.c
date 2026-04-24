// synth.c  — überarbeitete Version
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
#define PITCH_BASE 110.0
#define PRE_EMPH 0.97
#define TARGET_RMS 0.08
#define SPEED_FACTOR 1.8

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];

void bq_init(BQ *b, double freq, double bw) {
    b->f = freq;
    b->bw = bw;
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

// UTF-8 helper: returns Unicode codepoint and advances pointer
static unsigned int next_utf8(const char **pp) {
    const unsigned char *p = (const unsigned char *)*pp;
    if (*p == 0) return 0;
    if (p[0] < 0x80) { unsigned int c = p[0]; *pp += 1; return c; }
    if ((p[0] & 0xE0) == 0xC0 && p[1]) {
        unsigned int c = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        *pp += 2; return c;
    }
    if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2]) {
        unsigned int c = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        *pp += 3; return c;
    }
    // fallback: skip one
    *pp += 1;
    return 0;
}

// Simple harmonic-rich glottal source (sum of harmonics with 1/n amplitude rolloff)
double glottal_source(double *phase, double f0) {
    double out = 0.0;
    *phase += f0 / SR;
    if (*phase >= 1.0) *phase -= 1.0;
    double base = 2.0 * PI * (*phase);
    // number of harmonics depends on pitch (higher pitch -> fewer harmonics)
    int maxh = (int)fmax(6, 40.0 / (f0 / 100.0));
    if (maxh > 20) maxh = 20;
    for (int n = 1; n <= maxh; n++) {
        double amp = 1.0 / n;
        out += amp * sin(n * base);
    }
    // normalize roughly
    out *= 0.6;
    return out;
}

double noise_shaped() {
    // simple filtered noise
    return ((rand() / (double)RAND_MAX) * 2.0 - 1.0) * 0.6;
}

void normalize_rms(int16_t *buf, int n, double target) {
    double sum = 0;
    for (int i = 0; i < n; i++) { double v = buf[i] / 32768.0; sum += v * v; }
    double rms = sqrt(sum / (n > 0 ? n : 1));
    if (rms < 1e-6) return;
    double scale = target / rms;
    for (int i = 0; i < n; i++) {
        double v = buf[i] * scale;
        if (v > 32767) v = 32767; if (v < -32768) v = -32768;
        buf[i] = (int16_t)v;
    }
}

// Ergänzte Silbentabelle: fehlende Onsets/Codas ergänzt (plausible Werte)
SyllEntry syll_table[] = {
    {"ge",  {250,1200,2400,1,2,0.4}, {500,1500,2500,1,0,0.9}, {300,900,2200,1,0,0.3}, 0},
    {"be",  {200,800,2200,1,2,0.4},  {350,2100,2900,1,0,0.8}, {200,600,2000,1,0,0.3}, 0},
    {"ver", {400,3000,5000,0,1,0.2}, {500,1500,2500,1,0,0.8}, {250,1200,2400,1,0,0.5}, 0},
    {"ung", {200,600,1800,1,3,0.4},  {350,600,2700,1,0,0.8}, {250,1500,2600,1,3,0.5}, 1},
    {"ich", {300,2200,3000,1,0,0.8}, {2500,4000,6000,0,1,0.2}, {200,800,2000,1,0,0.3}, 1},
    {"ach", {750,1200,2600,1,0,1.0}, {1200,2200,4000,0,1,0.2}, {300,900,2200,1,0,0.4}, 1},
    {"au",  {750,1200,2600,1,0,1.0}, {350,600,2700,1,0,0.8},  {250,1200,2400,1,0,0.3}, 1},
    {"ei",  {750,1200,2600,1,0,1.0}, {300,2200,3000,1,0,0.8}, {200,800,2000,1,0,0.3}, 1},
    {"der", {300,1600,2600,1,2,0.4}, {500,1500,2500,1,0,0.8}, {250,1200,2400,1,0,0.5}, 0},
    {"die", {300,1600,2600,1,2,0.4}, {300,2200,3000,1,0,0.8}, {200,800,2000,1,0,0.3}, 0},
    {"das", {300,1600,2600,1,2,0.4}, {750,1200,2600,1,0,1.0}, {4000,6000,8000,0,1,0.15}, 1}
};

// init_map: erweitert um viele Buchstaben; Default bleibt neutrale Vokalformanten
void init_map() {
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){500, 1500, 2500, 1, 0, 0.5};
    map_ph['A'] = (Ph){750, 1200, 2600, 1, 0, 1.0};
    map_ph['B'] = (Ph){200, 800, 2200, 1, 2, 0.3};
    map_ph['C'] = (Ph){600, 1400, 2600, 0, 2, 0.35};
    map_ph['D'] = (Ph){300, 1600, 2600, 1, 2, 0.3};
    map_ph['E'] = (Ph){500, 1700, 2500, 1, 0, 0.9};
    map_ph['F'] = (Ph){3000, 4000, 6000, 0, 1, 0.12};
    map_ph['G'] = (Ph){250, 1200, 2400, 1, 2, 0.4};
    map_ph['H'] = (Ph){1500, 3000, 5000, 0, 1, 0.25};
    map_ph['I'] = (Ph){300, 2200, 3000, 1, 0, 0.8};
    map_ph['J'] = (Ph){2500, 3500, 5000, 0, 1, 0.2};
    map_ph['K'] = (Ph){1500, 3000, 5000, 0, 2, 0.4};
    map_ph['L'] = (Ph){350, 1100, 2600, 1, 0, 0.6};
    map_ph['M'] = (Ph){250, 600, 2400, 1, 3, 0.5};
    map_ph['N'] = (Ph){250, 1500, 2600, 1, 3, 0.5};
    map_ph['O'] = (Ph){400, 800, 2600, 1, 0, 0.9};
    map_ph['P'] = (Ph){800, 1500, 3000, 0, 2, 0.4};
    map_ph['Q'] = (Ph){600, 1600, 3000, 0, 2, 0.35};
    map_ph['R'] = (Ph){250, 1200, 2400, 1, 0, 0.5};
    map_ph['S'] = (Ph){4000, 6000, 8000, 0, 1, 0.15};
    map_ph['T'] = (Ph){3000, 5000, 7000, 0, 2, 0.4};
    map_ph['U'] = (Ph){350, 600, 2700, 1, 0, 0.8};
    map_ph['V'] = (Ph){1200, 2500, 4000, 0, 1, 0.25};
    map_ph['W'] = (Ph){500, 1400, 2600, 1, 0, 0.6};
    map_ph['X'] = (Ph){3000, 5000, 8000, 0, 1, 0.2};
    map_ph['Y'] = (Ph){400, 2000, 3000, 1, 0, 0.5};
    map_ph['Z'] = (Ph){2500, 4000, 6000, 0, 1, 0.2};
    // bracket mappings for umlauts (keine echten Bytes, sondern Platzhalter)
    map_ph['['] = (Ph){600, 1600, 2400, 1, 0, 0.9}; // Ä/ä
    map_ph['\\'] = (Ph){450, 1400, 2300, 1, 0, 0.8}; // Ö/ö
    map_ph[']'] = (Ph){300, 1500, 2200, 1, 0, 0.7}; // Ü/ü
}

// play_ph: Filter werden einmal pro Phonem initialisiert (keine Reinit pro Sample).
// zusätzliche Formanten (4. und 5.) und ein Sibilantenband werden verwendet.
void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    int samples = (int)((dur / SPEED_FACTOR) * SR);
    if (samples <= 0) return;
    int16_t *buf = malloc(samples * sizeof(int16_t));
    double phase = 0, prev_in = 0;
    double pitch = PITCH_BASE;
    if (mode == 1 && t_sent > 0.7) pitch *= (1.0 + (t_sent - 0.7) * 0.8);
    else if (mode == 0) pitch *= (1.0 - t_sent * 0.15);

    // Precompute bandwidths adaptiv
    double bw1 = 60.0;
    double bw2 = 90.0;
    double bw3 = 130.0;
    double bw4 = 220.0;
    double bw5 = 350.0;
    // allocate BQ filters (5 formants + optional sibilant)
    BQ b[6];
    // initialize with interpolated center frequencies at t=0 (we will interpolate per sample)
    double f1_0 = p1.f1, f2_0 = p1.f2, f3_0 = p1.f3;
    double f1_1 = p2.f1, f2_1 = p2.f2, f3_1 = p2.f3;

    // For safety: if any freq is zero, set small value to avoid NaNs
    if (f1_0 <= 0) f1_0 = 50; if (f2_0 <= 0) f2_0 = 300; if (f3_0 <= 0) f3_0 = 1200;
    if (f1_1 <= 0) f1_1 = f1_0; if (f2_1 <= 0) f2_1 = f2_0; if (f3_1 <= 0) f3_1 = f3_0;

    // initialize BQ states (center freqs will be updated per sample but keep state)
    bq_init(&b[0], f1_0, bw1); bq_init(&b[1], f2_0, bw2); bq_init(&b[2], f3_0, bw3);
    bq_init(&b[3], f1_0 * 2.2, bw4); bq_init(&b[4], f1_0 * 3.5, bw5);
    // sibilant band (high freq)
    bq_init(&b[5], 6000.0, 1200.0);

    for (int i = 0; i < samples; i++) {
        double t = (double)i / samples;
        // interpolate center frequencies and gains
        double f1 = f1_0 * (1.0 - t) + f1_1 * t;
        double f2 = f2_0 * (1.0 - t) + f2_1 * t;
        double f3 = f3_0 * (1.0 - t) + f3_1 * t;
        double g = p1.gain * (1.0 - t) + p2.gain * t;

        // update BQ center freqs (keep state)
        bq_init(&b[0], f1, bw1);
        bq_init(&b[1], f2, bw2);
        bq_init(&b[2], f3, bw3);
        bq_init(&b[3], f1 * 2.0, bw4);
        bq_init(&b[4], f1 * 3.2, bw5);

        // source: voiced -> harmonic-rich, unvoiced -> noise
        double src = p1.voiced ? glottal_source(&phase, pitch) : noise_shaped();

        // special modulation for certain phonemes (nasal/rumble)
        if (p1.f1 == 250 && p1.f2 == 1200) src *= (0.7 + 0.3 * sin(2 * PI * 20.0 * i / SR));

        // pre-emphasis
        double in_pe = src - PRE_EMPH * prev_in; prev_in = src;

        // process through formant filters
        double y = 0.0;
        y += bq_process(&b[0], in_pe);
        y += bq_process(&b[1], in_pe);
        y += bq_process(&b[2], in_pe);
        y += 0.6 * bq_process(&b[3], in_pe);
        y += 0.4 * bq_process(&b[4], in_pe);

        // add sibilant energy for fricatives / sibilants
        if (p1.type == 1 || p1.type == 3) {
            double s = bq_process(&b[5], in_pe) * 0.8;
            // highpass-ish boost
            y += s;
        }

        // envelope
        double env = (t < 0.1) ? t / 0.1 : (t > 0.9 ? (1.0 - t) / 0.1 : 1.0);
        if (p1.type == 2) { if (t < 0.15) y = 0; else if (t < 0.25) env = 1.0; else env *= 0.3; }

        // final sample
        double samp = y * env * g * 16000.0;
        if (samp > 32767.0) samp = 32767.0;
        if (samp < -32768.0) samp = -32768.0;
        buf[i] = (int16_t)samp;
    }

    normalize_rms(buf, samples, TARGET_RMS);

    // write in chunks to ALSA (in case samples large)
    int written = 0;
    while (written < samples) {
        int to_write = samples - written;
        int ret = snd_pcm_writei(h, buf + written, to_write);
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
    snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, SR, 1, 500000);

    init_map(); srand((unsigned)time(NULL));

    char line[2048];
    printf("Text: ");
    if (!fgets(line, sizeof(line), stdin)) return 0;

    // iterate over UTF-8 characters and words
    const char *p = line;
    // split by whitespace into words (we'll copy words into a buffer)
    char wordbuf[512];
    int wb = 0;
    while (*p) {
        // treat ASCII whitespace as separators
        if ((unsigned char)*p <= 32) {
            if (wb > 0) {
                wordbuf[wb] = 0;
                // process word
                // determine mode by last char
                int len = strlen(wordbuf);
                int mode = 0;
                if (len > 0) {
                    char last = wordbuf[len-1];
                    if (last == '?') mode = 1;
                    else if (last == '.') mode = 0;
                }
                // iterate through UTF-8 characters in word
                const char *wp = wordbuf;
                int char_index = 0;
                while (*wp) {
                    const char *wp_start = wp;
                    unsigned int cp = next_utf8(&wp);
                    if (cp == 0) break;
                    int found_syll = 0;
                    // try to match syllables (case-insensitive) at this byte position
                    // For simplicity, match using strstr on lowercase ASCII only
                    // We'll also handle common German umlauts by mapping codepoints
                    // Build a small substring from current position
                    // Convert remaining bytes to lowercase ASCII approximation
                    char rem[256]; int ri = 0;
                    const char *tmp = wp_start;
                    // copy up to 10 bytes for matching
                    for (int k = 0; k < 20 && *tmp; k++) {
                        rem[ri++] = tolower((unsigned char)*tmp);
                        tmp++;
                    }
                    rem[ri] = 0;
                    // check syll_table entries
                    for (int s = 0; s < (int)(sizeof(syll_table)/sizeof(SyllEntry)); s++) {
                        int slen = strlen(syll_table[s].str);
                        // case-insensitive compare with rem
                        if (slen > 0 && strncasecmp(rem, syll_table[s].str, slen) == 0) {
                            // play onset->nucleus and nucleus->coda
                            play_ph(h, syll_table[s].onset, syll_table[s].nucleus, 0.12, mode, (float)char_index / (float)len);
                            play_ph(h, syll_table[s].nucleus, syll_table[s].coda, 0.15, mode, (float)char_index / (float)len);
                            // advance wp_start by slen bytes (approx)
                            // naive: advance original pointer by slen bytes
                            // find pointer slen ASCII chars ahead
                            const char *adv = wp_start;
                            int advcount = 0;
                            while (*adv && advcount < slen) { next_utf8(&adv); advcount++; }
                            wp = adv;
                            found_syll = 1;
                            break;
                        }
                    }
                    if (found_syll) { char_index++; continue; }

                    // map codepoint to phoneme key
                    int key = 0;
                    // ASCII letters
                    if (cp < 128) {
                        char c = toupper((char)cp);
                        key = (unsigned char)c;
                    } else {
                        // German umlauts and ß
                        if (cp == 0x00C4 || cp == 0x00E4) key = '['; // Ä/ä
                        else if (cp == 0x00D6 || cp == 0x00F6) key = '\\'; // Ö/ö
                        else if (cp == 0x00DC || cp == 0x00FC) key = ']'; // Ü/ü
                        else if (cp == 0x00DF) key = 'S'; // ß -> sibilant-ish
                        else {
                            // fallback: map to uppercase ASCII if possible, else default
                            key = (unsigned char)'A';
                        }
                    }
                    if ((unsigned)key < 256) {
                        Ph ph = map_ph[key];
                        play_ph(h, ph, ph, 0.12, mode, (float)char_index / (float)len);
                    }
                    char_index++;
                } // end iterate chars in word

                // short pause between words
                int16_t pause[800] = {0};
                snd_pcm_writei(h, pause, 800);

                wb = 0;
            }
            p++;
            continue;
        }
        // copy byte into wordbuf (preserve UTF-8 bytes)
        if (wb < (int)sizeof(wordbuf)-1) wordbuf[wb++] = *p;
        p++;
    }

    snd_pcm_drain(h); snd_pcm_close(h);
    return 0;
}
