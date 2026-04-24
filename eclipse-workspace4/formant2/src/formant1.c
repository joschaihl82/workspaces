/*
 synth_alsa_fast_vowels_improved_with_syllables_de.c
 Deutsche Anpassung des Synthesizers:
 - Standardmäßig auf Deutsch (LANG_DE = 1)
 - Kontextabhängige Behandlung von "ch" (Ich-Laut vs. Ach-Laut)
 - Wortanfangsbehandlung für "sp"/"st" -> Sch-Laut + p/t
 - Erkennung von "tsch", "sch", "pf", "qu" etc. bleibt erhalten
 - ß -> SS, Ä/Ö/Ü Mapping erhalten
 Compile:
   gcc synth_alsa_fast_vowels_improved_with_syllables_de.c -lm -lasound -o synth_de
 Usage:
   ./synth_de [-en] input.txt
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>
#include <alsa/asoundlib.h>

#define SR 32000

/* Geschwindigkeit: 2.0 = doppelt so schnell (Dauer halbiert) */
#define SPEED_FACTOR 2.0

/* Basiszeiten (werden durch SPEED_FACTOR geteilt) */
#define DUR_LETTER_BASE 0.30
#define DUR_VOWEL_MULT 1.10
#define DUR_DIPH_MULT 1.20
#define INTER_LETTER_GAP 0.035
#define INTER_WORD_GAP 0.18
#define PAUSE_COMMA 0.28
#define PAUSE_SEMICOLON 0.40
#define PAUSE_PERIOD 0.60
#define PAUSE_EXCL_QUEST 0.70
#define PI 3.141592653589793

/* Tuning */
double GLOTTAL_BANDLIMIT = 0.6;
double PRE_EMPH = 0.97;
double TARGET_RMS = 0.08;
double PITCH_BASE = 110.0;
double PITCH_VARIANCE = 8.0;

/* language flag (0 = english, 1 = german) - default German */
int LANG_DE = 1;

/* phoneme structure */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;

/* resonator */
void bq_init(BQ *b, double freq, double bw){
    b->f = freq; b->bw = bw;
    b->r = exp(-PI*bw/SR);
    b->theta = 2.0*PI*freq/SR;
    b->s1 = b->s2 = 0.0;
}
double bq_process(BQ *b, double in){
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1;
    b->s1 = out;
    return out * (1.0 - b->r);
}

/* vowel variants: for A,E,I,O,U each 3 variants (f1,f2,f3,voiced,type) */
/* German variants tuned above */
Ph vowel_variants_A[3] = {
    {750,1200,2600,1,0},
    {720,1250,2700,1,0},
    {700,1150,2500,1,0}
};
Ph vowel_variants_E[3] = {
    {500,1700,2500,1,0},
    {480,1600,2400,1,0},
    {520,1750,2600,1,0}
};
Ph vowel_variants_I[3] = {
    {280,2100,2900,1,0},
    {300,2200,3000,1,0},
    {260,2000,2800,1,0}
};
Ph vowel_variants_O[3] = {
    {400,800,2600,1,0},
    {420,850,2700,1,0},
    {380,780,2500,1,0}
};
Ph vowel_variants_U[3] = {
    {350,600,2700,1,0},
    {340,580,2600,1,0},
    {370,650,2800,1,0}
};

/* default map for other letters */
static Ph map_ph[26];
void init_map(){
    for(int i=0;i<26;i++){ map_ph[i].voiced=1; map_ph[i].f1=500; map_ph[i].f2=1500; map_ph[i].f3=2500; map_ph[i].type=0; }
    map_ph['B'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['C'-'A'] = (Ph){400,2000,3000,0,1};
    map_ph['D'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['F'-'A'] = (Ph){400,3000,5000,0,1};
    map_ph['G'-'A'] = (Ph){250,800,2200,1,2};
    map_ph['H'-'A'] = (Ph){2000,3500,5000,0,1};
    map_ph['J'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['K'-'A'] = (Ph){150,800,2200,0,2};
    map_ph['L'-'A'] = (Ph){300,1200,2500,1,0};
    map_ph['M'-'A'] = (Ph){250,600,1200,1,3};
    map_ph['N'-'A'] = (Ph){250,1500,2600,1,3};
    map_ph['P'-'A'] = (Ph){300,900,2400,0,2};
    map_ph['Q'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['R'-'A'] = (Ph){200,1200,2600,1,0};
    map_ph['S'-'A'] = (Ph){4000,6000,8000,0,1};
    map_ph['T'-'A'] = (Ph){3000,5000,7000,0,2};
    map_ph['V'-'A'] = (Ph){400,3000,5000,1,1};
    map_ph['W'-'A'] = (Ph){300,900,2400,1,0};
    map_ph['X'-'A'] = (Ph){2000,4000,6000,0,1};
    map_ph['Y'-'A'] = (Ph){300,2200,3000,1,0};
    map_ph['Z'-'A'] = (Ph){4000,6000,8000,1,1};
    /* vowels handled separately */
}

/* ALSA setup */
int setup_alsa(snd_pcm_t **handle){
    int err;
    snd_pcm_t *pcm;
    if((err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0){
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
    if((err = snd_pcm_hw_params(pcm, params)) < 0){
        fprintf(stderr, "ALSA hw params error: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return err;
    }
    *handle = pcm;
    return 0;
}

/* playback */
int play_buffer(snd_pcm_t *pcm, int16_t *buf, int samples){
    int written = 0;
    while(written < samples){
        int frames = snd_pcm_writei(pcm, buf + written, samples - written);
        if(frames == -EPIPE){
            snd_pcm_prepare(pcm);
            continue;
        } else if(frames < 0){
            frames = snd_pcm_recover(pcm, frames, 0);
            if(frames < 0) return frames;
            continue;
        }
        written += frames;
    }
    return 0;
}

/* RMS normalization */
double compute_rms(int16_t *buf, int n){
    double sum=0;
    for(int i=0;i<n;i++){ double v = buf[i]/32768.0; sum += v*v; }
    return sqrt(sum / n);
}
void normalize_rms(int16_t *buf, int n, double target){
    double rms = compute_rms(buf,n);
    if(rms < 1e-6) return;
    double scale = (target / rms);
    for(int i=0;i<n;i++){
        double v = buf[i] * scale;
        if(v > 32767) v = 32767;
        if(v < -32768) v = -32768;
        buf[i] = (int16_t)lrint(v);
    }
}

/* glottal source */
double glottal_next(double *phase, double f0){
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;
    double saw = 2.0 * (*phase) - 1.0;
    static double state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;
    state = alpha * state + (1.0 - alpha) * saw;
    return state * 0.9;
}

/* noise shaping */
double noise_shaped(int type){
    double n = ((rand()/(double)RAND_MAX)*2.0 - 1.0);
    if(type==1){ return n * 0.6 + (n * 0.2 * (rand()%2)); }
    else if(type==3){ return n * 0.35; }
    else { return n * 0.45; }
}

/* punctuation pause */
void play_pause_for_punct(snd_pcm_t *pcm, char punct){
    double pause_s = INTER_WORD_GAP / SPEED_FACTOR;
    if(punct == ',') pause_s = PAUSE_COMMA / SPEED_FACTOR;
    else if(punct == ';' || punct == ':') pause_s = PAUSE_SEMICOLON / SPEED_FACTOR;
    else if(punct == '.' ) pause_s = PAUSE_PERIOD / SPEED_FACTOR;
    else if(punct == '!' || punct == '?') pause_s = PAUSE_EXCL_QUEST / SPEED_FACTOR;
    int gap_samples = (int)(pause_s * SR);
    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
    if(!gap) return;
    play_buffer(pcm, gap, gap_samples);
    free(gap);
}

/* choose a random vowel variant for given letter, respects LANG_DE */
Ph choose_vowel_variant(char v){
    int r = rand() % 3;
    if(LANG_DE){
        if(v=='A') return vowel_variants_A[r];
        if(v=='E') return vowel_variants_E[r];
        if(v=='I') return vowel_variants_I[r];
        if(v=='O') return vowel_variants_O[r];
        if(v=='U') return vowel_variants_U[r];
    } else {
        if(v=='A') return vowel_variants_A[r];
        if(v=='E') return vowel_variants_E[r];
        if(v=='I') return vowel_variants_I[r];
        if(v=='O') return vowel_variants_O[r];
        if(v=='U') return vowel_variants_U[r];
    }
    return (Ph){500,1500,2500,1,0};
}

/* UTF-8 decode: returns Unicode codepoint, sets cp_len (1..4), or -1 on error */
int utf8_decode_codepoint(const char *s, long idx, long fsize, int *cp_len){
    if(idx >= fsize) return -1;
    unsigned char c0 = (unsigned char)s[idx];
    if(c0 < 0x80){
        *cp_len = 1;
        return c0;
    } else if((c0 & 0xE0) == 0xC0 && idx+1 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        if((c1 & 0xC0) != 0x80) return -1;
        *cp_len = 2;
        return ((c0 & 0x1F) << 6) | (c1 & 0x3F);
    } else if((c0 & 0xF0) == 0xE0 && idx+2 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        unsigned char c2 = (unsigned char)s[idx+2];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80)) return -1;
        *cp_len = 3;
        return ((c0 & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
    } else if((c0 & 0xF8) == 0xF0 && idx+3 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        unsigned char c2 = (unsigned char)s[idx+2];
        unsigned char c3 = (unsigned char)s[idx+3];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80) || ((c3 & 0xC0) != 0x80)) return -1;
        *cp_len = 4;
        return ((c0 & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
    }
    return -1;
}

/* Map a Unicode codepoint to 1 or 2 ASCII letters (uppercased).
   Returns number of letters written into out (1 or 2), or 0 if not a letter.
   For ß we return "SS". For Ä/ä->'A', Ö/ö->'O', Ü/ü->'U'. */
int map_codepoint_to_letters(int cp, char out[2]){
    if(cp <= 0x7F){
        unsigned char ch = (unsigned char)cp;
        if(isalpha(ch)){
            out[0] = (char)toupper(ch);
            return 1;
        }
        return 0;
    }
    /* German specific mappings */
    if(cp == 0x00C4 || cp == 0x00E4){ /* Ä / ä */
        out[0] = 'A'; return 1;
    } else if(cp == 0x00D6 || cp == 0x00F6){ /* Ö / ö */
        out[0] = 'O'; return 1;
    } else if(cp == 0x00DC || cp == 0x00FC){ /* Ü / ü */
        out[0] = 'U'; return 1;
    } else if(cp == 0x00DF){ /* ß -> SS */
        out[0] = 'S'; out[1] = 'S'; return 2;
    }
    /* fallback: not a letter we handle */
    return 0;
}

/* Helper: peek next mapped letters without advancing index.
   Returns number of mapped letters (0..2) and fills buf. */
int peek_mapped_letters(const char *text, long fsize, long idx, char buf[2], int *bytes_consumed){
    int cp_len = 0;
    int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
    if(cp < 0) return 0;
    int n = map_codepoint_to_letters(cp, buf);
    if(n > 0) *bytes_consumed = cp_len;
    else *bytes_consumed = cp_len;
    return n;
}

/* Get previous codepoint start index and codepoint value.
   Returns 0 on success, -1 if none. prev_idx is set to start index of previous cp. */
int get_prev_codepoint(const char *text, long fsize, long idx, long *prev_idx, int *cp_out, int *cp_len_out){
    if(idx <= 0) return -1;
    long j = idx - 1;
    /* move back to the start byte of previous UTF-8 sequence */
    while(j >= 0 && ((unsigned char)text[j] & 0xC0) == 0x80) j--;
    if(j < 0) return -1;
    int cp_len = 0;
    int cp = utf8_decode_codepoint(text, j, fsize, &cp_len);
    if(cp < 0) return -1;
    *prev_idx = j;
    *cp_out = cp;
    *cp_len_out = cp_len;
    return 0;
}

/* Check if previous mapped letter is a front vowel (e,i,y,ä,ö,ü) */
int prev_is_front_vowel(const char *text, long fsize, long idx){
    long prev_idx;
    int cp, cp_len;
    if(get_prev_codepoint(text, fsize, idx, &prev_idx, &cp, &cp_len) < 0) return 0;
    /* ASCII letters */
    if(cp == 'e' || cp == 'E' || cp == 'i' || cp == 'I' || cp == 'y' || cp == 'Y') return 1;
    /* German umlauts */
    if(cp == 0x00C4 || cp == 0x00E4) return 1; /* Ä/ä */
    if(cp == 0x00D6 || cp == 0x00F6) return 1; /* Ö/ö */
    if(cp == 0x00DC || cp == 0x00FC) return 1; /* Ü/ü */
    return 0;
}

/* Check if at word start (previous is non-letter or start of text) */
int at_word_start(const char *text, long fsize, long idx){
    if(idx <= 0) return 1;
    long prev_idx;
    int cp, cp_len;
    if(get_prev_codepoint(text, fsize, idx, &prev_idx, &cp, &cp_len) < 0) return 1;
    char mapped[2];
    int n = map_codepoint_to_letters(cp, mapped);
    return (n == 0);
}

/* Check if next N mapped letters equal given ASCII string (case-insensitive).
   This handles multi-byte source characters (like ß->SS). */
int match_mapped_sequence(const char *text, long fsize, long idx, const char *pattern, int *bytes_advanced){
    long cur = idx;
    int patlen = strlen(pattern);
    int p = 0;
    *bytes_advanced = 0;
    while(p < patlen && cur < fsize){
        char mapped[2];
        int consumed = 0;
        int n = peek_mapped_letters(text, fsize, cur, mapped, &consumed);
        if(n == 0) return 0;
        for(int k=0;k<n && p<patlen;k++){
            if(toupper((unsigned char)mapped[k]) != (unsigned char)pattern[p]) return 0;
            p++;
        }
        cur += consumed;
        *bytes_advanced = cur - idx;
    }
    return (p == patlen);
}

/* ---------------------------
   Syllable table integration
   --------------------------- */

typedef struct {
    const char *str; /* ASCII pattern like "the", "ing" (lowercase) */
    Ph onset;        /* optional onset phoneme (use f1==0 to indicate absent) */
    Ph nucleus;      /* main vowel/sonorant (should be present) */
    Ph coda;         /* optional coda phoneme (use f1==0 to indicate absent) */
    int onset_is_syllabic; /* user flag */
    int nucleus_is_stressed;/* user flag */
} SyllEntry;

/* The syllable table (kept from original; user can adapt for German lexicon) */
SyllEntry syll_table[] = {
    {"the",  {250,2200,3000,1,1}, {500,1500,2500,1,0}, {0}, 1, 0},
    {"ing",  {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"tion", {1200,2500,3500,0,1}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 1, 1},
    {"a",    {0}, {700,1200,2600,1,0}, {0}, 0, 0},
    {"to",   {3000,5000,7000,0,2}, {400,800,2600,1,0}, {0}, 1, 0},
    {"in",   {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"er",   {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 1},
    {"re",   {200,1200,2600,1,0}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"con",  {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 1, 1},
    {"de",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"pro",  {300,900,2400,1,2}, {400,800,2600,1,0}, {0}, 1, 0},
    {"com",  {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 1, 1},
    {"per",  {300,900,2400,1,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 1},
    {"ter",  {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 1},
    {"al",   {0}, {500,1500,2500,1,0}, {300,1200,2500,1,0}, 0, 1},
    {"en",   {0}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"ma",   {300,900,2400,1,2}, {700,1200,2600,1,0}, {0}, 1, 0},
    {"ment", {300,900,2400,1,2}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 1, 1},
    {"non",  {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 1, 1},
    {"dis",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1, 1},
    {"pre",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"ver",  {400,3000,5000,1,1}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 1},
    {"se",   {4000,6000,8000,0,1}, {500,1500,2500,1,0}, {0}, 1, 0},
    {"ex",   {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 1, 1},
    {"ac",   {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},
    {"ad",   {0}, {700,1200,2600,1,0}, {300,900,2400,1,2}, 0, 1},
    {"ap",   {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},
    {"ab",   {0}, {700,1200,2600,1,0}, {300,900,2400,1,2}, 0, 1},
    {"as",   {0}, {700,1200,2600,1,0}, {4000,6000,8000,0,1}, 0, 1},
    {"at",   {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},
    {"be",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"but",  {300,900,2400,1,2}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 1, 1},
    {"for",  {3000,5000,7000,0,2}, {400,800,2600,1,0}, {200,1200,2600,1,0}, 1, 1},
    {"ha",   {2000,3500,5000,0,1}, {700,1200,2600,1,0}, {0}, 1, 0},
    {"he",   {2000,3500,5000,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"his",  {2000,3500,5000,0,1}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1, 1},
    {"is",   {0}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 0, 1},
    {"it",   {0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 0, 1},
    {"na",   {250,1500,2600,1,3}, {700,1200,2600,1,0}, {0}, 1, 0},
    {"on",   {0}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"or",   {0}, {400,800,2600,1,0}, {200,1200,2600,1,0}, 0, 1},
    {"ta",   {3000,5000,7000,0,2}, {700,1200,2600,1,0}, {0}, 1, 0},
    {"un",   {0}, {350,600,2700,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"wa",   {300,900,2400,1,2}, {700,1200,2600,1,0}, {0}, 1, 0},
    {"with", {300,900,2400,1,2}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 1, 1},
    {"ar",   {0}, {700,1200,2600,1,0}, {200,1200,2600,1,0}, 0, 1},
    {"es",   {0}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 0, 1},
    {"e",    {0}, {500,1500,2500,1,0}, {0}, 0, 0},
    {"an",   {0}, {700,1200,2600,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"o",    {0}, {400,800,2600,1,0}, {0}, 0, 0}
};
int syll_table_count = sizeof(syll_table)/sizeof(SyllEntry);

/* Find a syllable from syll_table at text[idx].
   Returns pointer to entry and sets bytes_advanced (consumed bytes) or NULL if none. */
SyllEntry *find_syllable_at(const char *text, long fsize, long idx, int *bytes_advanced){
    for(int s=0;s<syll_table_count;s++){
        int adv = 0;
        if(match_mapped_sequence(text, fsize, idx, syll_table[s].str, &adv) && adv > 0){
            *bytes_advanced = adv;
            return &syll_table[s];
        }
    }
    *bytes_advanced = 0;
    return NULL;
}

/* Play up to 3 phonemes in sequence. phs[] may contain Ph with f1==0 to indicate "absent".
   durations: nucleus gets full letter duration, onset/coda get shorter fractions. */
void play_syllable(snd_pcm_t *pcm, Ph phs[3], int count, SyllEntry *entry){
    for(int pi=0; pi<count; pi++){
        Ph p = phs[pi];
        if(p.f1 == 0 && p.f2 == 0 && p.f3 == 0) continue; /* absent */

        /* choose duration: nucleus (middle) longer, onset/coda shorter */
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(pi == 1){ /* nucleus */
            dur *= DUR_VOWEL_MULT;
            if(entry && entry->nucleus_is_stressed){
                dur *= 1.15; /* slight lengthening for stressed nucleus */
            }
        } else {
            dur *= 0.6; /* onset/coda shorter */
        }
        int samples = (int)(dur * SR);
        if(samples <= 0) samples = 1;
        int16_t *out = malloc(sizeof(int16_t) * samples);
        if(!out) return;

        BQ b1,b2,b3;
        bq_init(&b1, p.f1>0? p.f1:500, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2>0? p.f2:1500, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3>0? p.f3:2500, (p.type==0?130.0:200.0));

        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        if(entry && entry->nucleus_is_stressed && pi==1){
            pitch += 6.0; /* slight pitch raise on stressed nucleus */
        }
        double pitch_end = pitch + (p.voiced ? 2.0 : -2.0);

        double prev_in = 0.0;
        double phase = 0.0;
        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            double src = 0.0;
            if(p.voiced){
                src = glottal_next(&phase, f0);
            } else {
                src = noise_shaped(p.type);
            }
            if(p.type==2 && s < (int)((0.012 / SPEED_FACTOR) * SR)){
                double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * (1.0 - (double)s / ((0.012 / SPEED_FACTOR) * SR));
                src += burst * 0.9;
            }
            double in_pe = src - PRE_EMPH * prev_in;
            prev_in = src;
            double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);
            double env = 1.0;
            if(t < 0.06) env = t / 0.06;
            else if(t > 0.85) env = (1.0 - t) / 0.15;
            if(env < 0) env = 0;
            y *= env * 0.9;
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[s] = (int16_t)(y * 16000.0);
        }

        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);

        /* small inter-phoneme gap */
        int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.6);
        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
        if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
    }
}

/* ---------------------------
   End syllable integration
   --------------------------- */

int main(int argc, char **argv){
    if(argc < 2){ fprintf(stderr,"Usage: %s [-en] input.txt\n", argv[0]); return 1; }

    /* parse args: allow -en to force English if desired */
    const char *infile = NULL;
    for(int a=1;a<argc;a++){
        if(strcmp(argv[a], "-en")==0){ LANG_DE = 0; }
        else { infile = argv[a]; }
    }
    if(!infile){ fprintf(stderr,"No input file specified.\nUsage: %s [-en] input.txt\n", argv[0]); return 1; }

    srand((unsigned)time(NULL));
    init_map();

    FILE *in = fopen(infile,"rb");
    if(!in){ perror("open input"); return 1; }
    if(fseek(in,0,SEEK_END) != 0){ perror("fseek"); fclose(in); return 1; }
    long fsize = ftell(in);
    if(fsize < 0){ perror("ftell"); fclose(in); return 1; }
    fseek(in,0,SEEK_SET);
    char *text = malloc(fsize+2);
    if(!text){ fclose(in); fprintf(stderr,"malloc failed\n"); return 1; }
    if(fread(text,1,fsize,in) != (size_t)fsize){ fclose(in); free(text); fprintf(stderr,"fread failed\n"); return 1; }
    text[fsize]=0;
    fclose(in);

    snd_pcm_t *pcm;
    if(setup_alsa(&pcm) < 0){ free(text); return 1; }

    /* iterate over bytes but decode UTF-8 codepoints and map to 1..2 ASCII letters */
    for(long i=0;i<fsize;){
        /* skip whitespace and handle ASCII punctuation */
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, i, fsize, &cp_len);
        if(cp < 0){ /* invalid byte, skip one */
            i++; continue;
        }

        /* If ASCII punctuation or whitespace (single byte), handle directly */
        if(cp_len == 1){
            unsigned char ch = (unsigned char)cp;
            if(ch == ',' || ch == ';' || ch == ':' || ch == '.' || ch == '!' || ch == '?'){
                play_pause_for_punct(pcm, ch);
                i += cp_len;
                continue;
            }
            if(isspace(ch)){
                int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                if(!gap) break;
                play_buffer(pcm, gap, gap_samples);
                free(gap);
                i += cp_len;
                continue;
            }
        }

        /* --- Silbenprüfung: priorisiert längere Muster --- */
        int syll_adv = 0;
        SyllEntry *sentry = find_syllable_at(text, fsize, i, &syll_adv);
        if(sentry && syll_adv > 0){
            Ph phs[3];
            phs[0] = sentry->onset;
            phs[1] = sentry->nucleus;
            phs[2] = sentry->coda;
            play_syllable(pcm, phs, 3, sentry);
            i += syll_adv;
            /* nach Silbe: kurzer Buchstabenabstand */
            int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
            int16_t *gap = calloc(gap_samples, sizeof(int16_t));
            if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
            continue;
        }
        /* --- Ende Silbenprüfung --- */

        /* Map current codepoint to 1..2 letters (e.g., ß -> SS) */
        char mapped[2];
        int mapped_n = map_codepoint_to_letters(cp, mapped);
        if(mapped_n == 0){
            /* not a letter we handle: skip */
            i += cp_len;
            continue;
        }

        /* Detect multi-letter segments: prefer SCH (trigraph), then digraphs */
        int seg_bytes = cp_len;
        char seg_buf[4] = {0}; /* up to 3 ASCII letters */
        int seg_chars = 0;

        /* copy mapped letters of current codepoint into seg_buf */
        for(int k=0;k<mapped_n;k++){
            seg_buf[seg_chars++] = toupper((unsigned char)mapped[k]);
        }

        /* attempt to match SCH (pattern "SCH") starting at i */
        int adv = 0;
        if(match_mapped_sequence(text, fsize, i, "TSCH", &adv) && adv > 0){
            /* prefer TSCH (tsch) */
            seg_chars = 4; /* we'll treat as "tsch" */
            seg_buf[0] = 'T'; seg_buf[1] = 'S'; seg_buf[2] = 'C'; seg_buf[3] = 'H';
            seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "SCH", &adv) && adv > 0){
            /* consume bytes for SCH */
            seg_chars = 3;
            seg_buf[0] = 'S'; seg_buf[1] = 'C'; seg_buf[2] = 'H';
            seg_bytes = adv;
        } else {
            /* try two-letter digraphs: TH, SH, CH, AI, AU, EI, OU, PF, QU, SP, ST */
            if(match_mapped_sequence(text, fsize, i, "TH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='T'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "SH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='S'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "CH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='C'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "AI", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='A'; seg_buf[1]='I'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "AU", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='A'; seg_buf[1]='U'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "EI", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='E'; seg_buf[1]='I'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "OU", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='O'; seg_buf[1]='U'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "PF", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='P'; seg_buf[1]='F'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "QU", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='Q'; seg_buf[1]='U'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "SP", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='S'; seg_buf[1]='P'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "ST", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='S'; seg_buf[1]='T'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "EE", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='E'; seg_buf[1]='E'; seg_bytes = adv;
            } else {
                /* single mapped letter already in seg_buf, seg_bytes already cp_len */
            }
        }

        /* Build phoneme p for the segment with German-specific rules */
        Ph p;
        int is_diph = 0;
        if(seg_chars >= 4 && seg_buf[0]=='T' && seg_buf[1]=='S' && seg_buf[2]=='C' && seg_buf[3]=='H'){
            /* TSCH: affricate similar to 'tsch' */
            p = (Ph){2500,3500,4500,0,2};
            is_diph = 1;
        } else if(seg_chars >= 3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){
            /* SCH: sibilant postalveolar fricative */
            p = (Ph){6000,1200,9000,0,1};
            is_diph = 1;
        } else if(seg_chars==2){
            is_diph = 1;
            /* German-specific context rules */
            if(seg_buf[0]=='C' && seg_buf[1]=='H'){
                /* CH: context-dependent */
                if(prev_is_front_vowel(text, fsize, i)){
                    /* Ich-Laut (palatal fricative) */
                    p = (Ph){2500,3500,4500,0,1};
                } else {
                    /* Ach-Laut (velar fricative) */
                    p = (Ph){800,2000,3000,0,1};
                }
            } else if(seg_buf[0]=='S' && seg_buf[1]=='P'){
                /* SP: at word start -> [ʃp], else s+p */
                if(at_word_start(text, fsize, i)){
                    p = (Ph){6000,1200,9000,0,1}; /* sch-like */
                } else {
                    p = map_ph['S'-'A'];
                }
            } else if(seg_buf[0]=='S' && seg_buf[1]=='T'){
                if(at_word_start(text, fsize, i)){
                    p = (Ph){6000,1200,9000,0,1}; /* sch-like */
                } else {
                    p = map_ph['S'-'A'];
                }
            } else if(seg_buf[0]=='T' && seg_buf[1]=='H'){ p = (Ph){250,2200,3000,0,1}; }
            else if(seg_buf[0]=='S' && seg_buf[1]=='H'){ p = (Ph){6000,1200,9000,0,1}; }
            else if(seg_buf[0]=='A' && seg_buf[1]=='I'){ p = choose_vowel_variant('A'); }
            else if(seg_buf[0]=='A' && seg_buf[1]=='U'){ p = choose_vowel_variant('O'); } /* approximate */
            else if(seg_buf[0]=='E' && seg_buf[1]=='I'){ p = choose_vowel_variant('I'); }
            else if(seg_buf[0]=='O' && seg_buf[1]=='U'){ p = choose_vowel_variant('O'); }
            else if(seg_buf[0]=='P' && seg_buf[1]=='F'){ p = (Ph){2000,4000,6000,0,2}; }
            else if(seg_buf[0]=='Q' && seg_buf[1]=='U'){ p = (Ph){150,800,2200,0,2}; }
            else { p = map_ph[seg_buf[0]-'A']; }
        } else {
            char up = seg_buf[0];
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                p = choose_vowel_variant(up);
            } else {
                p = map_ph[up - 'A'];
            }
        }

        /* duration */
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        int samples = (int)(dur * SR);
        if(samples <= 0) samples = 1;
        int16_t *out = malloc(sizeof(int16_t) * samples);
        if(!out) break;

        BQ b1,b2,b3;
        bq_init(&b1, p.f1, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3, (p.type==0?130.0:200.0));

        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        /* lookahead to determine end_of_word: check next mapped letter */
        long lookahead_idx = i + seg_bytes;
        int end_of_word = 0;
        if(lookahead_idx >= fsize) end_of_word = 1;
        else {
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, lookahead_idx, fsize, &la_cp_len);
            if(la_cp < 0) end_of_word = 1;
            else {
                char la_map[2];
                int la_n = map_codepoint_to_letters(la_cp, la_map);
                if(la_n == 0) end_of_word = 1;
            }
        }
        double pitch_end = pitch + (end_of_word ? -6.0 : 4.0);

        /* Reset prev_in per segment to avoid cross-segment leakage */
        double prev_in = 0.0;
        double phase = 0.0;
        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            double src = 0.0;
            if(p.voiced){
                src = glottal_next(&phase, f0);
            } else {
                src = noise_shaped(p.type);
            }
            if(p.type==2 && s < (int)((0.012 / SPEED_FACTOR) * SR)){
                double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * (1.0 - (double)s / ((0.012 / SPEED_FACTOR) * SR));
                src += burst * 0.9;
            }
            double in_pe = src - PRE_EMPH * prev_in;
            prev_in = src;
            double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);
            double env = 1.0;
            if(t < 0.06) env = t / 0.06;
            else if(t > 0.85) env = (1.0 - t) / 0.15;
            if(env < 0) env = 0;
            y *= env * 0.9;
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[s] = (int16_t)(y * 16000.0);
        }

        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);

        /* word-level gap logic */
        long next_idx = i + seg_bytes;
        if(next_idx < fsize){
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, next_idx, fsize, &la_cp_len);
            if(la_cp >= 0){
                char la_map[2];
                int la_n = map_codepoint_to_letters(la_cp, la_map);
                if(la_n){
                    int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
                    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                    if(!gap) break;
                    play_buffer(pcm, gap, gap_samples);
                    free(gap);
                } else {
                    /* punctuation handling */
                    if(la_cp_len == 1){
                        unsigned char nextch = (unsigned char)la_cp;
                        if(nextch == ',' || nextch == ';' || nextch == ':' || nextch == '.' || nextch == '!' || nextch == '?'){
                            play_pause_for_punct(pcm, nextch);
                            i = next_idx + la_cp_len;
                            continue;
                        }
                    }
                    int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                    if(!gap) break;
                    play_buffer(pcm, gap, gap_samples);
                    free(gap);
                }
            }
        }

        i += seg_bytes;
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}
