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
#define SPEED_FACTOR 2.0
#define DUR_LETTER_BASE 0.30
#define DUR_VOWEL_MULT 1.10
#define DUR_DIPH_MULT 1.20
#define INTER_LETTER_GAP 0.035
#define INTER_WORD_GAP 0.18
#define PAUSE_COMMA 0.28
#define PAUSE_SEMICOLON 0.40
#define PAUSE_PERIOD 0.60
#define PAUSE_EXCL_QUEST 0.70

double GLOTTAL_BANDLIMIT = 0.55;
double PRE_EMPH = 0.985;
double TARGET_RMS = 0.08;
double PITCH_BASE = 110.0;
double PITCH_VARIANCE = 6.0;

/* --- Extended types --- */
typedef struct {
    double f1,f2,f3;        /* center frequencies */
    double bw1,bw2,bw3;     /* explicit bandwidths */
    double anti_f;          /* anti-formant center (0 = none) */
    double anti_bw;         /* anti-formant bandwidth */
    double formant_glide;   /* glide ratio across phoneme */
    double breathiness;     /* 0..1 noise mixed into voiced source */
    double turbulence;      /* 0..1 strength of turbulence bands */
    int voiced;
    int type;
} Ph;

typedef struct {
    double aspiration_level;
    double burst_level;
    double frication_level;
    double nasal_coupling;
    double notch_freq;
    double notch_bw;
    double formant_glide_ratio;
    double jitter_cents;
    double shimmer;
    double spectral_tilt;
    double anti_gain;        /* strength of anti-formant (zero) */
    double breath_noise_tilt;/* tilt applied to breath noise */
} SDParams;

/* --- Resonator BQ --- */
typedef struct { double f, bw, r, theta, s1, s2; } BQ;

void bq_init(BQ *b, double freq, double bw){
    double bw_adj = bw * 0.75;
    b->f = freq; b->bw = bw_adj;
    b->r = exp(-PI*bw_adj/SR);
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

/* --- Biquad notch --- */
typedef struct { double a0,a1,a2,b1,b2; double z1,z2; } Biquad;
void biquad_notch_init(Biquad *bq, double fs, double f0, double bw){
    if(f0 <= 0.0 || bw <= 0.0){ bq->a0=1; bq->a1=bq->a2=bq->b1=bq->b2=0; bq->z1=bq->z2=0; return; }
    double r = exp(-PI * bw / fs);
    double theta = 2.0 * PI * f0 / fs;
    bq->a0 = 1.0;
    bq->a1 = -2.0 * cos(theta);
    bq->a2 = 1.0;
    bq->b1 = -2.0 * r * cos(theta);
    bq->b2 = r * r;
    bq->z1 = bq->z2 = 0.0;
}
double biquad_process(Biquad *bq, double in){
    double out = bq->a0*in + bq->a1*bq->z1 + bq->a2*bq->z2 - bq->b1*bq->z1 - bq->b2*bq->z2;
    bq->z2 = bq->z1;
    bq->z1 = in;
    return out;
}

/* --- Utilities --- */
static inline double cents_to_ratio(double cents){ return pow(2.0, cents/1200.0); }
double white_noise(){ return ((rand()/(double)RAND_MAX)*2.0 - 1.0); }

double band_limited_noise(double *lp_state, double cutoff){
    double n = white_noise();
    double alpha = exp(-2.0*PI*cutoff/SR);
    *lp_state = alpha * (*lp_state) + (1.0 - alpha) * n;
    return *lp_state;
}

double generate_aspiration(double *asp_state, double level, double spectral_tilt){
    double n = band_limited_noise(asp_state, 8000.0);
    double tilt_factor = pow(0.5, -spectral_tilt/6.0);
    double alpha = exp(-2.0*PI*(8000.0/tilt_factor)/SR);
    *asp_state = alpha * (*asp_state) + (1.0 - alpha) * n;
    return (*asp_state) * level;
}

double generate_burst(int sample_idx, int burst_len, double burst_level){
    if(sample_idx >= burst_len) return 0.0;
    double env = 1.0 - (double)sample_idx / (double)burst_len;
    double n = white_noise();
    return n * burst_level * env;
}

double nasal_resonator(BQ *nasal_bq, double in){
    return bq_process(nasal_bq, in) * 0.6;
}

/* --- Glottal LF-like source and voiced wrapper --- */
double glottal_lf(double *phase, double f0, double open_ratio, double skew, double amplitude){
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;
    double phi = *phase;
    double g = 0.0;
    double to = open_ratio;
    if(phi < to){
        double x = phi / to;
        g = amplitude * sin(PI * pow(x, 1.0 + skew));
    } else {
        double x = (phi - to) / (1.0 - to);
        g = amplitude * (1.0 - x) * 0.2;
    }
    return g;
}

double voiced_source(double *phase, double base_f0, double jitter_cents, double shimmer_depth, double breathiness){
    double jitter = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * jitter_cents;
    double f0 = base_f0 * cents_to_ratio(jitter);
    double open_ratio = 0.6;
    double skew = 0.2 * ((rand()/(double)RAND_MAX)*2.0 - 1.0);
    double amp = 0.9 * (1.0 + shimmer_depth * (((rand()/(double)RAND_MAX)*2.0 - 1.0)));
    double glot = glottal_lf(phase, f0, open_ratio, skew, amp);
    if(breathiness > 0.0001){
        double n = white_noise() * breathiness * 0.6;
        glot = glot * (1.0 - breathiness) + n;
    }
    static double glot_state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;
    glot_state = alpha * glot_state + (1.0 - alpha) * glot;
    return glot_state;
}

/* Backwards-compatible jittered saw (kept) */
double generate_voiced_with_jitter(double *phase, double base_f0, double jitter_cents, double shimmer_depth){
    double jitter = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * jitter_cents;
    double f0 = base_f0 * cents_to_ratio(jitter);
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;
    double saw = 2.0 * (*phase) - 1.0;
    double mod = 1.0 + shimmer_depth * (0.5 * ((rand()/(double)RAND_MAX) - 0.5));
    static double state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;
    state = alpha * state + (1.0 - alpha) * saw;
    return state * 0.9 * mod;
}

/* --- Tuned SDParams presets (higher-frequency oriented remain same structure) --- */
SDParams SD_DEFAULT = {
    .aspiration_level = 0.02,
    .burst_level      = 0.00,
    .frication_level  = 0.00,
    .nasal_coupling   = 0.00,
    .notch_freq       = 0.0,
    .notch_bw         = 0.0,
    .formant_glide_ratio = 0.0,
    .jitter_cents     = 4.0,
    .shimmer          = 0.008,
    .spectral_tilt    = -6.0,
    .anti_gain        = 0.0,
    .breath_noise_tilt= -3.0
};
SDParams SD_PLOSIVE  = {
    .aspiration_level = 0.14,
    .burst_level      = 0.95,
    .frication_level  = 0.06,
    .nasal_coupling   = 0.00,
    .notch_freq       = 0.0,
    .notch_bw         = 0.0,
    .formant_glide_ratio = 0.0,
    .jitter_cents     = 10.0,
    .shimmer          = 0.020,
    .spectral_tilt    = -8.0,
    .anti_gain        = 0.0,
    .breath_noise_tilt= -6.0
};
SDParams SD_FRIC     = {
    .aspiration_level = 0.04,
    .burst_level      = 0.00,
    .frication_level  = 0.92,
    .nasal_coupling   = 0.00,
    .notch_freq       = 0.0,
    .notch_bw         = 0.0,
    .formant_glide_ratio = 0.0,
    .jitter_cents     = 3.0,
    .shimmer          = 0.010,
    .spectral_tilt    = -4.0,
    .anti_gain        = 0.0,
    .breath_noise_tilt= -2.0
};
SDParams SD_NASAL    = {
    .aspiration_level = 0.03,
    .burst_level      = 0.00,
    .frication_level  = 0.06,
    .nasal_coupling   = 0.75,
    .notch_freq       = 1200.0,
    .notch_bw         = 350.0,
    .formant_glide_ratio = 0.01,
    .jitter_cents     = 4.0,
    .shimmer          = 0.012,
    .spectral_tilt    = -10.0,
    .anti_gain        = 0.7,
    .breath_noise_tilt= -5.0
};
SDParams SD_APPROX   = {
    .aspiration_level = 0.02,
    .burst_level      = 0.00,
    .frication_level  = 0.08,
    .nasal_coupling   = 0.05,
    .notch_freq       = 0.0,
    .notch_bw         = 0.0,
    .formant_glide_ratio = 0.02,
    .jitter_cents     = 3.0,
    .shimmer          = 0.009,
    .spectral_tilt    = -6.0,
    .anti_gain        = 0.15,
    .breath_noise_tilt= -3.0
};

/* --- Vowel variants and phoneme presets with higher frequencies (approx +25%) --- */
/* Each Ph: f1,f2,f3, bw1,bw2,bw3, anti_f,anti_bw, formant_glide, breathiness, turbulence, voiced, type */

Ph vowel_variants_A_DE[3] = {
    {940,1500,3250, 75,113,162, 0.0,0.0, 0.015, 0.02, 0.05, 1, 0},
    {900,1560,3375, 73,119,169, 0.0,0.0, 0.018, 0.025,0.06, 1, 0},
    {875,1438,3125, 78,110,160, 0.0,0.0, 0.012, 0.018,0.04, 1, 0}
};
Ph vowel_variants_E_DE[3] = {
    {625,2125,3125, 69,125,175, 0.0,0.0, 0.012, 0.015,0.04, 1, 0},
    {600,2000,3000, 65,119,169, 0.0,0.0, 0.010, 0.012,0.03, 1, 0},
    {650,2188,3250, 73,131,181, 0.0,0.0, 0.014, 0.018,0.05, 1, 0}
};
Ph vowel_variants_I_DE[3] = {
    {350,2625,3625, 50,113,150,  0.0,0.0, 0.010, 0.01, 0.03, 1, 0},
    {375,2750,3750, 48,115,153,  0.0,0.0, 0.012, 0.012,0.035,1, 0},
    {325,2500,3500, 52,110,148,  0.0,0.0, 0.008, 0.009,0.025,1, 0}
};
Ph vowel_variants_O_DE[3] = {
    {500,1000,3250, 63,100,175,   0.0,0.0, 0.013, 0.02, 0.04, 1, 0},
    {525,1063,3375, 60,103,181,   0.0,0.0, 0.015, 0.022,0.045,1, 0},
    {475,975,3125, 65,98,169,     0.0,0.0, 0.011, 0.018,0.035,1, 0}
};
Ph vowel_variants_U_DE[3] = {
    {438,750,3375, 56,88,188,   0.0,0.0, 0.011, 0.025,0.03, 1, 0},
    {425,725,3250, 55,85,186,   0.0,0.0, 0.009, 0.02, 0.028,1, 0},
    {462,813,3500, 57,90,190,   0.0,0.0, 0.013, 0.03, 0.035,1, 0}
};

/* --- map_ph table (higher-frequency tuned) --- */
static Ph map_ph[26];

void init_map(){
    for(int i=0;i<26;i++){
        map_ph[i].f1 = 625.0;
        map_ph[i].f2 = 1875.0;
        map_ph[i].f3 = 3125.0;
        map_ph[i].bw1 = 75.0;
        map_ph[i].bw2 = 113.0;
        map_ph[i].bw3 = 162.0;
        map_ph[i].anti_f = 0.0;
        map_ph[i].anti_bw = 0.0;
        map_ph[i].formant_glide = 0.0;
        map_ph[i].breathiness = 0.01;
        map_ph[i].turbulence = 0.02;
        map_ph[i].voiced = 1;
        map_ph[i].type = 0;
    }

    map_ph['A'-'A'] = (Ph){940,1500,3250, 75,113,162, 0.0,0.0, 0.015, 0.02, 0.05, 1, 0};
    map_ph['B'-'A'] = (Ph){375,1125,3000, 75,150,225, 0.0,0.0, 0.002, 0.00, 0.02, 1, 2};
    map_ph['C'-'A'] = (Ph){500,2500,3750, 100,250,375, 0.0,0.0, 0.0, 0.00, 0.15, 0, 1};
    map_ph['D'-'A'] = (Ph){375,1125,3000, 75,150,225, 0.0,0.0, 0.002, 0.00, 0.02, 1, 2};
    map_ph['F'-'A'] = (Ph){500,3750,6250, 100,500,875,  0.0,0.0, 0.0, 0.00, 0.6, 0, 1};
    map_ph['G'-'A'] = (Ph){312,1000,2750, 88,163,238, 0.0,0.0, 0.002, 0.00, 0.02, 1, 2};
    map_ph['H'-'A'] = (Ph){2500,4375,6250, 500,875,1250, 0.0,0.0, 0.0, 0.00, 0.25, 0, 1};
    map_ph['J'-'A'] = (Ph){375,1125,3000, 75,150,225, 0.0,0.0, 0.002, 0.00, 0.02, 1, 2};
    map_ph['K'-'A'] = (Ph){188,1000,2750, 100,175,250, 0.0,0.0, 0.002, 0.00, 0.02, 0, 2};
    map_ph['L'-'A'] = (Ph){375,1500,3125, 63,150,225, 0.0,0.0, 0.01, 0.01, 0.08, 1, 0};
    map_ph['M'-'A'] = (Ph){312,750,1500, 50,100,150, 1500.0,438.0, 0.008, 0.01, 0.02, 1, 3};
    map_ph['N'-'A'] = (Ph){312,1875,3250, 56,113,175, 1500.0,438.0, 0.006, 0.008,0.02, 1, 3};
    map_ph['P'-'A'] = (Ph){375,1125,3000, 75,150,225, 0.0,0.0, 0.002, 0.00, 0.02, 0, 2};
    map_ph['Q'-'A'] = (Ph){375,1125,3000, 75,150,225, 0.0,0.0, 0.002, 0.00, 0.02, 1, 2};
    map_ph['R'-'A'] = (Ph){250,1500,3250, 75,175,250, 1000.0,375.0, 0.03, 0.02, 0.10, 1, 0};
    map_ph['S'-'A'] = (Ph){5000,7500,10000, 750,1125,1500, 0.0,0.0, 0.0, 0.00, 1.0, 0, 1};
    map_ph['T'-'A'] = (Ph){3750,6250,8750, 375,750,1125, 0.0,0.0, 0.002, 0.00, 0.02, 0, 2};
    map_ph['V'-'A'] = (Ph){500,3750,6250, 100,500,875,  0.0,0.0, 0.0, 0.00, 0.5, 1, 1};
    map_ph['W'-'A'] = (Ph){375,1125,3000, 63,138,200, 0.0,0.0, 0.01, 0.02, 0.06, 1, 0};
    map_ph['X'-'A'] = (Ph){2500,5000,7500, 375,750,1125, 0.0,0.0, 0.0, 0.00, 0.25, 0, 1};
    map_ph['Y'-'A'] = (Ph){375,2750,3750, 50,113,150,  0.0,0.0, 0.01, 0.01, 0.04, 1, 0};
    map_ph['Z'-'A'] = (Ph){5000,7500,10000, 750,1125,1500, 0.0,0.0, 0.0, 0.00, 0.9, 1, 1};
}

/* --- UTF-8 helpers and mapping (kept) --- */
int utf8_decode_codepoint(const char *s, long idx, long fsize, int *cp_len){
    if(idx >= fsize) return -1;
    unsigned char c0 = (unsigned char)s[idx];
    if(c0 < 0x80){ *cp_len = 1; return c0; }
    else if((c0 & 0xE0) == 0xC0 && idx+1 < fsize){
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

int map_codepoint_to_letters_de(int cp, char out[2]){
    if(cp <= 0x7F){
        unsigned char ch = (unsigned char)cp;
        if(isalpha(ch)){ out[0] = (char)toupper(ch); return 1; }
        return 0;
    }
    if(cp == 0x00C4 || cp == 0x00E4){ out[0] = 'A'; return 1; }
    if(cp == 0x00D6 || cp == 0x00F6){ out[0] = 'O'; return 1; }
    if(cp == 0x00DC || cp == 0x00FC){ out[0] = 'U'; return 1; }
    if(cp == 0x00DF){ out[0] = 'S'; out[1] = 'S'; return 2; }
    return 0;
}

int peek_mapped_letters_de(const char *text, long fsize, long idx, char buf[2], int *bytes_consumed){
    int cp_len = 0;
    int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
    if(cp < 0) return 0;
    int n = map_codepoint_to_letters_de(cp, buf);
    if(n > 0) *bytes_consumed = cp_len;
    else *bytes_consumed = cp_len;
    return n;
}

int match_mapped_sequence_de(const char *text, long fsize, long idx, const char *pattern, int *bytes_advanced){
    long cur = idx;
    int patlen = strlen(pattern);
    int p = 0;
    *bytes_advanced = 0;
    while(p < patlen && cur < fsize){
        char mapped[2];
        int consumed = 0;
        int n = peek_mapped_letters_de(text, fsize, cur, mapped, &consumed);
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

/* --- Syllable table (updated to use extended Ph fields) --- */
typedef struct {
    const char *str;
    Ph onset;
    Ph nucleus;
    Ph coda;
    int onset_is_syllabic;
    int nucleus_is_stressed;
} SyllEntry;

SyllEntry syll_table[] = {
    {"der", {375,1125,3000,75,150,225,0,0,0.0,0.0,0.02,1,2}, {625,1875,3125,69,125,175,0,0,0.0,0.0,0.04,1,0}, {250,1500,3250,75,175,162,0,0,0.0,0.0,0.02,1,0}, 1, 0},
    {"die", {375,1125,3000,75,150,225,0,0,0.0,0.0,0.02,1,2}, {375,2750,3750,50,113,150,0,0,0.0,0.0,0.03,1,0}, {0}, 1, 0},
    {"und", {375,1125,3000,75,150,225,0,0,0.0,0.0,0.02,1,2}, {375,2750,3750,50,113,150,0,0,0.0,0.0,0.03,1,0}, {375,1500,3250,56,113,175,1500,438,0.006,0.008,0.02,1,3}, 1, 0},
    {"ung", {0}, {375,2750,3750,50,113,150,0,0,0.0,0.0,0.03,1,0}, {312,1875,3250,56,113,175,1500,438,0.006,0.008,0.02,1,3}, 0, 1},
    {"lich",{0}, {625,1875,3125,69,125,175,0,0,0.0,0.0,0.02,1,0}, {3750,6250,8750,375,750,1125,0,0,0.0,0.0,0.02,0,1}, 0, 0},
    {"keit",{0}, {875,1500,3250,75,113,162,0,0,0.0,0.0,0.02,1,0}, {3750,6250,8750,375,750,1125,0,0,0.0,0.0,0.02,0,1}, 0, 1},
    {"sch", {1500,3125,4375,375,625,1000,0,0,0.0,0.0,1.0,0,1}, {375,2750,3750,50,113,150,0,0,0.0,0.0,0.03,1,0}, {0}, 1, 0},
    {"ch",  {1000,2500,3750,250,500,750,0,0,0.0,0.0,0.85,0,1}, {0}, {0}, 1, 0},
    {"st",  {375,1125,3000,75,150,225,0,0,0.0,0.0,0.02,1,2}, {0}, {0}, 1, 0},
    {"sp",  {375,1125,3000,75,150,225,0,0,0.0,0.0,0.02,1,2}, {0}, {0}, 1, 0},
    {"ei",  {0}, {875,1500,3250,69,119,175,0,0,0.02,0.02,0.06,1,0}, {0}, 0, 1},
    {"au",  {0}, {625,1875,3125,75,125,175,0,0,0.02,0.03,0.07,1,0}, {0}, 0, 1},
    {"ie",  {0}, {375,2750,3750,50,113,150,0,0,0.018,0.015,0.05,1,0}, {0}, 0, 1},
    {"a",   {0}, {940,1500,3250,75,113,162,0,0,0.015,0.02,0.05,1,0}, {0}, 0, 0},
    {"e",   {0}, {625,2125,3125,69,125,175,0,0,0.012,0.015,0.04,1,0}, {0}, 0, 0},
    {"i",   {0}, {375,2750,3750,50,113,150,0,0,0.010,0.01,0.03,1,0}, {0}, 0, 0},
    {"o",   {0}, {500,1000,3250,63,100,175,0,0,0.013,0.02,0.04,1,0}, {0}, 0, 0},
    {"u",   {0}, {438,750,3375,56,88,188,0,0,0.011,0.025,0.03,1,0}, {0}, 0, 0}
};
int syll_table_count = sizeof(syll_table)/sizeof(SyllEntry);

SyllEntry *find_syllable_at_de(const char *text, long fsize, long idx, int *bytes_advanced){
    for(int s=0;s<syll_table_count;s++){
        int adv = 0;
        if(match_mapped_sequence_de(text, fsize, idx, syll_table[s].str, &adv) && adv > 0){
            *bytes_advanced = adv;
            return &syll_table[s];
        }
    }
    *bytes_advanced = 0;
    return NULL;
}

/* sd_for_ph_de: choose SDParams based on phoneme type and letter */
SDParams sd_for_ph_de(Ph p, char letter){
    if(p.type == 2){ SDParams s = SD_PLOSIVE; if(!p.voiced) s.aspiration_level *= 1.2; return s; }
    if(p.type == 1){ SDParams s = SD_FRIC; if(letter=='S') s.spectral_tilt = -3.0; return s; }
    if(p.type == 3){ SDParams s = SD_NASAL; return s; }
    SDParams s = SD_APPROX;
    if(letter=='A'||letter=='E'||letter=='I'||letter=='O'||letter=='U'){ s.jitter_cents = 3.5; s.shimmer = 0.007; }
    return s;
}

/* --- ALSA setup and playback --- */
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

/* --- Pause helper --- */
void play_pause_for_punct(snd_pcm_t *pcm, char punct){
    double pause_s = INTER_WORD_GAP / SPEED_FACTOR;
    if(punct == ',') pause_s = PAUSE_COMMA / SPEED_FACTOR;
    else if(punct == ';' || punct == ':') pause_s = PAUSE_SEMICOLON / SPEED_FACTOR;
    else if(punct == '.' ) pause_s = PAUSE_PERIOD / SPEED_FACTOR;
    else if(punct == '!' || punct == '?') pause_s = PAUSE_EXCL_QUEST / SPEED_FACTOR;
    int gap_samples = (int)(pause_s * SR);
    if(gap_samples <= 0) return;
    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
    if(!gap) return;
    play_buffer(pcm, gap, gap_samples);
    free(gap);
}

/* --- play_syllable_de: updated to use extended Ph and SDParams --- */
void play_syllable_de(snd_pcm_t *pcm, Ph phs[3], int count, SyllEntry *entry){
    for(int pi=0; pi<count; pi++){
        Ph p = phs[pi];
        if(p.f1==0 && p.f2==0 && p.f3==0) continue;
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        int is_vowel = 0;
        if(pi==1){ dur *= DUR_VOWEL_MULT; is_vowel = 1; if(entry && entry->nucleus_is_stressed) dur *= 1.12; }
        else dur *= 0.6;
        int samples = (int)(dur * SR); if(samples<=0) samples=1;
        int16_t *out = malloc(sizeof(int16_t)*samples); if(!out) return;

        SDParams sd = sd_for_ph_de(p, 0);

        /* formant resonators */
        BQ b1,b2,b3;
        double bw1 = (p.bw1>0? p.bw1 : (p.type==0?60.0:120.0));
        double bw2 = (p.bw2>0? p.bw2 : (p.type==0?90.0:160.0));
        double bw3 = (p.bw3>0? p.bw3 : (p.type==0?130.0:200.0));
        double f1_start = p.f1>0? p.f1 : 500.0;
        double f2_start = p.f2>0? p.f2 : 1500.0;
        double f3_start = p.f3>0? p.f3 : 2500.0;
        double f1_end = f1_start * (1.0 + p.formant_glide);
        double f2_end = f2_start * (1.0 + p.formant_glide*0.6);
        double f3_end = f3_start * (1.0 + p.formant_glide*0.3);
        bq_init(&b1, f1_start, bw1);
        bq_init(&b2, f2_start, bw2);
        bq_init(&b3, f3_start, bw3);

        /* anti-formant notch */
        Biquad anti_notch; biquad_notch_init(&anti_notch, SR, p.anti_f, p.anti_bw);

        /* nasal resonator */
        BQ nasal_bq; bq_init(&nasal_bq, 260.0, 80.0);

        /* turbulence bands (higher centers) */
        BQ turb_bq1, turb_bq2;
        bq_init(&turb_bq1, 8000.0, 1400.0); /* raised sibilant band */
        bq_init(&turb_bq2, 4000.0, 1000.0); /* raised lower fricative band */

        double asp_state = 0.0;
        double phase = 0.0;
        int burst_len = (int)(0.0025 * SR); if(burst_len<1) burst_len=1;
        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        if(entry && entry->nucleus_is_stressed && pi==1) pitch += 5.0;
        double pitch_end = pitch + (p.voiced ? 2.0 : -2.0);

        for(int i=0;i<samples;i++){
            double t = (double)i / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;

            double frac = (double)i / (double)samples;
            double cur_f1 = f1_start * (1.0 - frac) + f1_end * frac;
            double cur_f2 = f2_start * (1.0 - frac) + f2_end * frac;
            double cur_f3 = f3_start * (1.0 - frac) + f3_end * frac;
            if(fabs(cur_f1 - b1.f) > 1.0) bq_init(&b1, cur_f1, bw1);
            if(fabs(cur_f2 - b2.f) > 1.0) bq_init(&b2, cur_f2, bw2);
            if(fabs(cur_f3 - b3.f) > 1.0) bq_init(&b3, cur_f3, bw3);

            double voiced_src = 0.0;
            if(p.voiced) voiced_src = voiced_source(&phase, f0, sd.jitter_cents, sd.shimmer, p.breathiness);

            double asp = generate_aspiration(&asp_state, sd.aspiration_level * (1.0 + p.breathiness*2.0), sd.spectral_tilt);

            double turb_noise = white_noise();
            double turb1 = bq_process(&turb_bq1, turb_noise) * p.turbulence * sd.frication_level;
            double turb2 = bq_process(&turb_bq2, turb_noise) * p.turbulence * sd.frication_level * 0.6;
            double fric = turb1 + turb2;

            double burst = 0.0;
            if(sd.burst_level > 0.0 && i < burst_len) burst = generate_burst(i, burst_len, sd.burst_level);

            double src_mix = voiced_src * (1.0 - p.breathiness) + asp + fric + burst;

            if(sd.notch_freq > 0.0) src_mix = biquad_process(&anti_notch, src_mix);

            if(p.anti_f > 0.0){
                double anti = biquad_process(&anti_notch, src_mix) * sd.anti_gain;
                src_mix = src_mix - anti;
            }

            double nasal = nasal_resonator(&nasal_bq, src_mix) * sd.nasal_coupling;
            double total_in = src_mix * (1.0 - sd.nasal_coupling) + nasal;

            double y = bq_process(&b1, total_in) + bq_process(&b2, total_in) + bq_process(&b3, total_in);

            double env = 1.0;
            if(t < 0.06) env = t / 0.06;
            else if(t > 0.85) env = (1.0 - t) / 0.15;
            if(env < 0) env = 0;
            y *= env * 0.95;

            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[i] = (int16_t)lrint(y * 30000.0);
        }

        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);

        int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.6);
        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
        if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
    }
}

/* --- synth_letter_de --- */
void synth_letter_de(snd_pcm_t *pcm, char letter){
    if(letter < 'A' || letter > 'Z') return;
    Ph p = map_ph[letter - 'A'];
    if(letter=='A' || letter=='E' || letter=='I' || letter=='O' || letter=='U'){
        int r = rand()%3;
        if(letter=='A') p = vowel_variants_A_DE[r];
        if(letter=='E') p = vowel_variants_E_DE[r];
        if(letter=='I') p = vowel_variants_I_DE[r];
        if(letter=='O') p = vowel_variants_O_DE[r];
        if(letter=='U') p = vowel_variants_U_DE[r];
    }
    Ph phs[3]; phs[0]=(Ph){0}; phs[1]=p; phs[2]=(Ph){0};
    play_syllable_de(pcm, phs, 3, NULL);
}

/* --- tts_speak_de: main loop (patched to use richer phoneme model and higher-frequency bands) --- */
void tts_speak_de(snd_pcm_t *pcm, const char *text, long fsize){
    long idx = 0;
    while(idx < fsize){
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
        if(cp < 0){ idx++; continue; }
        if(cp == ' '){
            play_pause_for_punct(pcm, ' ');
            idx += cp_len; continue;
        }
        if(cp == ',' || cp == ';' || cp == ':' || cp == '.' || cp == '!' || cp == '?'){
            play_pause_for_punct(pcm, (char)cp);
            idx += cp_len; continue;
        }
        int adv = 0;
        SyllEntry *entry = find_syllable_at_de(text, fsize, idx, &adv);
        if(entry && adv > 0){
            Ph phs[3]; phs[0]=entry->onset; phs[1]=entry->nucleus; phs[2]=entry->coda;
            play_syllable_de(pcm, phs, 3, entry);
            idx += adv;
            int gap_samples = (int)(INTER_LETTER_GAP / SPEED_FACTOR * SR);
            int16_t *gap = calloc(gap_samples, sizeof(int16_t));
            if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
            continue;
        }
        char mapped[2];
        int mapped_n = map_codepoint_to_letters_de(cp, mapped);
        if(mapped_n == 0){ idx += cp_len; continue; }
        int seg_bytes = cp_len;
        char seg_buf[4] = {0}; int seg_chars = 0;
        for(int k=0;k<mapped_n;k++) seg_buf[seg_chars++] = toupper((unsigned char)mapped[k]);
        int adv2 = 0;
        if(match_mapped_sequence_de(text, fsize, idx, "SCH", &adv2) && adv2>0){
            seg_chars=3; seg_buf[0]='S'; seg_buf[1]='C'; seg_buf[2]='H'; seg_bytes=adv2;
        } else {
            if(match_mapped_sequence_de(text, fsize, idx, "CH", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='C'; seg_buf[1]='H'; seg_bytes=adv2; }
            else if(match_mapped_sequence_de(text, fsize, idx, "ST", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='S'; seg_buf[1]='T'; seg_bytes=adv2; }
            else if(match_mapped_sequence_de(text, fsize, idx, "SP", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='S'; seg_buf[1]='P'; seg_bytes=adv2; }
            else if(match_mapped_sequence_de(text, fsize, idx, "EI", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='E'; seg_buf[1]='I'; seg_bytes=adv2; }
            else if(match_mapped_sequence_de(text, fsize, idx, "AU", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='A'; seg_buf[1]='U'; seg_bytes=adv2; }
            else if(match_mapped_sequence_de(text, fsize, idx, "IE", &adv2) && adv2>0){ seg_chars=2; seg_buf[0]='I'; seg_buf[1]='E'; seg_bytes=adv2; }
        }
        Ph p;
        int is_diph = 0;
        if(seg_chars>=3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){ p=(Ph){1500,3125,4375,375,625,1000,0.0,0.0,0.0,0.0,1.0,0,1}; is_diph=1; }
        else if(seg_chars==2){
            is_diph=1;
            if(seg_buf[0]=='C' && seg_buf[1]=='H') p=(Ph){1000,2500,3750,250,500,750,0.0,0.0,0.0,0.0,0.85,0,1};
            else if(seg_buf[0]=='S' && seg_buf[1]=='T') p=(Ph){375,1125,3000,75,150,225,0.0,0.0,0.0,0.0,0.02,0,2};
            else if(seg_buf[0]=='S' && seg_buf[1]=='P') p=(Ph){375,1125,3000,75,150,225,0.0,0.0,0.0,0.0,0.02,0,2};
            else if(seg_buf[0]=='E' && seg_buf[1]=='I') p = vowel_variants_E_DE[rand()%3];
            else if(seg_buf[0]=='A' && seg_buf[1]=='U') p = vowel_variants_A_DE[rand()%3];
            else if(seg_buf[0]=='I' && seg_buf[1]=='E') p = vowel_variants_I_DE[rand()%3];
            else p = map_ph[seg_buf[0]-'A'];
        } else {
            char up = seg_buf[0];
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                if(up=='A') p = vowel_variants_A_DE[rand()%3];
                if(up=='E') p = vowel_variants_E_DE[rand()%3];
                if(up=='I') p = vowel_variants_I_DE[rand()%3];
                if(up=='O') p = vowel_variants_O_DE[rand()%3];
                if(up=='U') p = vowel_variants_U_DE[rand()%3];
            } else p = map_ph[up - 'A'];
        }

        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        int samples = (int)(dur * SR); if(samples<=0) samples=1;
        int16_t *out = malloc(sizeof(int16_t)*samples); if(!out) break;

        SDParams sd = sd_for_ph_de(p, seg_buf[0]);

        /* formant resonators */
        BQ b1,b2,b3;
        double bw1 = (p.bw1>0? p.bw1 : (p.type==0?60.0:120.0));
        double bw2 = (p.bw2>0? p.bw2 : (p.type==0?90.0:160.0));
        double bw3 = (p.bw3>0? p.bw3 : (p.type==0?130.0:200.0));
        bq_init(&b1, p.f1, bw1);
        bq_init(&b2, p.f2, bw2);
        bq_init(&b3, p.f3, bw3);

        Biquad notch; biquad_notch_init(&notch, SR, sd.notch_freq, sd.notch_bw);
        BQ nasal_bq; bq_init(&nasal_bq, 260.0, 80.0);
        BQ turb_bq1, turb_bq2;
        bq_init(&turb_bq1, 8000.0, 1400.0);
        bq_init(&turb_bq2, 4000.0, 1000.0);

        double asp_state = 0.0;
        double phase = 0.0;
        int burst_len = (int)(0.0025 * SR); if(burst_len<1) burst_len=1;
        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        long lookahead_idx = idx + seg_bytes;
        int end_of_word = 0;
        if(lookahead_idx >= fsize) end_of_word = 1;
        else {
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, lookahead_idx, fsize, &la_cp_len);
            if(la_cp < 0) end_of_word = 1;
            else {
                char la_map[2];
                int la_n = map_codepoint_to_letters_de(la_cp, la_map);
                if(la_n == 0) end_of_word = 1;
            }
        }
        double pitch_end = pitch + (end_of_word ? -6.0 : 4.0);

        double f1_start = p.f1>0? p.f1 : 500.0;
        double f2_start = p.f2>0? p.f2 : 1500.0;
        double f3_start = p.f3>0? p.f3 : 2500.0;
        double f1_end = f1_start * (1.0 + p.formant_glide);
        double f2_end = f2_start * (1.0 + p.formant_glide*0.6);
        double f3_end = f3_start * (1.0 + p.formant_glide*0.3);

        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;

            double frac = (double)s / (double)samples;
            double cur_f1 = f1_start * (1.0 - frac) + f1_end * frac;
            double cur_f2 = f2_start * (1.0 - frac) + f2_end * frac;
            double cur_f3 = f3_start * (1.0 - frac) + f3_end * frac;
            if(fabs(cur_f1 - b1.f) > 1.0) bq_init(&b1, cur_f1, bw1);
            if(fabs(cur_f2 - b2.f) > 1.0) bq_init(&b2, cur_f2, bw2);
            if(fabs(cur_f3 - b3.f) > 1.0) bq_init(&b3, cur_f3, bw3);

            double voiced_src = 0.0;
            if(p.voiced) voiced_src = voiced_source(&phase, f0, sd.jitter_cents, sd.shimmer, p.breathiness);

            double asp = generate_aspiration(&asp_state, sd.aspiration_level, sd.spectral_tilt);

            double turb_noise = white_noise();
            double turb1 = bq_process(&turb_bq1, turb_noise) * p.turbulence * sd.frication_level;
            double turb2 = bq_process(&turb_bq2, turb_noise) * p.turbulence * sd.frication_level * 0.6;
            double fric = turb1 + turb2;

            double burst = 0.0;
            if(sd.burst_level > 0.0 && s < burst_len) burst = generate_burst(s, burst_len, sd.burst_level);

            double src_mix = voiced_src * (1.0 - p.breathiness) + asp + fric + burst;

            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);

            if(p.anti_f > 0.0){
                Biquad anti; biquad_notch_init(&anti, SR, p.anti_f, p.anti_bw);
                double anti_val = biquad_process(&anti, src_mix) * sd.anti_gain;
                src_mix = src_mix - anti_val;
            }

            double nasal = nasal_resonator(&nasal_bq, src_mix) * sd.nasal_coupling;
            double total_in = src_mix * (1.0 - sd.nasal_coupling) + nasal;

            double y = bq_process(&b1, total_in) + bq_process(&b2, total_in) + bq_process(&b3, total_in);

            double env = 1.0;
            if(t < 0.06) env = t / 0.06;
            else if(t > 0.85) env = (1.0 - t) / 0.15;
            if(env < 0) env = 0;
            y *= env * 0.95;

            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[s] = (int16_t)lrint(y * 30000.0);
        }

        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);

        long next_idx = idx + seg_bytes;
        if(next_idx < fsize){
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, next_idx, fsize, &la_cp_len);
            if(la_cp >= 0){
                char la_map[2];
                int la_n = map_codepoint_to_letters_de(la_cp, la_map);
                if(la_n){
                    int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
                    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                    if(!gap) break;
                    play_buffer(pcm, gap, gap_samples);
                    free(gap);
                } else {
                    if(la_cp_len == 1){
                        unsigned char nextch = (unsigned char)la_cp;
                        if(nextch == ',' || nextch == ';' || nextch == ':' || nextch == '.' || nextch == '!' || nextch == '?'){
                            play_pause_for_punct(pcm, nextch);
                            idx = next_idx + la_cp_len;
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
        idx += seg_bytes;
    }
}

/* --- main --- */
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
    tts_speak_de(pcm, text, fsize);
    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}
