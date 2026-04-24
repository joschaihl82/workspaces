// tts.c
// Komplette TTS-Synthese mit Formanten, Konsonantenverbesserungen und Overlap-Add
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
#define MAX_OVERLAP_MS 120

typedef struct { double f1, f2, f3; int voiced; int type; double gain; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;
typedef struct { const char *str; Ph onset; Ph nucleus; Ph coda; int stress; } SyllEntry;

static Ph map_ph[256];
static int16_t *prev_tail = NULL;
static int prev_tail_len = 0;

// BQ filter helpers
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
void bq_set_freq(BQ *b, double freq, double bw) {
    b->f = freq;
    b->bw = bw;
    if (freq <= 0.0) {
        b->r = 0.0;
        b->theta = 0.0;
    } else {
        b->r = exp(-PI * bw / SR);
        b->theta = 2.0 * PI * freq / SR;
    }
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
    *pp += 1;
    return 0;
}

// harmonic-rich glottal source (sum of harmonics)
double glottal_source(double *phase, double f0) {
    double out = 0.0;
    *phase += f0 / SR;
    if (*phase >= 1.0) *phase -= 1.0;
    double base = 2.0 * PI * (*phase);
    int maxh = (int)fmax(6, 40.0 / (f0 / 100.0));
    if (maxh > 20) maxh = 20;
    for (int n = 1; n <= maxh; n++) {
        double amp = 1.0 / n;
        out += amp * sin(n * base);
    }
    out *= 0.6;
    return out;
}

double noise_shaped() {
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

// apply attack/release envelope in-place
static void apply_env(int16_t *buf, int samples, int sr, double attack_ms, double release_ms) {
    int atk = (int)(attack_ms * sr / 1000.0);
    int rel = (int)(release_ms * sr / 1000.0);
    if (atk < 1) atk = 1;
    if (rel < 1) rel = 1;
    for (int i = 0; i < samples; ++i) {
        double env = 1.0;
        if (i < atk) env = (double)i / atk;
        else if (i >= samples - rel) env = (double)(samples - i - 1) / rel;
        if (env < 0.0) env = 0.0;
        buf[i] = (int16_t)(buf[i] * env);
    }
}

// syllable table (plausible onsets/codas ergänzt)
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

// map_ph: erweiterte Zuordnungen
void init_map() {
    for (int i = 0; i < 256; i++) map_ph[i] = (Ph){500, 1500, 2500, 1, 0, 0.5};
    map_ph['A'] = (Ph){750, 1200, 2600, 1, 0, 1.0};
    map_ph['B'] = (Ph){200, 800, 2200, 1, 2, 0.35};
    map_ph['C'] = (Ph){600, 1400, 2600, 0, 1, 0.35};
    map_ph['D'] = (Ph){300, 1600, 2600, 1, 2, 0.35};
    map_ph['E'] = (Ph){500, 1700, 2500, 1, 0, 0.9};
    map_ph['F'] = (Ph){3000, 4000, 6000, 0, 1, 0.18};
    map_ph['G'] = (Ph){250, 1200, 2400, 1, 2, 0.4};
    map_ph['H'] = (Ph){1500, 3000, 5000, 0, 1, 0.28};
    map_ph['I'] = (Ph){300, 2200, 3000, 1, 0, 0.8};
    map_ph['J'] = (Ph){2500, 3500, 5000, 0, 1, 0.22};
    map_ph['K'] = (Ph){1500, 3000, 5000, 0, 2, 0.45};
    map_ph['L'] = (Ph){350, 1100, 2600, 1, 0, 0.6};
    map_ph['M'] = (Ph){250, 600, 2400, 1, 3, 0.55};
    map_ph['N'] = (Ph){250, 1500, 2600, 1, 3, 0.5};
    map_ph['O'] = (Ph){400, 800, 2600, 1, 0, 0.9};
    map_ph['P'] = (Ph){800, 1500, 3000, 0, 2, 0.45};
    map_ph['Q'] = (Ph){600, 1600, 3000, 0, 2, 0.35};
    map_ph['R'] = (Ph){250, 1200, 2400, 1, 0, 0.5};
    map_ph['S'] = (Ph){4000, 6000, 8000, 0, 1, 0.25};
    map_ph['T'] = (Ph){3000, 5000, 7000, 0, 2, 0.45};
    map_ph['U'] = (Ph){350, 600, 2700, 1, 0, 0.8};
    map_ph['V'] = (Ph){1200, 2500, 4000, 0, 1, 0.28};
    map_ph['W'] = (Ph){500, 1400, 2600, 1, 0, 0.6};
    map_ph['X'] = (Ph){3000, 5000, 8000, 0, 1, 0.22};
    map_ph['Y'] = (Ph){400, 2000, 3000, 1, 0, 0.5};
    map_ph['Z'] = (Ph){2500, 4000, 6000, 0, 1, 0.22};
    map_ph['['] = (Ph){600, 1600, 2400, 1, 0, 0.9}; // Ä/ä
    map_ph['\\'] = (Ph){450, 1400, 2300, 1, 0, 0.8}; // Ö/ö
    map_ph[']'] = (Ph){300, 1500, 2200, 1, 0, 0.7}; // Ü/ü
}

// play_ph: erzeugt phonem, wendet Envelope an und macht Overlap-Add mit prev_tail
void play_ph(snd_pcm_t *h, Ph p1, Ph p2, double dur, int mode, float t_sent) {
    int samples = (int)((dur / SPEED_FACTOR) * SR);
    if (samples <= 0) return;
    int16_t *buf = malloc(samples * sizeof(int16_t));
    if (!buf) return;

    // Synthesis setup
    double phase = 0.0, prev_in = 0.0;
    double pitch = PITCH_BASE;
    if (mode == 1 && t_sent > 0.7) pitch *= (1.0 + (t_sent - 0.7) * 0.8);
    else if (mode == 0) pitch *= (1.0 - t_sent * 0.15);

    double bw1 = 60.0, bw2 = 90.0, bw3 = 130.0, bw4 = 220.0, bw5 = 350.0;
    BQ b[6];

    double f1_0 = p1.f1 > 0 ? p1.f1 : 50;
    double f2_0 = p1.f2 > 0 ? p1.f2 : 300;
    double f3_0 = p1.f3 > 0 ? p1.f3 : 1200;
    double f1_1 = p2.f1 > 0 ? p2.f1 : f1_0;
    double f2_1 = p2.f2 > 0 ? p2.f2 : f2_0;
    double f3_1 = p2.f3 > 0 ? p2.f3 : f3_0;

    bq_init(&b[0], f1_0, bw1); bq_init(&b[1], f2_0, bw2); bq_init(&b[2], f3_0, bw3);
    bq_init(&b[3], f1_0 * 2.0, bw4); bq_init(&b[4], f1_0 * 3.2, bw5);
    bq_init(&b[5], 6000.0, 1200.0);

    for (int i = 0; i < samples; i++) {
        double t = (double)i / samples;
        double f1 = f1_0 * (1.0 - t) + f1_1 * t;
        double f2 = f2_0 * (1.0 - t) + f2_1 * t;
        double f3 = f3_0 * (1.0 - t) + f3_1 * t;
        double g = p1.gain * (1.0 - t) + p2.gain * t;

        double bw1_loc = bw1, bw2_loc = bw2, bw3_loc = bw3;
        double sibil_gain = 0.0;
        double pre_emph_local = PRE_EMPH;
        double consonant_gain_boost = 1.0;

        if (p1.type == 1) { // fricative
            bw1_loc *= 0.6; bw2_loc *= 0.7; bw3_loc *= 0.8;
            sibil_gain = 1.2;
            pre_emph_local = 0.99;
            consonant_gain_boost = 1.6;
        } else if (p1.type == 2) { // plosive
            bw1_loc *= 0.8; bw2_loc *= 0.9; bw3_loc *= 1.0;
            sibil_gain = 0.6;
            pre_emph_local = 0.995;
            consonant_gain_boost = 1.8;
        } else if (p1.type == 3) { // nasal
            bw1_loc *= 0.9; bw2_loc *= 1.2; bw3_loc *= 1.5;
            sibil_gain = 0.2;
            pre_emph_local = 0.95;
            consonant_gain_boost = 1.1;
            f1 *= 0.9;
        }

        bq_set_freq(&b[0], f1, bw1_loc);
        bq_set_freq(&b[1], f2, bw2_loc);
        bq_set_freq(&b[2], f3, bw3_loc);
        bq_set_freq(&b[3], f1 * 2.0, bw4);
        bq_set_freq(&b[4], f1 * 3.2, bw5);
        double sibil_bw = (p1.type == 1) ? 800.0 : 1200.0;
        bq_set_freq(&b[5], 6000.0, sibil_bw);

        double src = p1.voiced ? glottal_source(&phase, pitch) : noise_shaped();

        double burst = 0.0;
        if (p1.type == 2) {
            double burst_dur = 0.03;
            if (t < burst_dur) {
                double noise = ((rand() / (double)RAND_MAX) * 2.0 - 1.0);
                double click = sin(2.0 * PI * 3000.0 * i / SR) * exp(-t * 200.0);
                burst = (noise * 1.0 + click * 0.6) * (1.0 - t / burst_dur);
            }
            if (t > 0.03 && t < 0.12) {
                src += noise_shaped() * 0.6 * (1.0 - (t - 0.03) / 0.09);
            }
        }

        double in_pe = (src + burst) - pre_emph_local * prev_in;
        prev_in = src;

        double y = 0.0;
        y += bq_process(&b[0], in_pe);
        y += bq_process(&b[1], in_pe);
        y += bq_process(&b[2], in_pe);
        y += 0.6 * bq_process(&b[3], in_pe);
        y += 0.4 * bq_process(&b[4], in_pe);

        double s = bq_process(&b[5], in_pe) * sibil_gain;
        if (p1.type == 1) y += s * 1.4; else y += s * 0.6;

        double env;
        if (p1.type == 1 || p1.type == 2) {
            double atk = 0.01, rel = 0.06;
            if (t < atk) env = t / atk;
            else if (t > 1.0 - rel) env = (1.0 - t) / rel;
            else env = 1.0;
        } else {
            env = (t < 0.1) ? t / 0.1 : (t > 0.9 ? (1.0 - t) / 0.1 : 1.0);
        }

        if (p1.type == 2 && t < 0.02) y *= 0.02;

        double samp = y * env * g * 16000.0 * consonant_gain_boost;
        if (samp > 32767.0) samp = 32767.0;
        if (samp < -32768.0) samp = -32768.0;
        buf[i] = (int16_t)samp;
    }

    // Determine envelope/overlap durations
    double attack_ms = 40.0, release_ms = 40.0, overlap_ms = 50.0;
    if (p1.type == 1) { attack_ms = 25.0; release_ms = 30.0; overlap_ms = 50.0; }
    else if (p1.type == 2) { attack_ms = 8.0; release_ms = 25.0; overlap_ms = 30.0; }
    else if (p1.type == 3) { attack_ms = 35.0; release_ms = 40.0; overlap_ms = 45.0; }
    if (overlap_ms > MAX_OVERLAP_MS) overlap_ms = MAX_OVERLAP_MS;
    int overlap_samples = (int)(overlap_ms * SR / 1000.0);
    if (overlap_samples > samples) overlap_samples = samples;

    apply_env(buf, samples, SR, attack_ms, release_ms);
    normalize_rms(buf, samples, TARGET_RMS);

    // Overlap-add with prev_tail
    if (prev_tail_len > 0 && overlap_samples > 0) {
        int mix_len = overlap_samples;
        if (mix_len > prev_tail_len) mix_len = prev_tail_len;

        // create a combined buffer: first mix_len samples are crossfaded, then remaining samples
        int combined_len = mix_len + (samples - mix_len);
        int16_t *combined = malloc(combined_len * sizeof(int16_t));
        if (!combined) {
            // fallback: write prev_tail then current buffer
            int written = 0;
            while (written < prev_tail_len) {
                int ret = snd_pcm_writei(h, prev_tail + written, prev_tail_len - written);
                if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
                if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
                written += ret;
            }
            written = 0;
            while (written < samples) {
                int ret = snd_pcm_writei(h, buf + written, samples - written);
                if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
                if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
                written += ret;
            }
            free(buf);
            free(prev_tail); prev_tail = NULL; prev_tail_len = 0;
            return;
        }

        // crossfade
        for (int i = 0; i < mix_len; ++i) {
            double a_prev = 1.0 - (double)i / (double)mix_len;
            double a_cur  = (double)i / (double)mix_len;
            int val = (int)(prev_tail[i] * a_prev + buf[i] * a_cur);
            if (val > 32767) val = 32767; if (val < -32768) val = -32768;
            combined[i] = (int16_t)val;
        }
        // copy remainder of current buffer
        for (int i = mix_len; i < combined_len; ++i) combined[i] = buf[i];

        // write combined buffer
        int written = 0;
        while (written < combined_len) {
            int ret = snd_pcm_writei(h, combined + written, combined_len - written);
            if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
            if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
            written += ret;
        }
        free(combined);
    } else {
        // no prev tail: write whole buffer
        int written = 0;
        while (written < samples) {
            int ret = snd_pcm_writei(h, buf + written, samples - written);
            if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
            if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
            written += ret;
        }
    }

    // store tail of current buffer for next phoneme
    if (prev_tail) { free(prev_tail); prev_tail = NULL; prev_tail_len = 0; }
    int tail_samples = overlap_samples;
    if (tail_samples > 0) {
        prev_tail = malloc(tail_samples * sizeof(int16_t));
        if (prev_tail) {
            for (int i = 0; i < tail_samples; ++i) {
                prev_tail[i] = buf[samples - tail_samples + i];
            }
            prev_tail_len = tail_samples;
        } else prev_tail_len = 0;
    } else prev_tail_len = 0;

    free(buf);
}

// main: liest Text, zerlegt in Wörter/Silben/Zeichen und spielt Phoneme
int main() {
    snd_pcm_t *h;
    int err = snd_pcm_open(&h, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) { fprintf(stderr, "Cannot open audio device: %s\n", snd_strerror(err)); return 1; }
    snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, SR, 1, 500000);

    init_map(); srand((unsigned)time(NULL));

    char line[4096];
    printf("Text: ");
    if (!fgets(line, sizeof(line), stdin)) return 0;

    const char *p = line;
    char wordbuf[1024];
    int wb = 0;
    while (*p) {
        if ((unsigned char)*p <= 32) {
            if (wb > 0) {
                wordbuf[wb] = 0;
                int len = strlen(wordbuf);
                int mode = 0;
                if (len > 0) {
                    char last = wordbuf[len-1];
                    if (last == '?') mode = 1;
                    else if (last == '.') mode = 0;
                }
                const char *wp = wordbuf;
                int char_index = 0;
                while (*wp) {
                    const char *wp_start = wp;
                    unsigned int cp = next_utf8(&wp);
                    if (cp == 0) break;
                    int found_syll = 0;
                    // build lowercase ASCII approximation for matching
                    char rem[256]; int ri = 0;
                    const char *tmp = wp_start;
                    for (int k = 0; k < 20 && *tmp; k++) { rem[ri++] = tolower((unsigned char)*tmp); tmp++; }
                    rem[ri] = 0;
                    for (int s = 0; s < (int)(sizeof(syll_table)/sizeof(SyllEntry)); s++) {
                        int slen = strlen(syll_table[s].str);
                        if (slen > 0 && strncasecmp(rem, syll_table[s].str, slen) == 0) {
                            play_ph(h, syll_table[s].onset, syll_table[s].nucleus, 0.12, mode, (float)char_index / (float)len);
                            play_ph(h, syll_table[s].nucleus, syll_table[s].coda, 0.15, mode, (float)char_index / (float)len);
                            const char *adv = wp_start;
                            int advcount = 0;
                            while (*adv && advcount < slen) { next_utf8(&adv); advcount++; }
                            wp = adv;
                            found_syll = 1;
                            break;
                        }
                    }
                    if (found_syll) { char_index++; continue; }

                    int key = 0;
                    if (cp < 128) {
                        char c = toupper((char)cp);
                        key = (unsigned char)c;
                    } else {
                        if (cp == 0x00C4 || cp == 0x00E4) key = '[';
                        else if (cp == 0x00D6 || cp == 0x00F6) key = '\\';
                        else if (cp == 0x00DC || cp == 0x00FC) key = ']';
                        else if (cp == 0x00DF) key = 'S';
                        else key = (unsigned char)'A';
                    }
                    if ((unsigned)key < 256) {
                        Ph ph = map_ph[key];
                        play_ph(h, ph, ph, 0.12, mode, (float)char_index / (float)len);
                    }
                    char_index++;
                }
                // short pause between words
                int16_t pause[800] = {0};
                snd_pcm_writei(h, pause, 800);
                wb = 0;
            }
            p++;
            continue;
        }
        if (wb < (int)sizeof(wordbuf)-1) wordbuf[wb++] = *p;
        p++;
    }

    // flush any remaining tail
    if (prev_tail_len > 0 && prev_tail) {
        int written = 0;
        while (written < prev_tail_len) {
            int ret = snd_pcm_writei(h, prev_tail + written, prev_tail_len - written);
            if (ret == -EPIPE) { snd_pcm_prepare(h); continue; }
            if (ret < 0) { fprintf(stderr, "ALSA write error: %s\n", snd_strerror(ret)); break; }
            written += ret;
        }
        free(prev_tail); prev_tail = NULL; prev_tail_len = 0;
    }

    snd_pcm_drain(h); snd_pcm_close(h);
    return 0;
}
