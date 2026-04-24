/*
 eng2tts.c
 Simple prototype TTS: text file -> syllabify -> rule-based phoneme mapping -> formant synthesis -> WAV output
 - No external dictionaries or libraries (only math.h).
 - Produces 16-bit PCM WAV.
 - Compile: gcc -std=c11 -O2 -lm -o eng2tts eng2tts.c
 - Run: ./eng2tts input.txt output.wav
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

/* Audio parameters */
#define SR 22050
#define CHANNELS 1
#define BITS 16

/* Basic dynamic buffer helpers */
static void *xrealloc(void *p, size_t s) { void *q = realloc(p, s); if (!q) { perror("realloc"); exit(1); } return q; }
static char *xstrdup(const char *s) { char *r = strdup(s); if (!r) { perror("strdup"); exit(1); } return r; }

/* --- Syllabification & grapheme rules (adapted from earlier) --- */

typedef struct { const char *pat; const char *ipa; } Rule;

/* Multi-letter patterns (longest-first) */
static const Rule DIGRAPHS[] = {
    {"ough", "oʊ"}, {"eigh", "eɪ"}, {"igh", "aɪ"}, {"eau", "oʊ"},
    {"ph", "f"}, {"th", "θ"}, {"sh", "ʃ"}, {"ch", "tʃ"},
    {"ng", "ŋ"}, {"qu", "kw"}, {"ck", "k"}, {"wr", "ɹ"},
    {"wh", "w"}, {"ea", "i"}, {"ee", "i"}, {"oo", "u"},
    {"oa", "oʊ"}, {"ow", "aʊ"}, {"oi", "ɔɪ"}, {"oy", "ɔɪ"},
    {"au", "ɔ"}, {"aw", "ɔ"}, {NULL, NULL}
};

/* Single-letter fallback mapping (to simple IPA-ish characters) */
static const Rule LETTERS[] = {
    {"a", "æ"}, {"b", "b"}, {"c", "k"}, {"d", "d"}, {"e", "ɛ"},
    {"f", "f"}, {"g", "ɡ"}, {"h", "h"}, {"i", "ɪ"}, {"j", "dʒ"},
    {"k", "k"}, {"l", "l"}, {"m", "m"}, {"n", "n"}, {"o", "ɑ"},
    {"p", "p"}, {"q", "k"}, {"r", "ɹ"}, {"s", "s"}, {"t", "t"},
    {"u", "ʌ"}, {"v", "v"}, {"w", "w"}, {"x", "ks"}, {"y", "j"},
    {"z", "z"}, {NULL, NULL}
};

static int is_vowel_char(char c) {
    c = (char)tolower((unsigned char)c);
    return c=='a' || c=='e' || c=='i' || c=='o' || c=='u' || c=='y';
}

static int match_pattern_at(const char *src, int i, const char *pat) {
    size_t plen = strlen(pat);
    for (size_t k = 0; k < plen; ++k) {
        char sc = src[i + k];
        if (sc == '\0') return 0;
        if (tolower((unsigned char)sc) != tolower((unsigned char)pat[k])) return 0;
    }
    return 1;
}

/* Convert a core word (lowercase) into an array of syllable strings (NULL-terminated) */
static char **syllabify(const char *word) {
    int L = (int)strlen(word);
    char **sy = malloc(sizeof(char*) * (L + 2));
    int sidx = 0;
    int i = 0;
    while (i < L) {
        int vpos = -1;
        for (int j = i; j < L; ++j) if (is_vowel_char(word[j])) { vpos = j; break; }
        if (vpos == -1) {
            int rem = L - i;
            char *part = malloc(rem + 1);
            memcpy(part, word + i, rem);
            part[rem] = '\0';
            sy[sidx++] = part;
            break;
        }
        int onset_start = i;
        int nucleus = vpos;
        int next_v = -1;
        for (int j = nucleus + 1; j < L; ++j) if (is_vowel_char(word[j])) { next_v = j; break; }
        int coda_end;
        if (next_v == -1) coda_end = L;
        else {
            int between = next_v - (nucleus + 1);
            if (between <= 0) coda_end = nucleus + 1;
            else if (between == 1) coda_end = nucleus + 1;
            else coda_end = nucleus + 1 + (between - 1);
        }
        int part_len = coda_end - onset_start;
        if (part_len <= 0) part_len = 1;
        char *part = malloc(part_len + 1);
        memcpy(part, word + onset_start, part_len);
        part[part_len] = '\0';
        sy[sidx++] = part;
        i = coda_end;
    }
    sy[sidx] = NULL;
    return sy;
}

/* Convert a syllable string into an IPA-like string using digraphs then letters */
static char *syllable_to_ipa(const char *syl) {
    size_t outlen = 0;
    char *out = malloc(1); out[0] = '\0';
    int i = 0, L = (int)strlen(syl);
    while (i < L) {
        int matched = 0;
        for (const Rule *r = DIGRAPHS; r->pat; ++r) {
            size_t plen = strlen(r->pat);
            if (i + (int)plen <= L && match_pattern_at(syl, i, r->pat)) {
                out = xrealloc(out, outlen + strlen(r->ipa) + 1);
                memcpy(out + outlen, r->ipa, strlen(r->ipa));
                outlen += strlen(r->ipa);
                out[outlen] = '\0';
                i += (int)plen;
                matched = 1;
                break;
            }
        }
        if (matched) continue;
        char ch = syl[i];
        int found = 0;
        for (const Rule *r = LETTERS; r->pat; ++r) {
            if (r->pat[0] == (char)tolower((unsigned char)ch)) {
                out = xrealloc(out, outlen + strlen(r->ipa) + 1);
                memcpy(out + outlen, r->ipa, strlen(r->ipa));
                outlen += strlen(r->ipa);
                out[outlen] = '\0';
                found = 1;
                break;
            }
        }
        if (!found) {
            out = xrealloc(out, outlen + 2);
            out[outlen++] = ch;
            out[outlen] = '\0';
        }
        ++i;
    }
    return out;
}

/* Tokenize input line into tokens separated by whitespace (preserve punctuation inside tokens) */
static char **tokenize_line(const char *line, int *count) {
    char *copy = xstrdup(line);
    int cap = 16;
    char **arr = malloc(sizeof(char*) * cap);
    int n = 0;
    char *saveptr = NULL;
    char *tok = strtok_r(copy, " \t", &saveptr);
    while (tok) {
        if (n >= cap) { cap *= 2; arr = xrealloc(arr, sizeof(char*) * cap); }
        arr[n++] = xstrdup(tok);
        tok = strtok_r(NULL, " \t", &saveptr);
    }
    free(copy);
    arr = xrealloc(arr, sizeof(char*) * (n + 1));
    arr[n] = NULL;
    *count = n;
    return arr;
}

/* --- Phoneme mapping (very small set) --- */

/* We'll map IPA-like substrings to a small phoneme enum */
typedef enum {
    P_VOW_A, P_VOW_E, P_VOW_I, P_VOW_O, P_VOW_U, /* vowels */
    P_CONS_B, P_CONS_D, P_CONS_G, P_CONS_K, P_CONS_T, P_CONS_P,
    P_CONS_M, P_CONS_N, P_CONS_NG, P_CONS_F, P_CONS_V,
    P_CONS_S, P_CONS_SH, P_CONS_TH, P_CONS_CH, P_CONS_J,
    P_CONS_R, P_CONS_L, P_CONS_W, P_CONS_Y, P_CONS_Z,
    P_SIL, P_UNKNOWN
} Ph;

typedef struct { const char *pat; Ph ph; } MapEntry;

/* Note: patterns are byte sequences (UTF-8 for IPA symbols). Longest matches should be tried first. */
static const MapEntry PHMAP[] = {
    {"tʃ", P_CONS_CH}, {"dʒ", P_CONS_J}, {"aɪ", P_VOW_A}, {"eɪ", P_VOW_E}, {"oʊ", P_VOW_O},
    {"ɔɪ", P_VOW_O}, {"aʊ", P_VOW_A},
    {"æ", P_VOW_A}, {"ɛ", P_VOW_E}, {"ɪ", P_VOW_I}, {"ɑ", P_VOW_O}, {"ʌ", P_VOW_U}, {"u", P_VOW_U}, {"i", P_VOW_I},
    {"b", P_CONS_B}, {"d", P_CONS_D}, {"ɡ", P_CONS_G}, {"k", P_CONS_K}, {"t", P_CONS_T}, {"p", P_CONS_P},
    {"m", P_CONS_M}, {"n", P_CONS_N}, {"ŋ", P_CONS_NG}, {"f", P_CONS_F}, {"v", P_CONS_V}, {"s", P_CONS_S},
    {"ʃ", P_CONS_SH}, {"θ", P_CONS_TH}, {"ɹ", P_CONS_R}, {"l", P_CONS_L},
    {"w", P_CONS_W}, {"j", P_CONS_Y}, {"ks", P_CONS_K}, {"z", P_CONS_Z},
    {NULL, P_UNKNOWN}
};

/* Map an IPA-like syllable string into a sequence of phonemes (simple left-to-right longest match) */
static Ph *ipa_to_phonemes(const char *ipa, int *out_n) {
    int L = (int)strlen(ipa);
    Ph *seq = malloc(sizeof(Ph) * (L + 4));
    int n = 0;
    int i = 0;
    while (i < L) {
        int matched = 0;
        /* try longest patterns first (up to 3 bytes; some IPA symbols are multi-byte) */
        for (int plen = 3; plen >= 1; --plen) {
            if (i + plen > L) continue;
            char tmp[8] = {0};
            memcpy(tmp, ipa + i, plen);
            /* try to match in PHMAP */
            for (const MapEntry *m = PHMAP; m->pat; ++m) {
                if (strcmp(m->pat, tmp) == 0) {
                    seq[n++] = m->ph;
                    i += plen;
                    matched = 1;
                    break;
                }
            }
            if (matched) break;
        }
        if (!matched) {
            /* unknown byte sequence: skip one byte and insert silence marker */
            seq[n++] = P_SIL;
            ++i;
        }
    }
    *out_n = n;
    return seq;
}

/* --- Synthesis primitives --- */

/* Envelope: linear attack-decay-sustain-release (simplified) */
static void apply_envelope(float *buf, int start, int len, float peak, float sr, float dur_s) {
    int attack = (int)(0.02f * sr); if (attack > len/4) attack = len/4;
    int release = (int)(0.03f * sr); if (release > len/3) release = len/3;
    for (int i = 0; i < len; ++i) {
        float env = 1.0f;
        if (i < attack) env = (float)i / (float)attack;
        else if (i > len - release) env = (float)(len - i) / (float)release;
        buf[start + i] *= env * peak;
    }
}

/* Add sine wave at frequency f (Hz) to buffer */
static void add_sine(float *buf, int start, int len, float sr, float f, float amp, float phase0) {
    float phase = phase0;
    float inc = 2.0f * M_PI * f / sr;
    for (int i = 0; i < len; ++i) {
        buf[start + i] += amp * sinf(phase);
        phase += inc;
        if (phase > 2.0f * M_PI) phase -= 2.0f * M_PI;
    }
}

/* Add noise burst (white) */
static void add_noise(float *buf, int start, int len, float amp) {
    for (int i = 0; i < len; ++i) {
        float r = ((float)rand() / (float)RAND_MAX) * 2.0f - 1.0f;
        buf[start + i] += amp * r;
    }
}

/* Simple one-pole lowpass filter in-place */
static void lowpass(float *buf, int start, int len, float sr, float cutoff) {
    float RC = 1.0f / (2.0f * M_PI * cutoff);
    float dt = 1.0f / sr;
    float alpha = dt / (RC + dt);
    float y = 0.0f;
    for (int i = 0; i < len; ++i) {
        y = y + alpha * (buf[start + i] - y);
        buf[start + i] = y;
    }
}

/* --- Phoneme synthesis: produce samples for a single phoneme into buffer at position start --- */

/* Vowel formant tables (approx US) for classes: A (æ/aɪ/aʊ), E (eɪ/ɛ), I (ɪ/i), O (oʊ/ɑ), U (u/ʌ) */
typedef struct { float f1, f2, f3; } Formant;
static const Formant FORMANTS[] = {
    {650, 1700, 2500}, /* P_VOW_A (æ / aɪ) */
    {500, 1700, 2500}, /* P_VOW_E (eɪ / ɛ) */
    {400, 2000, 2600}, /* P_VOW_I (ɪ / i) */
    {600, 1000, 2400}, /* P_VOW_O (oʊ / ɑ) */
    {350, 900, 2200}   /* P_VOW_U (u / ʌ) */
};

static int synth_phoneme(Ph ph, float *buf, int start, int sr, float duration_s, float pitch_hz) {
    int len = (int)(duration_s * sr);
    if (len <= 0) return 0;
    for (int i = 0; i < len; ++i) buf[start + i] = 0.0f;

    if (ph >= P_VOW_A && ph <= P_VOW_U) {
        Formant fm = FORMANTS[ph - P_VOW_A];
        int nharm = 6;
        for (int h = 1; h <= nharm; ++h) {
            float harm_amp = 1.0f / h;
            add_sine(buf, start, len, sr, fm.f1, 0.6f * harm_amp, 0.0f);
            add_sine(buf, start, len, sr, fm.f2, 0.35f * harm_amp, 0.3f);
            add_sine(buf, start, len, sr, fm.f3, 0.15f * harm_amp, 0.6f);
        }
        lowpass(buf, start, len, sr, 5000.0f);
        apply_envelope(buf, start, len, 0.9f, sr, duration_s);
    } else {
        switch (ph) {
            case P_CONS_M:
            case P_CONS_N:
            case P_CONS_NG: {
                add_sine(buf, start, len, sr, 200.0f, 0.6f, 0.0f);
                add_sine(buf, start, len, sr, 600.0f, 0.3f, 1.0f);
                lowpass(buf, start, len, sr, 1200.0f);
                apply_envelope(buf, start, len, 0.7f, sr, duration_s);
                break;
            }
            case P_CONS_B:
            case P_CONS_P:
            case P_CONS_D:
            case P_CONS_T:
            case P_CONS_K:
            case P_CONS_G: {
                int burst = (int)(0.02f * sr);
                if (burst > len) burst = len;
                add_noise(buf, start, burst, 0.9f);
                lowpass(buf, start, burst, sr, 4000.0f);
                apply_envelope(buf, start, burst, 1.0f, sr, (float)burst/sr);
                if (len > burst) {
                    add_sine(buf, start + burst, len - burst, sr, 150.0f, 0.3f, 0.0f);
                    lowpass(buf, start + burst, len - burst, sr, 1200.0f);
                    apply_envelope(buf, start + burst, len - burst, 0.5f, sr, (float)(len-burst)/sr);
                }
                break;
            }
            case P_CONS_S:
            case P_CONS_SH:
            case P_CONS_F:
            case P_CONS_TH:
            case P_CONS_V:
            case P_CONS_Z:
            case P_CONS_J:
            case P_CONS_CH: {
                add_noise(buf, start, len, 0.8f);
                if (ph == P_CONS_SH) lowpass(buf, start, len, sr, 3000.0f);
                else if (ph == P_CONS_S || ph == P_CONS_Z) lowpass(buf, start, len, sr, 6000.0f);
                else lowpass(buf, start, len, sr, 4000.0f);
                apply_envelope(buf, start, len, 0.8f, sr, duration_s);
                break;
            }
            case P_CONS_R: {
                add_sine(buf, start, len, sr, 250.0f, 0.5f, 0.0f);
                add_sine(buf, start, len, sr, 800.0f, 0.2f, 1.0f);
                lowpass(buf, start, len, sr, 2500.0f);
                apply_envelope(buf, start, len, 0.6f, sr, duration_s);
                break;
            }
            case P_CONS_L: {
                add_sine(buf, start, len, sr, 300.0f, 0.5f, 0.0f);
                lowpass(buf, start, len, sr, 2000.0f);
                apply_envelope(buf, start, len, 0.6f, sr, duration_s);
                break;
            }
            case P_CONS_W:
            case P_CONS_Y: {
                add_sine(buf, start, len, sr, 200.0f, 0.4f, 0.0f);
                add_sine(buf, start, len, sr, 1000.0f, 0.2f, 0.5f);
                lowpass(buf, start, len, sr, 3000.0f);
                apply_envelope(buf, start, len, 0.5f, sr, duration_s);
                break;
            }
            case P_SIL:
            default:
                break;
        }
    }
    return len;
}

/* --- High-level: convert text -> phoneme sequence with durations and pitch --- */

/* Very simple prosody: default pitch 110 Hz, raise on question mark, short pauses for punctuation */
static float default_pitch = 110.0f;

typedef struct { Ph ph; float dur; float pitch; } PhItem;

/* Convert a token (word) into phoneme items */
static PhItem *token_to_phitems(const char *token, int *out_n) {
    int len = (int)strlen(token);
    int a = 0, b = len - 1;
    while (a <= b && !isalnum((unsigned char)token[a])) ++a;
    while (b >= a && !isalnum((unsigned char)token[b])) --b;
    char core[512] = {0};
    if (a <= b) {
        int corelen = b - a + 1;
        if (corelen >= (int)sizeof(core)) corelen = (int)sizeof(core) - 1;
        memcpy(core, token + a, corelen);
        core[corelen] = '\0';
    } else core[0] = '\0';

    for (int i = 0; core[i]; ++i) core[i] = (char)tolower((unsigned char)core[i]);

    char **sy = syllabify(core);
    PhItem *items = malloc(sizeof(PhItem) * 1024);
    int n = 0;
    for (char **p = sy; *p; ++p) {
        char *ipa = syllable_to_ipa(*p);
        int phn;
        Ph *seq = ipa_to_phonemes(ipa, &phn);
        for (int i = 0; i < phn; ++i) {
            Ph ph = seq[i];
            float dur = 0.06f;
            if (ph >= P_VOW_A && ph <= P_VOW_U) dur = 0.12f;
            else if (ph == P_SIL) dur = 0.02f;
            else dur = 0.06f;
            items[n].ph = ph;
            items[n].dur = dur;
            items[n].pitch = default_pitch;
            n++;
        }
        free(seq);
        free(ipa);
        free(*p);
    }
    free(sy);

    if (len > 0) {
        char last = token[len-1];
        if (last == '.' || last == '!' ) {
            items[n].ph = P_SIL; items[n].dur = 0.18f; items[n].pitch = default_pitch; n++;
        } else if (last == '?') {
            if (n > 0) items[n-1].pitch *= 1.15f;
            items[n].ph = P_SIL; items[n].dur = 0.18f; items[n].pitch = default_pitch; n++;
        } else {
            items[n].ph = P_SIL; items[n].dur = 0.04f; items[n].pitch = default_pitch; n++;
        }
    }

    *out_n = n;
    return items;
}

/* --- WAV writing --- */

static void write_wav_header(FILE *f, int sample_rate, int bits, int channels, int data_bytes) {
    int byte_rate = sample_rate * channels * bits / 8;
    int block_align = channels * bits / 8;
    fwrite("RIFF", 1, 4, f);
    int chunk_size = 36 + data_bytes;
    fwrite(&chunk_size, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    int subchunk1 = 16;
    fwrite(&subchunk1, 4, 1, f);
    short audio_format = 1;
    fwrite(&audio_format, 2, 1, f);
    short num_channels = channels;
    fwrite(&num_channels, 2, 1, f);
    fwrite(&sample_rate, 4, 1, f);
    fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f);
    fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f);
    fwrite(&data_bytes, 4, 1, f);
}

/* --- Main program flow --- */

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s input.txt output.wav\n", argv[0]);
        return 1;
    }
    srand((unsigned)time(NULL));

    FILE *fi = fopen(argv[1], "rb");
    if (!fi) { perror("open input"); return 1; }
    fseek(fi, 0, SEEK_END);
    long fsz = ftell(fi);
    fseek(fi, 0, SEEK_SET);
    char *txt = malloc(fsz + 1);
    if (!txt) { perror("malloc"); return 1; }
    fread(txt, 1, fsz, fi);
    txt[fsz] = '\0';
    fclose(fi);

    int tokc = 0;
    char **toks = tokenize_line(txt, &tokc);

    PhItem *all = malloc(sizeof(PhItem) * 65536);
    int alln = 0;
    for (int i = 0; i < tokc; ++i) {
        int n;
        PhItem *items = token_to_phitems(toks[i], &n);
        for (int j = 0; j < n; ++j) {
            all[alln++] = items[j];
        }
        free(items);
        free(toks[i]);
    }
    free(toks);
    free(txt);

    double total_s = 0.0;
    for (int i = 0; i < alln; ++i) total_s += all[i].dur;
    int total_samples = (int)(total_s * SR) + 1024;

    float *buf = calloc(total_samples, sizeof(float));
    if (!buf) { perror("calloc"); return 1; }
    int pos = 0;
    for (int i = 0; i < alln; ++i) {
        int len = (int)(all[i].dur * SR);
        if (len <= 0) len = 1;
        if (pos + len > total_samples) {
            total_samples = pos + len + 1024;
            buf = xrealloc(buf, sizeof(float) * total_samples);
            for (int k = pos; k < total_samples; ++k) buf[k] = 0.0f;
        }
        synth_phoneme(all[i].ph, buf, pos, SR, all[i].dur, all[i].pitch);
        pos += len;
    }

    int out_samples = pos;
    short *pcm = malloc(sizeof(short) * out_samples);
    float maxv = 1e-9f;
    for (int i = 0; i < out_samples; ++i) if (fabsf(buf[i]) > maxv) maxv = fabsf(buf[i]);
    float norm = 0.9f * 32767.0f / maxv;
    for (int i = 0; i < out_samples; ++i) {
        float v = buf[i] * norm;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        pcm[i] = (short)lrintf(v);
    }

    FILE *fo = fopen(argv[2], "wb");
    if (!fo) { perror("open output"); return 1; }
    int data_bytes = out_samples * CHANNELS * (BITS/8);
    write_wav_header(fo, SR, BITS, CHANNELS, data_bytes);
    fwrite(pcm, sizeof(short), out_samples, fo);
    fclose(fo);

    free(buf);
    free(pcm);
    free(all);

    printf("Wrote %s (%d samples, %.2f s)\n", argv[2], out_samples, (double)out_samples / SR);
    return 0;
}

