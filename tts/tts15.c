/*
 synth_alsa_fast_vowels_english_top100_separate_syllables_with_vowels.c
 Improved version with top 100 separate US English syllables plus top 50 single vowel syllables.

 Compile:
   gcc synth_alsa_fast_vowels_english_top100_separate_syllables_with_vowels.c -lm -lasound -o synth_alsa_fast_vowels_english_top100_separate_syllables_with_vowels

 Usage:
   ./synth_alsa_fast_vowels_english_top100_separate_syllables_with_vowels input.txt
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

/* Speed: 2.0 = twice as fast (duration halved) */
#define SPEED_FACTOR 2.5

/* Base times (divided by SPEED_FACTOR) */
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
double PITCH_BASE = 120.0;
double PITCH_VARIANCE = 10.0;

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

/* English vowel variants - improved for American English pronunciation */
Ph vowel_variants_A[3] = {
    {700,1200,2500,1,0},   // "cat"
    {620,1220,2600,1,0},   // "father"
    {500,1500,2500,1,0}    // "about" (schwa)
};
Ph vowel_variants_E[3] = {
    {500,1800,2600,1,0},   // "bed"
    {400,1600,2500,1,0},   // "there"
    {300,2200,3000,1,0}    // "see"
};
Ph vowel_variants_I[3] = {
    {350,2100,3100,1,0},   // "sit"
    {300,2250,3200,1,0},   // "see"
    {400,1900,2900,1,0}    // "bird" (r-colored)
};
Ph vowel_variants_O[3] = {
    {500,800,2500,1,0},    // "hot"
    {450,850,2600,1,0},    // "thought"
    {400,900,2700,1,0}     // "go"
};
Ph vowel_variants_U[3] = {
    {350,600,2600,1,0},    // "put"
    {380,850,2800,1,0},    // "cut"
    {300,700,2700,1,0}     // "blue"
};

/* default map for other letters - optimized for English */
static Ph map_ph[26];
void init_map(){
    for(int i=0;i<26;i++){ map_ph[i].voiced=1; map_ph[i].f1=500; map_ph[i].f2=1500; map_ph[i].f3=2500; map_ph[i].type=0; }
    map_ph['B'-'A'] = (Ph){300,900,2400,1,2};     // voiced bilabial plosive
    map_ph['C'-'A'] = (Ph){200,1800,3000,0,1};    // /k/ as in "cat"
    map_ph['D'-'A'] = (Ph){300,1200,2600,1,2};    // voiced alveolar plosive
    map_ph['F'-'A'] = (Ph){400,2500,4000,0,1};    // voiceless labiodental fricative
    map_ph['G'-'A'] = (Ph){250,800,2200,1,2};     // voiced velar plosive
    map_ph['H'-'A'] = (Ph){2000,3500,5000,0,1};   // glottal fricative
    map_ph['J'-'A'] = (Ph){350,1800,2800,1,2};    // voiced palato-alveolar affricate
    map_ph['K'-'A'] = (Ph){150,800,2200,0,2};     // voiceless velar plosive
    map_ph['L'-'A'] = (Ph){300,1200,2500,1,0};    // lateral approximant
    map_ph['M'-'A'] = (Ph){250,600,1200,1,3};     // bilabial nasal
    map_ph['N'-'A'] = (Ph){250,1500,2600,1,3};    // alveolar nasal
    map_ph['P'-'A'] = (Ph){300,900,2400,0,2};     // voiceless bilabial plosive
    map_ph['Q'-'A'] = (Ph){300,900,2400,1,2};     // /kw/
    map_ph['R'-'A'] = (Ph){400,1200,2600,1,0};    // alveolar approximant
    map_ph['S'-'A'] = (Ph){4000,6000,8000,0,1};   // voiceless alveolar fricative
    map_ph['T'-'A'] = (Ph){3000,5000,7000,0,2};   // voiceless alveolar plosive
    map_ph['V'-'A'] = (Ph){400,2500,4000,1,1};    // voiced labiodental fricative
    map_ph['W'-'A'] = (Ph){300,900,2400,1,0};     // labio-velar approximant
    map_ph['X'-'A'] = (Ph){2000,4000,6000,0,1};   // /ks/
    map_ph['Y'-'A'] = (Ph){300,2200,3000,1,0};    // palatal approximant
    map_ph['Z'-'A'] = (Ph){4000,6000,8000,1,1};   // voiced alveolar fricative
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

/* choose a random vowel variant for given letter */
Ph choose_vowel_variant(char v){
    int r = rand() % 3;
    if(v=='A') return vowel_variants_A[r];
    if(v=='E') return vowel_variants_E[r];
    if(v=='I') return vowel_variants_I[r];
    if(v=='O') return vowel_variants_O[r];
    if(v=='U') return vowel_variants_U[r];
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

/* Map a Unicode codepoint to 1 ASCII letter (uppercased). 
   Returns 1 if successful, 0 otherwise. For English, we only handle basic Latin. */
int map_codepoint_to_letter(int cp, char *out){
    if(cp <= 0x7F){
        unsigned char ch = (unsigned char)cp;
        if(isalpha(ch)){
            *out = (char)toupper(ch);
            return 1;
        }
        return 0;
    }
    /* English doesn't need special handling for umlauts - just ignore */
    return 0;
}

/* Helper: peek next mapped letters without advancing index.
   Returns number of mapped letters (0 or 1) and fills buf. */
int peek_mapped_letter(const char *text, long fsize, long idx, char *buf, int *bytes_consumed){
    int cp_len = 0;
    int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
    if(cp < 0) return 0;
    int n = map_codepoint_to_letter(cp, buf);
    if(n > 0) *bytes_consumed = cp_len;
    else *bytes_consumed = cp_len;
    return n;
}

/* Check if next N mapped letters equal given ASCII string (case-insensitive).
   This handles multi-byte source characters. */
int match_mapped_sequence(const char *text, long fsize, long idx, const char *pattern, int *bytes_advanced){
    long cur = idx;
    int patlen = strlen(pattern);
    int p = 0;
    *bytes_advanced = 0;
    while(p < patlen && cur < fsize){
        char mapped;
        int consumed = 0;
        int n = peek_mapped_letter(text, fsize, cur, &mapped, &consumed);
        if(n == 0) return 0;
        if(toupper((unsigned char)mapped) != (unsigned char)pattern[p]) return 0;
        p++;
        cur += consumed;
        *bytes_advanced = cur - idx;
    }
    return (p == patlen);
}

/* ---------------------------
   Syllable table integration for English - TOP 100 SEPARATE US ENGLISH SYLLABLES
   PLUS TOP 50 SINGLE VOWEL SYLLABLES
   Based on frequency analysis of American English syllables
   --------------------------- */

typedef struct {
    const char *str; /* ASCII pattern like "ing", "tion" (lowercase) */
    Ph onset;        /* optional onset phoneme (use f1==0 to indicate absent) */
    Ph nucleus;      /* main vowel/sonorant (should be present) */
    Ph coda;         /* optional coda phoneme (use f1==0 to indicate absent) */
    int onset_is_syllabic; /* user flag */
    int nucleus_is_stressed;/* user flag */
} SyllEntry;

/* TOP 100 Separate US English syllables - frequency-ordered */
SyllEntry syll_table[] = {
    /* 1-10: Most common syllables */
    {"ing",  {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 0},           // -ing (unstressed)
    {"tion", {1200,2500,3500,0,1}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 1, 0}, // -tion
    {"ter",  {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 0}, // -ter
    {"al",   {0}, {500,1500,2500,1,0}, {300,1200,2500,1,0}, 0, 0},           // -al
    {"ment", {300,900,2400,1,2}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 1, 0}, // -ment
    {"ness", {250,1500,2600,1,3}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 0, 0}, // -ness
    {"er",   {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // -er
    {"est",  {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 0},          // -est
    {"ed",   {0}, {500,1500,2500,1,0}, {300,900,2400,1,2}, 0, 0},            // -ed
    {"ly",   {300,1200,2500,1,0}, {300,2200,3000,1,0}, {0}, 1, 0},           // -ly
    
    /* 11-20: Common syllables */
    {"ful",  {3000,5000,7000,0,2}, {350,600,2600,1,0}, {300,1200,2500,1,0}, 1, 0}, // -ful
    {"less", {300,1200,2500,1,0}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 1, 0}, // -less
    {"ship", {1200,2500,3500,0,1}, {300,2200,3000,1,0}, {300,900,2400,1,2}, 1, 0}, // -ship
    {"hood", {2000,3500,5000,0,1}, {350,600,2600,1,0}, {300,900,2400,1,2}, 1, 0}, // -hood
    {"dom",  {300,900,2400,1,2}, {400,800,2600,1,0}, {250,600,1200,1,3}, 1, 0}, // -dom
    {"ity",  {0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 0, 1},           // -ity
    {"ant",  {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},           // -ant
    {"ent",  {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 1},           // -ent
    {"ance", {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},           // -ance
    {"ence", {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 1},           // -ence
    
    /* 21-30: Common syllables */
    {"able", {0}, {700,1200,2600,1,0}, {300,1200,2500,1,0}, 0, 0},           // -able
    {"ible", {0}, {300,2200,3000,1,0}, {300,1200,2500,1,0}, 0, 0},           // -ible
    {"ive",  {0}, {300,2200,3000,1,0}, {400,2500,4000,1,1}, 0, 1},           // -ive
    {"ous",  {0}, {400,800,2600,1,0}, {4000,6000,8000,0,1}, 0, 0},           // -ous
    {"ish",  {0}, {300,2200,3000,1,0}, {1200,2500,3500,0,1}, 0, 0},          // -ish
    {"ize",  {0}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 0, 1},          // -ize
    {"ate",  {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},          // -ate (verb)
    {"fy",   {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 1, 1},          // -fy
    {"en",   {0}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 0, 0},           // -en
    {"em",   {0}, {500,1500,2500,1,0}, {250,600,1200,1,3}, 0, 0},            // -em
    
    /* 31-40: Common syllables */
    {"in",   {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 1},           // in-
    {"im",   {0}, {300,2200,3000,1,0}, {250,600,1200,1,3}, 0, 1},            // im-
    {"il",   {0}, {300,2200,3000,1,0}, {300,1200,2500,1,0}, 0, 1},           // il-
    {"ir",   {0}, {300,2200,3000,1,0}, {200,1200,2600,1,0}, 0, 1},           // ir-
    {"un",   {0}, {350,600,2600,1,0}, {250,1500,2600,1,3}, 0, 1},            // un-
    {"re",   {200,1200,2600,1,0}, {300,2200,3000,1,0}, {0}, 1, 0},           // re-
    {"pre",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 1},            // pre-
    {"pro",  {300,900,2400,1,2}, {400,800,2600,1,0}, {0}, 1, 1},             // pro-
    {"dis",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1, 1}, // dis-
    {"mis",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1, 1}, // mis-
    
    /* 41-50: Common syllables */
    {"over", {0}, {400,800,2600,1,0}, {400,2500,4000,1,1}, 0, 1},            // over-
    {"under",{0}, {350,600,2600,1,0}, {300,900,2400,1,2}, 0, 1},             // under-
    {"out",  {0}, {350,600,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},           // out-
    {"fore", {3000,5000,7000,0,2}, {400,800,2600,1,0}, {200,1200,2600,1,0}, 1, 1}, // fore-
    {"back", {300,900,2400,1,2}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 1, 1}, // back-
    {"with", {300,900,2400,1,2}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 1, 1}, // with-
    {"up",   {0}, {350,600,2600,1,0}, {300,900,2400,1,2}, 0, 1},             // up-
    {"down", {300,900,2400,1,2}, {350,600,2600,1,0}, {250,1500,2600,1,3}, 1, 1}, // down-
    {"self", {4000,6000,8000,0,1}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 1, 1}, // self-
    {"ward", {300,900,2400,1,2}, {500,1500,2500,1,0}, {300,900,2400,1,2}, 1, 0}, // -ward
    
    /* 51-60: Common syllables */
    {"wise", {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1, 0}, // -wise
    {"ways", {300,900,2400,1,2}, {700,1200,2600,1,0}, {4000,6000,8000,0,1}, 1, 0}, // -ways
    {"age",  {0}, {700,1200,2600,1,0}, {250,800,2200,1,2}, 0, 0},            // -age
    {"ancy", {0}, {700,1200,2600,1,0}, {300,2200,3000,1,0}, 0, 1},           // -ancy
    {"ary",  {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // -ary
    {"cy",   {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 1, 0},          // -cy
    {"ee",   {0}, {300,2200,3000,1,0}, {0}, 0, 1},                           // -ee
    {"eer",  {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 1},           // -eer
    {"ery",  {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // -ery
    {"ese",  {0}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 0, 1},          // -ese
    
    /* 61-70: Common syllables */
    {"ess",  {0}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 0, 0},          // -ess
    {"ette", {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 0},          // -ette
    {"ian",  {0}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 0, 1},           // -ian
    {"ic",   {0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 0, 1},          // -ic
    {"ical", {0}, {300,2200,3000,1,0}, {300,1200,2500,1,0}, 0, 1},           // -ical
    {"ion",  {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 0},           // -ion
    {"ious", {0}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 0, 0},          // -ious
    {"ism",  {0}, {300,2200,3000,1,0}, {250,600,1200,1,3}, 0, 1},            // -ism
    {"ist",  {0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 0, 1},          // -ist
    {"ite",  {0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 0, 1},          // -ite
    
    /* 71-80: Common syllables */
    {"let",  {300,1200,2500,1,0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 1, 0}, // -let
    {"like", {300,1200,2500,1,0}, {300,2200,3000,1,0}, {3000,5000,7000,0,2}, 1, 0}, // -like
    {"ling", {300,1200,2500,1,0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 1, 0}, // -ling
    {"most", {300,900,2400,1,2}, {400,800,2600,1,0}, {3000,5000,7000,0,2}, 1, 1}, // -most
    {"or",   {0}, {400,800,2600,1,0}, {200,1200,2600,1,0}, 0, 0},            // -or
    {"some", {4000,6000,8000,0,1}, {700,1200,2600,1,0}, {250,600,1200,1,3}, 1, 0}, // -some
    {"th",   {250,2200,3000,0,1}, {0}, {0}, 1, 0},                           // -th (as in "width")
    {"ture", {3000,5000,7000,0,2}, {350,600,2600,1,0}, {200,1200,2600,1,0}, 1, 0}, // -ture
    {"ty",   {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 1, 0},          // -ty
    {"ure",  {0}, {350,600,2600,1,0}, {200,1200,2600,1,0}, 0, 0},            // -ure
    
    /* 81-90: Common syllables */
    {"con",  {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 1, 1}, // con-
    {"com",  {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,600,1200,1,3}, 1, 1}, // com-
    {"per",  {300,900,2400,1,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 1}, // per-
    {"ex",   {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 1, 1}, // ex-
    {"de",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},             // de-
    {"be",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},             // be-
    {"trans",{3000,5000,7000,0,2}, {700,1200,2600,1,0}, {4000,6000,8000,0,1}, 1, 1}, // trans-
    {"inter",{0}, {300,2200,3000,1,0}, {200,1200,2600,1,0}, 0, 1},            // inter-
    {"super",{4000,6000,8000,0,1}, {350,600,2600,1,0}, {200,1200,2600,1,0}, 1, 1}, // super-
    {"sub",  {4000,6000,8000,0,1}, {350,600,2600,1,0}, {300,900,2400,1,2}, 1, 1}, // sub-
    
    /* 91-100: Common syllables */
    {"circum",{3000,5000,7000,0,2}, {400,1200,2600,1,0}, {250,600,1200,1,3}, 1, 1}, // circum-
    {"extra",{3000,5000,7000,0,2}, {700,1200,2600,1,0}, {200,1200,2600,1,0}, 1, 1}, // extra-
    {"intra",{0}, {300,2200,3000,1,0}, {200,1200,2600,1,0}, 0, 1},           // intra-
    {"intro",{0}, {300,2200,3000,1,0}, {400,800,2600,1,0}, 0, 1},            // intro-
    {"macro",{300,900,2400,1,2}, {700,1200,2600,1,0}, {400,800,2600,1,0}, 1, 1}, // macro-
    {"micro",{300,900,2400,1,2}, {300,2200,3000,1,0}, {400,800,2600,1,0}, 1, 1}, // micro-
    {"mid",  {300,900,2400,1,2}, {300,2200,3000,1,0}, {300,900,2400,1,2}, 1, 1}, // mid-
    {"mini", {300,900,2400,1,2}, {300,2200,3000,1,0}, {300,2200,3000,1,0}, 1, 1}, // mini-
    {"multi",{300,900,2400,1,2}, {350,600,2600,1,0}, {3000,5000,7000,0,2}, 1, 1}, // multi-
    {"non",  {250,1500,2600,1,3}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 1, 1}, // non-
    
    /* -------------------------------------------------------------------------
       TOP 50 SINGLE VOWEL SYLLABLES - Most common vowel-consonant combinations
       ------------------------------------------------------------------------- */
    
    /* 101-110: Common CV syllables (Consonant-Vowel) */
    {"ba",   {300,900,2400,1,2}, {700,1200,2600,1,0}, {0}, 1, 0},            // ba
    {"be",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},            // be
    {"bi",   {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},            // bi
    {"bo",   {300,900,2400,1,2}, {400,800,2600,1,0}, {0}, 1, 0},             // bo
    {"bu",   {300,900,2400,1,2}, {350,600,2600,1,0}, {0}, 1, 0},             // bu
    {"ca",   {3000,5000,7000,0,2}, {700,1200,2600,1,0}, {0}, 1, 0},          // ca
    {"ce",   {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 1, 0},          // ce
    {"ci",   {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 1, 0},          // ci
    {"co",   {3000,5000,7000,0,2}, {400,800,2600,1,0}, {0}, 1, 0},           // co
    {"cu",   {3000,5000,7000,0,2}, {350,600,2600,1,0}, {0}, 1, 0},           // cu
    
    /* 111-120: More CV syllables */
    {"da",   {300,1200,2600,1,2}, {700,1200,2600,1,0}, {0}, 1, 0},           // da
    {"de",   {300,1200,2600,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},           // de
    {"di",   {300,1200,2600,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},           // di
    {"do",   {300,1200,2600,1,2}, {400,800,2600,1,0}, {0}, 1, 0},            // do
    {"du",   {300,1200,2600,1,2}, {350,600,2600,1,0}, {0}, 1, 0},            // du
    {"fa",   {400,2500,4000,0,1}, {700,1200,2600,1,0}, {0}, 1, 0},           // fa
    {"fe",   {400,2500,4000,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},           // fe
    {"fi",   {400,2500,4000,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},           // fi
    {"fo",   {400,2500,4000,0,1}, {400,800,2600,1,0}, {0}, 1, 0},            // fo
    {"fu",   {400,2500,4000,0,1}, {350,600,2600,1,0}, {0}, 1, 0},            // fu
    
    /* 121-130: More CV syllables */
    {"ga",   {250,800,2200,1,2}, {700,1200,2600,1,0}, {0}, 1, 0},            // ga
    {"ge",   {250,800,2200,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},            // ge
    {"gi",   {250,800,2200,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},            // gi
    {"go",   {250,800,2200,1,2}, {400,800,2600,1,0}, {0}, 1, 0},             // go
    {"gu",   {250,800,2200,1,2}, {350,600,2600,1,0}, {0}, 1, 0},             // gu
    {"ha",   {2000,3500,5000,0,1}, {700,1200,2600,1,0}, {0}, 1, 0},          // ha
    {"he",   {2000,3500,5000,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},          // he
    {"hi",   {2000,3500,5000,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},          // hi
    {"ho",   {2000,3500,5000,0,1}, {400,800,2600,1,0}, {0}, 1, 0},           // ho
    {"hu",   {2000,3500,5000,0,1}, {350,600,2600,1,0}, {0}, 1, 0},           // hu
    
    /* 131-140: Common VC syllables (Vowel-Consonant) */
    {"ab",   {0}, {700,1200,2600,1,0}, {300,900,2400,1,2}, 0, 0},            // ab
    {"ac",   {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 0},          // ac
    {"ad",   {0}, {700,1200,2600,1,0}, {300,1200,2600,1,2}, 0, 0},           // ad
    {"af",   {0}, {700,1200,2600,1,0}, {400,2500,4000,0,1}, 0, 0},           // af
    {"ag",   {0}, {700,1200,2600,1,0}, {250,800,2200,1,2}, 0, 0},            // ag
    {"ak",   {0}, {700,1200,2600,1,0}, {150,800,2200,0,2}, 0, 0},            // ak
    {"al",   {0}, {500,1500,2500,1,0}, {300,1200,2500,1,0}, 0, 0},           // al
    {"am",   {0}, {700,1200,2600,1,0}, {250,600,1200,1,3}, 0, 0},            // am
    {"an",   {0}, {700,1200,2600,1,0}, {250,1500,2600,1,3}, 0, 0},           // an
    {"ap",   {0}, {700,1200,2600,1,0}, {300,900,2400,0,2}, 0, 0},            // ap
    
    /* 141-150: More VC syllables */
    {"ar",   {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // ar
    {"as",   {0}, {700,1200,2600,1,0}, {4000,6000,8000,0,1}, 0, 0},          // as
    {"at",   {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 0},          // at
    {"av",   {0}, {700,1200,2600,1,0}, {400,2500,4000,1,1}, 0, 0},           // av
    {"aw",   {0}, {500,1500,2500,1,0}, {300,900,2400,1,0}, 0, 0},            // aw
    {"ax",   {0}, {700,1200,2600,1,0}, {2000,4000,6000,0,1}, 0, 0},          // ax
    {"az",   {0}, {700,1200,2600,1,0}, {4000,6000,8000,1,1}, 0, 0},          // az
    {"eb",   {0}, {500,1500,2500,1,0}, {300,900,2400,1,2}, 0, 0},            // eb
    {"ec",   {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 0},          // ec
    {"ed",   {0}, {500,1500,2500,1,0}, {300,1200,2600,1,2}, 0, 0},           // ed
    
    /* Additional single vowel syllables for completeness */
    {"a",    {0}, {700,1200,2600,1,0}, {0}, 0, 0},                           // a
    {"e",    {0}, {500,1500,2500,1,0}, {0}, 0, 0},                           // e
    {"i",    {0}, {300,2200,3000,1,0}, {0}, 0, 0},                           // i
    {"o",    {0}, {400,800,2600,1,0}, {0}, 0, 0},                            // o
    {"u",    {0}, {350,600,2600,1,0}, {0}, 0, 0},                            // u
    {"y",    {0}, {300,2200,3000,1,0}, {0}, 0, 0},                           // y
    {"ar",   {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // ar
    {"or",   {0}, {400,800,2600,1,0}, {200,1200,2600,1,0}, 0, 0},            // or
    {"er",   {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0, 0},           // er
    {"ur",   {0}, {350,600,2600,1,0}, {200,1200,2600,1,0}, 0, 0}             // ur
};
int syll_table_count = sizeof(syll_table)/sizeof(SyllEntry);

/* Find a syllable from syll_table at text[idx].
   Returns pointer to entry and sets bytes_advanced (consumed bytes) or NULL if none. */
SyllEntry *find_syllable_at(const char *text, long fsize, long idx, int *bytes_advanced){
    /* First try to match longer syllables (5+ characters) */
    for(int s=0;s<syll_table_count;s++){
        int adv = 0;
        if(strlen(syll_table[s].str) >= 5 && 
           match_mapped_sequence(text, fsize, idx, syll_table[s].str, &adv) && adv > 0){
            *bytes_advanced = adv;
            return &syll_table[s];
        }
    }
    
    /* Then try medium syllables (3-4 characters) */
    for(int s=0;s<syll_table_count;s++){
        int adv = 0;
        if(strlen(syll_table[s].str) >= 3 && strlen(syll_table[s].str) <= 4 && 
           match_mapped_sequence(text, fsize, idx, syll_table[s].str, &adv) && adv > 0){
            *bytes_advanced = adv;
            return &syll_table[s];
        }
    }
    
    /* Finally try short syllables (1-2 characters) */
    for(int s=0;s<syll_table_count;s++){
        int adv = 0;
        if(strlen(syll_table[s].str) <= 2 && 
           match_mapped_sequence(text, fsize, idx, syll_table[s].str, &adv) && adv > 0){
            *bytes_advanced = adv;
            return &syll_table[s];
        }
    }
    
    *bytes_advanced = 0;
    return NULL;
}

/* Smooth envelope function - uses raised cosine (Hann) window for smoother transitions */
double smooth_envelope(double t, double attack_time, double release_time, double total_time) {
    if (t < attack_time) {
        // Smooth attack using raised cosine
        return 0.5 - 0.5 * cos(PI * t / attack_time);
    } else if (t > total_time - release_time) {
        // Smooth release using raised cosine
        double release_t = (t - (total_time - release_time)) / release_time;
        return 0.5 + 0.5 * cos(PI * release_t);
    }
    return 1.0;
}

/* Improved envelope with smoother transitions */
double improved_envelope(double t, int is_vowel) {
    if (is_vowel) {
        // Vowels: longer, smoother envelope
        if (t < 0.10) {
            // Smooth attack for vowels
            return 0.5 - 0.5 * cos(PI * t / 0.10);
        } else if (t > 0.85) {
            // Smooth release for vowels
            double release_t = (t - 0.85) / 0.15;
            return 0.5 + 0.5 * cos(PI * release_t);
        }
    } else {
        // Consonants: slightly different envelope
        if (t < 0.08) {
            // Quicker attack for consonants
            return 0.5 - 0.5 * cos(PI * t / 0.08);
        } else if (t > 0.80) {
            // Smooth release for consonants
            double release_t = (t - 0.80) / 0.20;
            return 0.5 + 0.5 * cos(PI * release_t);
        }
    }
    return 1.0;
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
            
            /* Improved envelope with smoother transitions */
            double env = improved_envelope(t, (p.type==0));
            
            /* Additional smoothing for plosives (type 2) */
            if(p.type == 2) {
                // Add a gentle fade-in for plosives to reduce clicking
                if(t < 0.05) env *= (t / 0.05);
            }
            
            y *= env * 0.9;
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[s] = (int16_t)(y * 16000.0);
        }

        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);

        /* small inter-phoneme gap - slightly reduced for smoother flow */
        int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.4);
        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
        if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
    }
}

int main(int argc, char **argv){
    if(argc < 2){ fprintf(stderr,"Usage: %s input.txt\n", argv[0]); return 1; }

    const char *infile = argv[1];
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

    /* iterate over bytes but decode UTF-8 codepoints and map to ASCII letters */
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

        /* --- syllable check: prioritize longer patterns --- */
        int syll_adv = 0;
        SyllEntry *sentry = find_syllable_at(text, fsize, i, &syll_adv);
        if(sentry && syll_adv > 0){
            Ph phs[3];
            phs[0] = sentry->onset;
            phs[1] = sentry->nucleus;
            phs[2] = sentry->coda;
            play_syllable(pcm, phs, 3, sentry);
            i += syll_adv;
            /* after syllable: short letter gap */
            int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.5);
            int16_t *gap = calloc(gap_samples, sizeof(int16_t));
            if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
            continue;
        }

        /* Map current codepoint to a letter */
        char mapped;
        int mapped_n = map_codepoint_to_letter(cp, &mapped);
        if(mapped_n == 0){
            /* not a letter we handle: skip */
            i += cp_len;
            continue;
        }

        /* Detect multi-letter segments: prefer trigraphs, then digraphs */
        int seg_bytes = cp_len;
        char seg_buf[4] = {0};
        int seg_chars = 0;

        /* copy mapped letter of current codepoint into seg_buf */
        seg_buf[seg_chars++] = toupper((unsigned char)mapped);

        /* attempt to match English digraphs and trigraphs */
        int adv = 0;
        
        /* Try trigraphs first */
        if(match_mapped_sequence(text, fsize, i, "SCH", &adv) && adv > 0){
            seg_chars = 3;
            seg_buf[0] = 'S'; seg_buf[1] = 'C'; seg_buf[2] = 'H';
            seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "TCH", &adv) && adv > 0){
            seg_chars = 3;
            seg_buf[0] = 'T'; seg_buf[1] = 'C'; seg_buf[2] = 'H';
            seg_bytes = adv;
        } 
        /* Try digraphs */
        else if(match_mapped_sequence(text, fsize, i, "TH", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='T'; seg_buf[1]='H'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "SH", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='S'; seg_buf[1]='H'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "CH", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='C'; seg_buf[1]='H'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "PH", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='P'; seg_buf[1]='H'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "WH", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='W'; seg_buf[1]='H'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "AI", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='A'; seg_buf[1]='I'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "AY", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='A'; seg_buf[1]='Y'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "EE", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='E'; seg_buf[1]='E'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "EA", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='E'; seg_buf[1]='A'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "OU", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='O'; seg_buf[1]='U'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "OO", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='O'; seg_buf[1]='O'; seg_bytes = adv;
        } else if(match_mapped_sequence(text, fsize, i, "OA", &adv) && adv > 0){
            seg_chars = 2; seg_buf[0]='O'; seg_buf[1]='A'; seg_bytes = adv;
        } else {
            /* single mapped letter already in seg_buf */
        }

        /* Build phoneme p for the segment */
        Ph p;
        int is_diph = 0;
        
        if(seg_chars >= 3){
            if(seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){
                p = (Ph){1200,2500,3500,0,1};  // SH sound
                is_diph = 1;
            } else if(seg_buf[0]=='T' && seg_buf[1]=='C' && seg_buf[2]=='H'){
                p = (Ph){800,2000,3000,0,2};   // CH sound
                is_diph = 1;
            }
        } else if(seg_chars==2){
            is_diph = 1;
            if(seg_buf[0]=='T' && seg_buf[1]=='H'){
                p = (Ph){250,2200,3000,0,1};   // voiceless TH
            } else if(seg_buf[0]=='S' && seg_buf[1]=='H'){
                p = (Ph){1200,2500,3500,0,1};  // SH
            } else if(seg_buf[0]=='C' && seg_buf[1]=='H'){
                p = (Ph){800,2000,3000,0,2};   // CH
            } else if(seg_buf[0]=='P' && seg_buf[1]=='H'){
                p = (Ph){400,2500,4000,0,1};   // F sound
            } else if(seg_buf[0]=='W' && seg_buf[1]=='H'){
                p = (Ph){2000,3500,5000,0,1};  // W/H combination
            } else if(seg_buf[0]=='A' && seg_buf[1]=='I'){
                p = choose_vowel_variant('A'); // long A
            } else if(seg_buf[0]=='A' && seg_buf[1]=='Y'){
                p = choose_vowel_variant('A'); // long A
            } else if(seg_buf[0]=='E' && seg_buf[1]=='E'){
                p = choose_vowel_variant('E'); // long E
            } else if(seg_buf[0]=='E' && seg_buf[1]=='A'){
                p = choose_vowel_variant('E'); // long E
            } else if(seg_buf[0]=='O' && seg_buf[1]=='U'){
                p = choose_vowel_variant('O'); // OW sound
            } else if(seg_buf[0]=='O' && seg_buf[1]=='O'){
                p = vowel_variants_U[0];       // OO sound
            } else if(seg_buf[0]=='O' && seg_buf[1]=='A'){
                p = choose_vowel_variant('O'); // long O
            } else {
                p = map_ph[seg_buf[0]-'A'];
            }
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
        /* lookahead to determine end_of_word */
        long lookahead_idx = i + seg_bytes;
        int end_of_word = 0;
        if(lookahead_idx >= fsize) end_of_word = 1;
        else {
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, lookahead_idx, fsize, &la_cp_len);
            if(la_cp < 0) end_of_word = 1;
            else {
                char la_map;
                int la_n = map_codepoint_to_letter(la_cp, &la_map);
                if(la_n == 0) end_of_word = 1;
            }
        }
        /* Smoother pitch transition for end of word */
        double pitch_end = pitch;
        if (end_of_word) {
            pitch_end = pitch * 0.9; /* Gentle drop at end of word */
        } else {
            pitch_end = pitch * 1.02; /* Slight rise within word */
        }

        /* Reset prev_in per segment to avoid cross-segment leakage */
        double prev_in = 0.0;
        double phase = 0.0;
        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            /* Smoother pitch transition curve */
            double f0 = pitch + (pitch_end - pitch) * (1.0 - cos(PI * t)) / 2.0;
            
            double src = 0.0;
            if(p.voiced){
                src = glottal_next(&phase, f0);
            } else {
                src = noise_shaped(p.type);
            }
            
            /* Smoother burst for plosives */
            if(p.type==2 && s < (int)((0.015 / SPEED_FACTOR) * SR)){
                double burst_factor = 1.0 - (double)s / ((0.015 / SPEED_FACTOR) * SR);
                double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * burst_factor * burst_factor; /* Quadratic decay */
                src += burst * 0.7; /* Reduced burst amplitude */
            }
            
            double in_pe = src - PRE_EMPH * prev_in;
            prev_in = src;
            double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);
            
            /* Improved envelope with cosine-shaped transitions */
            double env = 1.0;
            
            /* Different envelope shapes based on phoneme type */
            if (p.type == 0) { /* Vowels */
                if (t < 0.12) {
                    env = 0.5 - 0.5 * cos(PI * t / 0.12);
                } else if (t > 0.82) {
                    double release_t = (t - 0.82) / 0.18;
                    env = 0.5 + 0.5 * cos(PI * release_t);
                }
            } else if (p.type == 1 || p.type == 3) { /* Fricatives and nasals */
                if (t < 0.08) {
                    env = 0.5 - 0.5 * cos(PI * t / 0.08);
                } else if (t > 0.78) {
                    double release_t = (t - 0.78) / 0.22;
                    env = 0.5 + 0.5 * cos(PI * release_t);
                }
            } else { /* Plosives */
                if (t < 0.05) {
                    env = t / 0.05; /* Linear attack for plosives */
                } else if (t > 0.75) {
                    double release_t = (t - 0.75) / 0.25;
                    env = 0.5 + 0.5 * cos(PI * release_t);
                }
            }
            
            /* Additional smoothing: apply gentle low-pass to envelope for extra smoothness */
            static double env_smooth = 0.0;
            double alpha = 0.1; /* Smoothing factor */
            env_smooth = alpha * env + (1.0 - alpha) * env_smooth;
            env = env_smooth;
            
            y *= env * 0.9;
            
            /* Soft clipping for smoother saturation */
            if (y > 0.9) y = 0.9 + (y - 0.9) * 0.3;
            if (y < -0.9) y = -0.9 + (y + 0.9) * 0.3;
            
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
                char la_map;
                int la_n = map_codepoint_to_letter(la_cp, &la_map);
                if(la_n){
                    /* Smoother gap between letters - reduced for better flow */
                    int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.7);
                    /* Fade in/out the gap for extra smoothness */
                    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                    if(!gap) break;
                    
                    /* Optional: very short fade at gap edges */
                    int fade_samples = gap_samples / 10;
                    if (fade_samples > 5) fade_samples = 5;
                    
                    for (int g = 0; g < fade_samples; g++) {
                        double fade = (double)g / fade_samples;
                        gap[g] = (int16_t)(gap[g] * fade);
                        gap[gap_samples - 1 - g] = (int16_t)(gap[gap_samples - 1 - g] * fade);
                    }
                    
                    play_buffer(pcm, gap, gap_samples);
                    free(gap);
                } else {
                    /* punctuation handling */
                    if(la_cp_len == 1){
                        unsigned char nextch = (unsigned char)la_cp;
                        if(nextch == ',' || nextch == ';' || nextch == ':' || 
                           nextch == '.' || nextch == '!' || nextch == '?'){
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
