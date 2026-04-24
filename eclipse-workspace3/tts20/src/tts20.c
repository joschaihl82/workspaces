/*
 tts_alsa_glottal.c
 Text -> syllable-based IPA-ish -> phoneme mapping -> glottal + bandpass (bq) synthesis -> ALSA playback
 - Uses the synthesis approach from the provided "synth_alsa_fast_vowels_english_optimized.c"
 - UTF-8-aware IPA->phoneme matching (longest-first)
 - Simple syllabification and grapheme rules (no external dictionary)
 - Compile: gcc -std=c11 -O2 -lm -lasound -o tts_alsa_glottal tts_alsa_glottal.c
 - Run:     ./tts_alsa_glottal input.txt
*/

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <alsa/asoundlib.h>

#define SR 32000
#define PI 3.141592653589793

/* Timing / prosody */
#define SPEED_FACTOR 1.8
#define DUR_LETTER_BASE 0.30
#define DUR_VOWEL_MULT 1.05
#define DUR_DIPH_MULT 1.15
#define INTER_LETTER_GAP 0.035
#define INTER_WORD_GAP 0.18
#define PAUSE_COMMA 0.28
#define PAUSE_SEMICOLON 0.40
#define PAUSE_PERIOD 0.60
#define PAUSE_EXCL_QUEST 0.70

/* Synthesis tuning */
static double GLOTTAL_BANDLIMIT = 0.6;
static double PRE_EMPH = 0.97;
static double TARGET_RMS = 0.07;
static double PITCH_BASE = 95.0;      /* male-leaning */
static double PITCH_VARIANCE = 8.0;

/* Simple phoneme struct (formants + voiced flag + type) */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;

/* Biquad resonator state */
typedef struct { double f, bw, r, theta, s1, s2; } BQ;

/* Minimal PHMAP (UTF-8 IPA-like strings -> phoneme classes) */
typedef enum {
    PH_A, PH_E, PH_I, PH_O, PH_U,
    PH_B, PH_D, PH_G, PH_K, PH_T, PH_P,
    PH_M, PH_N, PH_NG, PH_F, PH_V,
    PH_S, PH_SH, PH_TH, PH_CH, PH_J,
    PH_R, PH_L, PH_W, PH_Y, PH_Z,
    PH_SIL, PH_UNKNOWN
} PHID;

typedef struct { const char *pat; PHID id; } PHMAPENTRY;

/* A small mapping of IPA-like sequences to PHID (multi-byte UTF-8 allowed) */
static const PHMAPENTRY PHMAP[] = {
    {"tʃ", PH_CH}, {"dʒ", PH_J}, {"aɪ", PH_A}, {"eɪ", PH_E}, {"oʊ", PH_O},
    {"ɔɪ", PH_O}, {"aʊ", PH_A},
    {"æ", PH_A}, {"ɛ", PH_E}, {"ɪ", PH_I}, {"ɑ", PH_O}, {"ʌ", PH_U}, {"u", PH_U}, {"i", PH_I},
    {"b", PH_B}, {"d", PH_D}, {"ɡ", PH_G}, {"k", PH_K}, {"t", PH_T}, {"p", PH_P},
    {"m", PH_M}, {"n", PH_N}, {"ŋ", PH_NG}, {"f", PH_F}, {"v", PH_V}, {"s", PH_S},
    {"ʃ", PH_SH}, {"θ", PH_TH}, {"ɹ", PH_R}, {"l", PH_L},
    {"w", PH_W}, {"j", PH_Y}, {"ks", PH_K}, {"z", PH_Z},
    {NULL, PH_UNKNOWN}
};

/* Helper: compute max pattern length in bytes */
static int phmap_max_pat_len(void) {
    int max = 0;
    for (const PHMAPENTRY *m = PHMAP; m->pat; ++m) {
        int l = (int)strlen(m->pat);
        if (l > max) max = l;
    }
    return max;
}

/* UTF-8 safe advance */
static int utf8_advance(const char *s, int i, int L) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

/* Map PHID to Ph (formants, voiced, type) */
static Ph ph_from_id(PHID id) {
    switch(id) {
        case PH_A: return (Ph){600,1500,2400,1,0};
        case PH_E: return (Ph){450,1600,2400,1,0};
        case PH_I: return (Ph){350,2000,2600,1,0};
        case PH_O: return (Ph){550,900,2300,1,0};
        case PH_U: return (Ph){300,800,2100,1,0};
        case PH_B: return (Ph){300,900,2400,1,2};
        case PH_D: return (Ph){300,1200,2600,1,2};
        case PH_G: return (Ph){250,800,2200,1,2};
        case PH_K: return (Ph){150,800,2200,0,2};
        case PH_T: return (Ph){3000,5000,7000,0,2};
        case PH_P: return (Ph){300,900,2400,0,2};
        case PH_M: return (Ph){250,600,1200,1,3};
        case PH_N: return (Ph){250,1500,2600,1,3};
        case PH_NG: return (Ph){250,1500,2600,1,3};
        case PH_F: return (Ph){400,2500,4000,0,1};
        case PH_V: return (Ph){400,2500,4000,1,1};
        case PH_S: return (Ph){4000,6000,8000,0,1};
        case PH_SH: return (Ph){1200,2500,3500,0,1};
        case PH_TH: return (Ph){250,2200,3000,0,1};
        case PH_CH: return (Ph){800,2000,3000,0,2};
        case PH_J: return (Ph){350,1800,2800,1,2};
        case PH_R: return (Ph){400,1200,2600,1,0};
        case PH_L: return (Ph){300,1200,2500,1,0};
        case PH_W: return (Ph){300,900,2400,1,0};
        case PH_Y: return (Ph){300,2200,3000,1,0};
        case PH_Z: return (Ph){4000,6000,8000,1,1};
        case PH_SIL: default: return (Ph){0,0,0,0,0};
    }
}

/* IPA-like syllabification & conversion (simple) */
static int is_vowel_char(char c) {
    c = (char)tolower((unsigned char)c);
    return c=='a'||c=='e'||c=='i'||c=='o'||c=='u'||c=='y';
}

/* Simple syllabify: split on vowel nuclei (heuristic) */
static char **syllabify_word(const char *word) {
    int L = (int)strlen(word);
    char **out = malloc((L+2) * sizeof(char*));
    int idx = 0;
    int i = 0;
    while (i < L) {
        int v = -1;
        for (int j = i; j < L; ++j) if (is_vowel_char(word[j])) { v = j; break; }
        if (v == -1) {
            int rem = L - i;
            char *p = malloc(rem+1);
            memcpy(p, word+i, rem); p[rem]=0;
            out[idx++] = p;
            break;
        }
        int next_v = -1;
        for (int j = v+1; j < L; ++j) if (is_vowel_char(word[j])) { next_v = j; break; }
        int coda_end;
        if (next_v == -1) coda_end = L;
        else {
            int between = next_v - (v+1);
            if (between <= 0) coda_end = v+1;
            else if (between == 1) coda_end = v+1;
            else coda_end = v+1 + (between - 1);
        }
        int len = coda_end - i;
        if (len <= 0) len = 1;
        char *p = malloc(len+1);
        memcpy(p, word+i, len); p[len]=0;
        out[idx++] = p;
        i = coda_end;
    }
    out[idx] = NULL;
    return out;
}

/* Convert syllable string -> IPA-like by applying digraphs then letters (simple) */
static char *syl_to_ipa(const char *s) {
    size_t outlen = 0;
    char *out = malloc(1); out[0]=0;
    int L = (int)strlen(s);
    int i = 0;
    while (i < L) {
        int matched = 0;
        /* common digraphs */
        if (i+1 < L) {
            char a = (char)tolower((unsigned char)s[i]);
            char b = (char)tolower((unsigned char)s[i+1]);
            if (a=='t' && b=='h') { out = realloc(out, outlen+4); memcpy(out+outlen,"θ",strlen("θ")); outlen+=strlen("θ"); out[outlen]=0; i+=2; continue; }
            if (a=='s' && b=='h') { out = realloc(out, outlen+4); memcpy(out+outlen,"ʃ",strlen("ʃ")); outlen+=strlen("ʃ"); out[outlen]=0; i+=2; continue; }
            if (a=='c' && b=='h') { out = realloc(out, outlen+4); memcpy(out+outlen,"tʃ",strlen("tʃ")); outlen+=strlen("tʃ"); out[outlen]=0; i+=2; continue; }
            if (a=='p' && b=='h') { out = realloc(out, outlen+4); memcpy(out+outlen,"f",1); outlen+=1; out[outlen]=0; i+=2; continue; }
            if (a=='o' && b=='a') { out = realloc(out, outlen+4); memcpy(out+outlen,"oʊ",strlen("oʊ")); outlen+=strlen("oʊ"); out[outlen]=0; i+=2; continue; }
            if (a=='o' && b=='o') { out = realloc(out, outlen+4); memcpy(out+outlen,"u",1); outlen+=1; out[outlen]=0; i+=2; continue; }
            if (a=='e' && b=='a') { out = realloc(out, outlen+4); memcpy(out+outlen,"i",1); outlen+=1; out[outlen]=0; i+=2; continue; }
            if (a=='a' && b=='i') { out = realloc(out, outlen+4); memcpy(out+outlen,"aɪ",strlen("aɪ")); outlen+=strlen("aɪ"); out[outlen]=0; i+=2; continue; }
        }
        /* single letters fallback */
        char ch = (char)tolower((unsigned char)s[i]);
        const char *rep = NULL;
        switch(ch) {
            case 'a': rep = "æ"; break;
            case 'e': rep = "ɛ"; break;
            case 'i': rep = "ɪ"; break;
            case 'o': rep = "ɑ"; break;
            case 'u': rep = "ʌ"; break;
            case 'b': rep = "b"; break;
            case 'd': rep = "d"; break;
            case 'g': rep = "ɡ"; break;
            case 'k': rep = "k"; break;
            case 't': rep = "t"; break;
            case 'p': rep = "p"; break;
            case 'm': rep = "m"; break;
            case 'n': rep = "n"; break;
            case 'f': rep = "f"; break;
            case 'v': rep = "v"; break;
            case 's': rep = "s"; break;
            case 'l': rep = "l"; break;
            case 'r': rep = "ɹ"; break;
            case 'w': rep = "w"; break;
            case 'y': rep = "j"; break;
            case 'z': rep = "z"; break;
            default: {
                char tmp[2] = {s[i],0};
                rep = tmp;
            }
        }
        int rlen = (int)strlen(rep);
        out = realloc(out, outlen + rlen + 1);
        memcpy(out+outlen, rep, rlen);
        outlen += rlen;
        out[outlen] = 0;
        i++;
    }
    return out;
}

/* IPA-like string -> PHID sequence (longest-first, UTF-8 aware) */
static PHID *ipa_to_phids(const char *ipa, int *out_n) {
    int L = (int)strlen(ipa);
    PHID *seq = malloc((L+4) * sizeof(PHID));
    int n = 0;
    int i = 0;
    int max_pat = phmap_max_pat_len();
    while (i < L) {
        int matched = 0;
        for (int plen = max_pat; plen > 0 && !matched; --plen) {
            if (i + plen > L) continue;
            for (const PHMAPENTRY *m = PHMAP; m->pat; ++m) {
                if ((int)strlen(m->pat) != plen) continue;
                if (memcmp(ipa + i, m->pat, plen) == 0) {
                    seq[n++] = m->id;
                    i += plen;
                    matched = 1;
                    break;
                }
            }
        }
        if (!matched) {
            seq[n++] = PH_SIL;
            int adv = utf8_advance(ipa, i, L);
            i += adv;
        }
    }
    *out_n = n;
    return seq;
}

/* --- ALSA playback setup --- */
static snd_pcm_t *pcm_handle = NULL;

static int setup_alsa(void) {
    int err;
    snd_pcm_t *pcm;
    if ((err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        fprintf(stderr, "ALSA open error: %s\n", snd_strerror(err));
        return err;
    }
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, params, 1);
    unsigned int rate = SR;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    snd_pcm_uframes_t frames = 2048;
    snd_pcm_hw_params_set_period_size_near(pcm, params, &frames, 0);
    if ((err = snd_pcm_hw_params(pcm, params)) < 0) {
        fprintf(stderr, "ALSA hw params error: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return err;
    }
    pcm_handle = pcm;
    return 0;
}

static void close_alsa(void) {
    if (pcm_handle) {
        snd_pcm_drain(pcm_handle);
        snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
    }
}

static int play_audio_buffer(int16_t *buf, int samples) {
    if (!pcm_handle) return -1;
    int written = 0;
    while (written < samples) {
        int frames = snd_pcm_writei(pcm_handle, buf + written, samples - written);
        if (frames == -EPIPE) { snd_pcm_prepare(pcm_handle); continue; }
        else if (frames < 0) {
            frames = snd_pcm_recover(pcm_handle, frames, 0);
            if (frames < 0) return frames;
            continue;
        }
        written += frames;
    }
    return 0;
}

/* play silence */
static void play_silence(double seconds) {
    int samples = (int)(seconds * SR);
    if (samples <= 0) return;
    int16_t *sil = calloc(samples, sizeof(int16_t));
    if (!sil) return;
    play_audio_buffer(sil, samples);
    free(sil);
}

/* --- BQ filter and glottal source --- */
static void bq_init(BQ *b, double freq, double bw) {
    b->f = freq;
    b->bw = bw;
    b->r = exp(-PI * bw / SR);
    b->theta = 2.0 * PI * freq / SR;
    b->s1 = b->s2 = 0.0;
}
static double bq_process(BQ *b, double in) {
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1;
    b->s1 = out;
    return out * (1.0 - b->r);
}
static double glottal_next(double *phase, double f0) {
    *phase += f0 / SR;
    if (*phase >= 1.0) *phase -= 1.0;
    double saw = 2.0 * (*phase) - 1.0;
    static double state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;
    state = alpha * state + (1.0 - alpha) * saw;
    return state * 0.9;
}
static double noise_shaped(int type) {
    double n = ((rand() / (double)RAND_MAX) * 2.0 - 1.0);
    if (type == 1) return n * 0.6;
    if (type == 3) return n * 0.35;
    return n * 0.45;
}
static double smooth_envelope(double t, int is_vowel) {
    if (is_vowel) {
        if (t < 0.10) return t / 0.10;
        if (t > 0.85) return (1.0 - t) / 0.15;
    } else {
        if (t < 0.08) return t / 0.08;
        if (t > 0.80) return (1.0 - t) / 0.20;
    }
    return 1.0;
}
static void normalize_rms(int16_t *buf, int n, double target) {
    if (n <= 0) return;
    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        double v = buf[i] / 32768.0;
        sum += v * v;
    }
    double rms = sqrt(sum / n);
    if (rms < 1e-6) return;
    double scale = target / rms;
    for (int i = 0; i < n; ++i) {
        double v = buf[i] * scale;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        buf[i] = (int16_t)lrint(v);
    }
}

/* Play a single phoneme (Ph) using glottal + three BQ formants */
static void play_phoneme(Ph p, double duration, int is_stressed) {
    int samples = (int)(duration * SR);
    if (samples <= 0) samples = 1;
    int16_t *buffer = malloc(samples * sizeof(int16_t));
    if (!buffer) return;

    BQ b1, b2, b3;
    bq_init(&b1, p.f1, (p.type == 0 ? 60.0 : 120.0));
    bq_init(&b2, p.f2, (p.type == 0 ? 90.0 : 160.0));
    bq_init(&b3, p.f3, (p.type == 0 ? 130.0 : 200.0));

    double pitch = PITCH_BASE + (rand() / (double)RAND_MAX - 0.5) * PITCH_VARIANCE;
    if (is_stressed) pitch += 6.0;
    double pitch_end = pitch + (p.voiced ? 2.0 : -2.0);
    double prev_in = 0.0;
    double phase = 0.0;

    for (int s = 0; s < samples; ++s) {
        double t = (double)s / (double)samples;
        double f0 = pitch * (1.0 - t) + pitch_end * t;
        double src;
        if (p.voiced) src = glottal_next(&phase, f0);
        else src = noise_shaped(p.type);

        if (p.type == 2 && s < (int)((0.012 / SPEED_FACTOR) * SR)) {
            double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) *
                           (1.0 - (double)s / ((0.012 / SPEED_FACTOR) * SR));
            src += burst * 0.9;
        }

        double in_pe = src - PRE_EMPH * prev_in;
        prev_in = src;

        double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);
        double env = smooth_envelope(t, (p.type == 0));
        y *= env * 0.9;

        if (y > 1.0) y = 1.0;
        if (y < -1.0) y = -1.0;
        buffer[s] = (int16_t)(y * 16000.0);
    }

    normalize_rms(buffer, samples, TARGET_RMS);
    play_audio_buffer(buffer, samples);
    free(buffer);
}

/* Play sequence of PHIDs (converted to Ph) */
static void play_phid_sequence(PHID *seq, int n, int stressed) {
    for (int i = 0; i < n; ++i) {
        Ph p = ph_from_id(seq[i]);
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if (seq[i] == PH_A || seq[i] == PH_E || seq[i] == PH_I || seq[i] == PH_O || seq[i] == PH_U) {
            dur *= DUR_VOWEL_MULT;
            if (stressed) dur *= 1.12;
        } else if (p.type == 2) dur *= 0.6;
        play_phoneme(p, dur, stressed && (seq[i] == PH_A || seq[i] == PH_E || seq[i] == PH_I || seq[i] == PH_O || seq[i] == PH_U));
        play_silence(INTER_LETTER_GAP / SPEED_FACTOR * 0.6);
    }
}

/* Tokenization helpers */
static int is_english_letter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}
static char to_uppercase(char c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    return c;
}
static int match_sequence_ci(const char *text, int idx, const char *pattern) {
    int i = 0;
    while (pattern[i] && text[idx + i]) {
        char a = to_uppercase(text[idx + i]);
        char b = to_uppercase(pattern[i]);
        if (a != b) return 0;
        i++;
    }
    return pattern[i] == '\0';
}

/* Syllable table (small subset) */
typedef struct {
    const char *str;
    int stressed;
} SyllTableEntry;

static SyllTableEntry SYLLS[] = {
    {"THE",0},{"AND",0},{"ING",0},{"TION",0},{"TER",0},{"AL",0},{"MENT",0},{"NESS",0},{"ER",0},{"EST",0},
    {"ED",0},{"LY",0},{"FUL",0},{"LESS",0},{"ABLE",0},{"IVE",1},{"OUS",0},{"ISH",0},{"ATE",1},{"EN",0},
    {"RE",0},{"PRE",1},{"PRO",1},{"DIS",1},{"MIS",1},{"OVER",1},{"UNDER",1},{"CON",1},{"COM",1},{"EX",1},
    {"A",0},{"E",0},{"I",0},{"O",0},{"U",0}
};
static int SYLLS_COUNT = sizeof(SYLLS)/sizeof(SyllTableEntry);

/* Find longest syllable match at position */
static SyllTableEntry *find_syllable(const char *text, int idx, int text_len) {
    SyllTableEntry *best = NULL;
    int best_len = 0;
    for (int i = 0; i < SYLLS_COUNT; ++i) {
        int l = (int)strlen(SYLLS[i].str);
        if (l <= best_len) continue;
        if (idx + l > text_len) continue;
        if (match_sequence_ci(text, idx, SYLLS[i].str)) {
            best = &SYLLS[i];
            best_len = l;
        }
    }
    return best;
}

/* Process text: tokenization, syllable matching, fallback letter-by-letter */
static void process_text(const char *text) {
    int L = (int)strlen(text);
    int i = 0;
    while (i < L) {
        if (isspace((unsigned char)text[i])) {
            play_silence(INTER_WORD_GAP / SPEED_FACTOR);
            i++; continue;
        }
        if (strchr(",;:.!?", text[i])) {
            double pause = INTER_WORD_GAP / SPEED_FACTOR;
            if (text[i] == ',') pause = PAUSE_COMMA / SPEED_FACTOR;
            else if (text[i] == ';' || text[i] == ':') pause = PAUSE_SEMICOLON / SPEED_FACTOR;
            else if (text[i] == '.') pause = PAUSE_PERIOD / SPEED_FACTOR;
            else if (text[i] == '!' || text[i] == '?') pause = PAUSE_EXCL_QUEST / SPEED_FACTOR;
            play_silence(pause);
            i++; continue;
        }
        /* Try syllable table */
        SyllTableEntry *s = find_syllable(text, i, L);
        if (s) {
            /* play syllable by converting to IPA-like then to PHIDs */
            char *lower = malloc(strlen(s->str)+1);
            for (size_t k=0;k<strlen(s->str);++k) lower[k]= (char)tolower((unsigned char)s->str[k]);
            lower[strlen(s->str)] = 0;
            char *ipa = syl_to_ipa(lower);
            int phn;
            PHID *seq = ipa_to_phids(ipa, &phn);
            play_phid_sequence(seq, phn, s->stressed);
            free(seq); free(ipa); free(lower);
            i += (int)strlen(s->str);
            if (i < L && is_english_letter(text[i])) play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
            continue;
        }
        /* Try trigraphs/digraphs heuristics */
        if (i+2 < L && is_english_letter(text[i]) && is_english_letter(text[i+1]) && is_english_letter(text[i+2])) {
            char tri[4] = {text[i], text[i+1], text[i+2], 0};
            if (match_sequence_ci(tri,0,"SCH") || match_sequence_ci(tri,0,"TCH")) {
                char *ipa = syl_to_ipa(tri);
                int phn; PHID *seq = ipa_to_phids(ipa,&phn);
                play_phid_sequence(seq, phn, 0);
                free(seq); free(ipa);
                i += 3;
                if (i < L && is_english_letter(text[i])) play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
                continue;
            }
        }
        if (i+1 < L && is_english_letter(text[i]) && is_english_letter(text[i+1])) {
            char di[3] = {text[i], text[i+1], 0};
            const char *digraphs[] = {"TH","SH","CH","PH","WH","AI","AY","EE","EA","OU","OO","OA", NULL};
            int is_d = 0;
            for (int d=0; digraphs[d]; ++d) if (match_sequence_ci(text,i,digraphs[d])) { is_d=1; break; }
            if (is_d) {
                char *ipa = syl_to_ipa(di);
                int phn; PHID *seq = ipa_to_phids(ipa,&phn);
                play_phid_sequence(seq, phn, 0);
                free(seq); free(ipa);
                i += 2;
                if (i < L && is_english_letter(text[i])) play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
                continue;
            }
        }
        /* Single letter fallback */
        if (is_english_letter(text[i])) {
            char s[2] = {text[i],0};
            char *ipa = syl_to_ipa(s);
            int phn; PHID *seq = ipa_to_phids(ipa,&phn);
            play_phid_sequence(seq, phn, 0);
            free(seq); free(ipa);
            i++;
            if (i < L && is_english_letter(text[i])) play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
            continue;
        }
        i++;
    }
}

/* --- main --- */
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "Usage: %s input.txt\n", argv[0]); return 1; }
    srand((unsigned)time(NULL));

    if (setup_alsa() < 0) return 1;

    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); close_alsa(); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *text = malloc(sz+1);
    if (!text) { fclose(f); close_alsa(); return 1; }
    size_t r = fread(text,1,sz,f);
    text[r]=0; fclose(f);

    /* Uppercase for syllable matching convenience */
    for (size_t i=0; text[i]; ++i) text[i] = to_uppercase(text[i]);

    process_text(text);

    free(text);
    close_alsa();
    return 0;
}
