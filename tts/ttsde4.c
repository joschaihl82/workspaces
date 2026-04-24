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

// Enhanced parameters for allophonic variations
double GLOTTAL_BANDLIMIT = 0.55;
double PRE_EMPH = 0.985;
double TARGET_RMS = 0.08;
double PITCH_BASE = 110.0;
double PITCH_VARIANCE = 6.0;

// Allophone context tracking
typedef struct {
    char prev_letter;
    char next_letter;
    int position; // 0=initial, 1=medial, 2=final, 3=cluster
    int stressed;
    int syllable_count;
} AllophoneContext;

typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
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

// Enhanced SDParams with allophonic variations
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
    // New: Allophonic variations
    double voice_onset_time;    // For plosive aspiration timing
    double lateral_spread;      // For light/dark L
    double rhoticity;           // For R-coloring
    double flap_probability;    // For T/D flapping
    double glottal_strength;    // For glottalization
    double unreleased_prob;     // For unreleased stops
    double nasalization;        // For vowel nasalization
    double vowel_length;        // For vowel duration variation
} SDParams;

// Default with enhanced parameters
SDParams SD_DEFAULT = {
    0.02,0.0,0.0,0.0,0.0,0.0,0.0,4.0,0.008,-6.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.0,1.0
};

// Enhanced plosive parameters with allophone variations
SDParams SD_PLOSIVE_INITIAL = {  // Initial position with aspiration
    0.15,0.9,0.02,0.0,0.0,0.0,0.0,10.0,0.02,-8.0,
    0.025,0.0,0.0,0.0,0.0,0.1,0.0,1.0
};

SDParams SD_PLOSIVE_MEDIAL = {   // Medial position, possible flapping
    0.08,0.7,0.01,0.0,0.0,0.0,0.02,8.0,0.015,-7.0,
    0.015,0.0,0.0,0.6,0.1,0.3,0.0,1.0
};

SDParams SD_PLOSIVE_FINAL = {    // Final position, possible unrelease
    0.05,0.5,0.005,0.0,0.0,0.0,0.0,6.0,0.01,-6.0,
    0.01,0.0,0.0,0.2,0.3,0.8,0.0,1.0
};

SDParams SD_PLOSIVE_CLUSTER = {  // After /s/ in cluster (unaspirated)
    0.01,0.8,0.015,0.0,0.0,0.0,0.0,5.0,0.01,-7.0,
    0.0,0.0,0.0,0.0,0.0,0.4,0.0,1.0
};

// Enhanced fricatives with positional variations
SDParams SD_FRIC_INITIAL = {
    0.08,0.0,0.95,0.0,0.0,0.0,0.0,3.0,0.012,-4.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.0,1.0
};

SDParams SD_FRIC_FINAL = {
    0.04,0.0,0.85,0.0,0.0,0.0,0.0,2.0,0.008,-5.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.9
};

// Enhanced nasal with positional variations
SDParams SD_NASAL_INITIAL = {
    0.03,0.0,0.05,0.9,1200.0,300.0,0.01,4.0,0.01,-10.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.2,1.0
};

SDParams SD_NASAL_FINAL = {
    0.02,0.0,0.03,0.95,1200.0,300.0,0.015,3.0,0.008,-12.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.4,1.1  // Longer before nasal
};

// Enhanced approximants with light/dark L and R-coloring
SDParams SD_APPROX_LIGHT_L = {  // Light L (before vowels)
    0.02,0.0,0.02,0.0,0.0,0.0,0.02,3.0,0.01,-6.0,
    0.0,0.3,0.0,0.0,0.0,0.0,0.0,1.0
};

SDParams SD_APPROX_DARK_L = {   // Dark L (after vowels/syllabic)
    0.02,0.0,0.02,0.0,0.0,0.0,0.03,3.0,0.01,-8.0,
    0.0,0.9,0.0,0.0,0.0,0.0,0.0,1.0
};

SDParams SD_APPROX_R = {        // R with coloring
    0.02,0.0,0.02,0.0,0.0,0.0,0.04,3.0,0.01,-5.0,
    0.0,0.0,0.8,0.0,0.0,0.0,0.0,1.0
};

// Vowel parameters with coarticulation
SDParams SD_VOWEL_STRESSED = {
    0.01,0.0,0.0,0.0,0.0,0.0,0.05,2.0,0.006,-4.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.0,1.2  // Longer when stressed
};

SDParams SD_VOWEL_UNSTRESSED = {
    0.01,0.0,0.0,0.0,0.0,0.0,0.02,1.5,0.004,-5.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.7  // Shorter when unstressed
};

SDParams SD_VOWEL_PRE_NASAL = {
    0.01,0.0,0.0,0.0,0.0,0.0,0.03,2.0,0.006,-4.0,
    0.0,0.0,0.0,0.0,0.0,0.0,0.7,1.1  // Nasalized
};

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

static inline double cents_to_ratio(double cents){ return pow(2.0, cents/1200.0); }

// Enhanced source generation with allophonic variations
double generate_voiced_with_jitter(double *phase, double base_f0, double jitter_cents, double shimmer_depth, double breathiness){
    double jitter = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * jitter_cents;
    double f0 = base_f0 * cents_to_ratio(jitter);
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;
    double saw = 2.0 * (*phase) - 1.0;
    double mod = 1.0 + shimmer_depth * (0.5 * ((rand()/(double)RAND_MAX) - 0.5));
    
    // Add breathiness component (mixing with noise)
    double noise_component = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * breathiness;
    
    static double state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;
    state = alpha * state + (1.0 - alpha) * saw;
    return (state * 0.9 * mod * (1.0 - breathiness)) + noise_component;
}

double white_noise(){ return ((rand()/(double)RAND_MAX)*2.0 - 1.0); }

double band_limited_noise(double *lp_state, double cutoff){
    double n = white_noise();
    double alpha = exp(-2.0*PI*cutoff/SR);
    *lp_state = alpha * (*lp_state) + (1.0 - alpha) * n;
    return *lp_state;
}

// Enhanced aspiration with variable timing (VOT)
double generate_aspiration_with_vot(double *asp_state, double level, double spectral_tilt, double vot_delay, int sample_idx, int total_samples){
    if(sample_idx < (int)(vot_delay * SR)) return 0.0;
    double n = band_limited_noise(asp_state, 8000.0);
    double tilt_factor = pow(0.5, -spectral_tilt/6.0);
    double alpha = exp(-2.0*PI*(8000.0/tilt_factor)/SR);
    *asp_state = alpha * (*asp_state) + (1.0 - alpha) * n;
    return (*asp_state) * level;
}

// Generate burst with allophonic variations
double generate_burst_with_variation(int sample_idx, int burst_len, double burst_level, int position, int voiced){
    if(sample_idx >= burst_len) return 0.0;
    double env = 1.0 - (double)sample_idx / (double)burst_len;
    
    // Add variation based on position
    if(position == 2) env *= 0.7;  // Weaker burst in final position
    if(voiced) env *= 0.8;         // Weaker burst for voiced stops
    
    double n = white_noise();
    return n * burst_level * env;
}

// Generate flap/tap sound
double generate_flap(double *phase, int duration_samples){
    static double flap_phase = 0.0;
    double f_flap = 25.0;  // Flap frequency
    
    double result = 0.0;
    for(int i = 0; i < duration_samples; i++){
        flap_phase += f_flap / SR;
        if(flap_phase >= 1.0) flap_phase -= 1.0;
        double env = (i < duration_samples/2) ? 
                     (double)i / (duration_samples/2) : 
                     1.0 - (double)(i - duration_samples/2) / (duration_samples/2);
        result = sin(2.0 * PI * flap_phase) * env * 0.3;
    }
    return result;
}

// Generate glottal stop
double generate_glottal_stop(int sample_idx, int total_samples, double strength){
    if(sample_idx >= total_samples) return 0.0;
    double t = (double)sample_idx / total_samples;
    double env = 0.0;
    
    if(t < 0.3) env = t / 0.3;
    else if(t < 0.7) env = 1.0;
    else env = 1.0 - (t - 0.7) / 0.3;
    
    // Short burst of glottal noise
    double noise = white_noise() * 0.5;
    
    // Add a brief silence in the middle (glottal closure)
    if(t > 0.4 && t < 0.6) env = 0.0;
    
    return noise * env * strength;
}

double nasal_resonator(BQ *nasal_bq, double in){
    return bq_process(nasal_bq, in) * 0.6;
}

// Enhanced vowel variants with coarticulation
Ph vowel_variants_A_DE[5] = {
    {750,1200,2600,1,0},  // Base
    {720,1250,2700,1,0},  // Variant 1
    {700,1150,2500,1,0},  // Variant 2
    {780,1100,2550,1,0},  // Pre-nasal raised F1
    {730,1300,2650,1,0}   // Pre-velar
};

Ph vowel_variants_E_DE[5] = {
    {500,1700,2500,1,0},
    {480,1600,2400,1,0},
    {520,1750,2600,1,0},
    {550,1650,2450,1,0},  // Pre-nasal
    {490,1800,2700,1,0}   // Stressed
};

Ph vowel_variants_I_DE[5] = {
    {280,2100,2900,1,0},
    {300,2200,3000,1,0},
    {260,2000,2800,1,0},
    {320,2150,2950,1,0},  // Before dark L
    {270,2050,2850,1,0}   // Unstressed
};

Ph vowel_variants_O_DE[5] = {
    {400,800,2600,1,0},
    {420,850,2700,1,0},
    {380,780,2500,1,0},
    {450,820,2650,1,0},   // Rounded before labials
    {390,830,2550,1,0}    // Lax
};

Ph vowel_variants_U_DE[5] = {
    {350,600,2700,1,0},
    {340,580,2600,1,0},
    {370,650,2800,1,0},
    {330,620,2650,1,0},   // Fronted context
    {360,590,2750,1,0}    // Backed context
};

// Enhanced phoneme mapping with allophones
static Ph map_ph[26];
void init_map(){
    for(int i=0;i<26;i++){ map_ph[i].voiced=1; map_ph[i].f1=500; map_ph[i].f2=1500; map_ph[i].f3=2500; map_ph[i].type=0; }
    
    // Voiced plosives with allophonic variations
    map_ph['B'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['D'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['G'-'A'] = (Ph){250,800,2200,1,2};
    
    // Voiceless plosives
    map_ph['P'-'A'] = (Ph){300,900,2400,0,2};
    map_ph['T'-'A'] = (Ph){150,800,2200,0,2};
    map_ph['K'-'A'] = (Ph){200,800,2200,0,2};
    
    // Fricatives with spectral variations
    map_ph['F'-'A'] = (Ph){400,3000,5000,0,1};
    map_ph['V'-'A'] = (Ph){400,3000,5000,1,1};
    map_ph['S'-'A'] = (Ph){4000,6000,8000,0,1};
    map_ph['Z'-'A'] = (Ph){4000,6000,8000,1,1};
    map_ph['C'-'A'] = (Ph){400,2000,3000,0,1};  // For CH
    map_ph['H'-'A'] = (Ph){2000,3500,5000,0,1}; // Glottal fricative
    map_ph['X'-'A'] = (Ph){2000,4000,6000,0,1}; // For ach-laut
    
    // Nasals with formant variations
    map_ph['M'-'A'] = (Ph){250,600,1200,1,3};
    map_ph['N'-'A'] = (Ph){250,1500,2600,1,3};
    
    // Approximants with positional variations
    map_ph['L'-'A'] = (Ph){300,1200,2500,1,0};  // Will be modified based on context
    map_ph['R'-'A'] = (Ph){200,1200,2600,1,0};  // Will be modified for rhoticity
    map_ph['W'-'A'] = (Ph){300,900,2400,1,0};
    map_ph['Y'-'A'] = (Ph){300,2200,3000,1,0};  // Palatal approximant
    map_ph['J'-'A'] = (Ph){300,900,2400,1,2};   // Affricate
    map_ph['Q'-'A'] = (Ph){300,900,2400,1,2};   // Velar
}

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

typedef struct {
    const char *str;
    Ph onset;
    Ph nucleus;
    Ph coda;
    int onset_is_syllabic;
    int nucleus_is_stressed;
} SyllEntry;

SyllEntry syll_table[] = {
    {"der", {300,900,2400,1,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 1, 0},
    {"die", {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"und", {300,900,2400,1,2}, {300,2200,3000,1,0}, {300,1200,2600,1,2}, 1, 0},
    {"ung", {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0, 1},
    {"lich",{0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0, 0},
    {"keit",{0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0, 1},
    {"sch", {1200,2500,3500,0,1}, {300,2200,3000,1,0}, {0}, 1, 0},
    {"ch",  {800,2000,3000,0,1}, {0}, {0}, 1, 0},
    {"st",  {300,900,2400,1,2}, {0}, {0}, 1, 0},
    {"sp",  {300,900,2400,1,2}, {0}, {0}, 1, 0},
    {"ei",  {0}, {700,1200,2600,1,0}, {0}, 0, 1},
    {"au",  {0}, {500,1500,2500,1,0}, {0}, 0, 1},
    {"ie",  {0}, {300,2200,3000,1,0}, {0}, 0, 1},
    {"a",   {0}, {750,1200,2600,1,0}, {0}, 0, 0},
    {"e",   {0}, {500,1500,2500,1,0}, {0}, 0, 0},
    {"i",   {0}, {300,2200,3000,1,0}, {0}, 0, 0},
    {"o",   {0}, {400,800,2600,1,0}, {0}, 0, 0},
    {"u",   {0}, {350,600,2700,1,0}, {0}, 0, 0}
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

// ENHANCED: Get allophone-specific SDParams based on context
SDParams sd_for_ph_de_enhanced(Ph p, char letter, AllophoneContext ctx){
    // Vowel handling with coarticulation
    if(p.type == 0){
        if(ctx.stressed) return SD_VOWEL_STRESSED;
        if(ctx.next_letter == 'M' || ctx.next_letter == 'N') return SD_VOWEL_PRE_NASAL;
        return SD_VOWEL_UNSTRESSED;
    }
    
    // Plosive allophones
    if(p.type == 2){
        if(ctx.position == 0){
            // Word-initial
            if(ctx.prev_letter == 'S'){
                return SD_PLOSIVE_CLUSTER;  // Unaspirated after /s/
            }
            return (p.voiced) ? SD_PLOSIVE_INITIAL : SD_PLOSIVE_INITIAL;
        }
        else if(ctx.position == 1){
            // Word-medial - check for flapping context (between vowels)
            if(ctx.prev_letter != 0 && ctx.next_letter != 0){
                char prev_up = toupper(ctx.prev_letter);
                char next_up = toupper(ctx.next_letter);
                if((prev_up == 'A' || prev_up == 'E' || prev_up == 'I' || prev_up == 'O' || prev_up == 'U') &&
                   (next_up == 'A' || next_up == 'E' || next_up == 'I' || next_up == 'O' || next_up == 'U')){
                    // Between vowels - high flap probability
                    SDParams flap_sd = SD_PLOSIVE_MEDIAL;
                    flap_sd.flap_probability = 0.8;
                    return flap_sd;
                }
            }
            return SD_PLOSIVE_MEDIAL;
        }
        else if(ctx.position == 2){
            // Word-final - possible unrelease
            SDParams final_sd = SD_PLOSIVE_FINAL;
            if((rand()/(double)RAND_MAX) < final_sd.unreleased_prob){
                final_sd.burst_level *= 0.3;  // Reduced burst for unreleased
            }
            return final_sd;
        }
        return SD_PLOSIVE_INITIAL;
    }
    
    // Fricative allophones
    if(p.type == 1){
        if(ctx.position == 2) return SD_FRIC_FINAL;  // Word-final weaker
        return SD_FRIC_INITIAL;
    }
    
    // Nasal allophones
    if(p.type == 3){
        if(ctx.position == 2) return SD_NASAL_FINAL;  // Syllable-final stronger nasal
        return SD_NASAL_INITIAL;
    }
    
    // Approximant allophones
    if(letter == 'L'){
        // Light vs dark L based on position
        if(ctx.position == 0 || (ctx.next_letter != 0 && 
           (toupper(ctx.next_letter) == 'A' || toupper(ctx.next_letter) == 'E' || 
            toupper(ctx.next_letter) == 'I' || toupper(ctx.next_letter) == 'O' || 
            toupper(ctx.next_letter) == 'U'))){
            return SD_APPROX_LIGHT_L;  // Light L before vowels
        }
        return SD_APPROX_DARK_L;  // Dark L elsewhere
    }
    
    if(letter == 'R'){
        SDParams r_sd = SD_APPROX_R;
        // More rhotic after vowels
        if(ctx.prev_letter != 0 && 
           (toupper(ctx.prev_letter) == 'A' || toupper(ctx.prev_letter) == 'E' || 
            toupper(ctx.prev_letter) == 'I' || toupper(ctx.prev_letter) == 'O' || 
            toupper(ctx.prev_letter) == 'U')){
            r_sd.rhoticity = 0.9;
        }
        return r_sd;
    }
    
    return SD_APPROX_LIGHT_L;
}

// ENHANCED: Get vowel with coarticulation
Ph get_vowel_with_coarticulation(char vowel, char prev_letter, char next_letter){
    int base_idx = rand() % 3;
    Ph result;
    
    switch(vowel){
        case 'A': result = vowel_variants_A_DE[base_idx]; break;
        case 'E': result = vowel_variants_E_DE[base_idx]; break;
        case 'I': result = vowel_variants_I_DE[base_idx]; break;
        case 'O': result = vowel_variants_O_DE[base_idx]; break;
        case 'U': result = vowel_variants_U_DE[base_idx]; break;
        default: result = vowel_variants_E_DE[base_idx]; break;
    }
    
    // Coarticulation effects
    if(prev_letter == 'N' || prev_letter == 'M' || next_letter == 'N' || next_letter == 'M'){
        // Nasal coarticulation - slightly raised F1
        result.f1 *= 1.05;
    }
    
    if(next_letter == 'L'){
        // Before dark L - F2 lowering
        result.f2 *= 0.95;
    }
    
    if(prev_letter == 'S' || prev_letter == 'SH'){
        // After sibilants - slight F2 raising
        result.f2 *= 1.03;
    }
    
    return result;
}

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

// ENHANCED: Play syllable with allophonic variations
void play_syllable_de_enhanced(snd_pcm_t *pcm, Ph phs[3], int count, SyllEntry *entry, AllophoneContext ctx){
    for(int pi=0; pi<count; pi++){
        Ph p = phs[pi];
        if(p.f1==0 && p.f2==0 && p.f3==0) continue;
        
        // Update context for this specific phoneme
        ctx.position = pi;
        
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        int is_vowel = 0;
        if(pi==1){ 
            dur *= DUR_VOWEL_MULT; 
            is_vowel = 1; 
            if(entry && entry->nucleus_is_stressed) dur *= 1.12;
            // Apply vowel length variation from context
            dur *= ctx.stressed ? 1.2 : 0.8;
        }
        else dur *= 0.6;
        
        // Apply allophone-specific duration
        if(p.type == 2 && ctx.position == 2){  // Final plosive shorter
            dur *= 0.7;
        }
        
        int samples = (int)(dur * SR); if(samples<=0) samples=1;
        int16_t *out = malloc(sizeof(int16_t)*samples); if(!out) return;
        
        BQ b1,b2,b3;
        // Adjust bandwidth based on allophone type
        double bw1 = (p.type==0?60.0:120.0);
        double bw2 = (p.type==0?90.0:160.0);
        double bw3 = (p.type==0?130.0:200.0);
        
        // For dark L, adjust formants
        if(phs[pi].type == 0 && entry && strstr(entry->str, "l") && ctx.position == 2){
            p.f2 *= 0.85;  // Lower F2 for dark L
            bw2 *= 1.2;    // Broader bandwidth
        }
        
        bq_init(&b1, p.f1>0? p.f1:500, bw1);
        bq_init(&b2, p.f2>0? p.f2:1500, bw2);
        bq_init(&b3, p.f3>0? p.f3:2500, bw3);
        
        char letter = 0; // Would need actual letter from context
        SDParams sd = sd_for_ph_de_enhanced(p, letter, ctx);
        
        Biquad notch; 
        biquad_notch_init(&notch, SR, sd.notch_freq, sd.notch_bw);
        BQ nasal_bq; 
        bq_init(&nasal_bq, 260.0, 80.0);
        
        double asp_state = 0.0;
        double phase = 0.0;
        int burst_len = (int)(0.0025 * SR); 
        if(burst_len<1) burst_len=1;
        
        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        if(entry && entry->nucleus_is_stressed && pi==1) pitch += 5.0;
        
        // Declination: pitch falls through utterance
        double pitch_end = pitch * 0.95;
        
        // Check for flapping
        int do_flap = 0;
        if(p.type == 2 && ctx.position == 1 && (rand()/(double)RAND_MAX) < sd.flap_probability){
            do_flap = 1;
            samples = (int)(0.05 * SR);  // Much shorter for flap
            if(samples < 1) samples = 1;
        }
        
        for(int i=0;i<samples;i++){
            double t = (double)i / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            
            double voiced_src = 0.0;
            if(p.voiced && !do_flap) {
                // Add breathiness for vowels
                double breathiness = (p.type == 0) ? 0.1 : 0.05;
                voiced_src = generate_voiced_with_jitter(&phase, f0, sd.jitter_cents, sd.shimmer, breathiness);
            }
            
            // Flap generation
            double flap_src = 0.0;
            if(do_flap && i < samples/2){
                flap_src = generate_flap(&phase, samples/2);
            }
            
            // Variable aspiration timing for plosives
            double asp = generate_aspiration_with_vot(&asp_state, sd.aspiration_level, 
                                                     sd.spectral_tilt, sd.voice_onset_time, i, samples);
            
            double fric = band_limited_noise(&asp_state, 8000.0) * sd.frication_level;
            
            double burst = 0.0;
            if(sd.burst_level > 0.0 && i < burst_len && !do_flap) {
                burst = generate_burst_with_variation(i, burst_len, sd.burst_level, ctx.position, p.voiced);
            }
            
            // Glottal stop for certain contexts
            double glottal = 0.0;
            if(sd.glottal_strength > 0.0 && ctx.position == 2 && p.type == 2){
                glottal = generate_glottal_stop(i, samples/4, sd.glottal_strength);
            }
            
            double src_mix = voiced_src + flap_src + asp + fric + burst + glottal;
            
            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);
            
            // Nasal coupling for nasals and nasalized vowels
            double nasal = nasal_resonator(&nasal_bq, src_mix) * sd.nasal_coupling;
            
            // Apply nasalization to vowel if needed
            if(p.type == 0 && sd.nasalization > 0.0){
                nasal += nasal_resonator(&nasal_bq, voiced_src) * sd.nasalization * 0.3;
            }
            
            double total_in = src_mix * (1.0 - sd.nasal_coupling) + nasal;
            
            // Formant gliding for diphthongs and coarticulation
            if(sd.formant_glide_ratio > 0.0 && p.type == 0){
                double glide = sin(PI * t) * sd.formant_glide_ratio;
                BQ b1g,b2g,b3g;
                bq_init(&b1g, p.f1 * (1.0 + glide*0.1), bw1);
                bq_init(&b2g, p.f2 * (1.0 + glide*0.05), bw2);
                bq_init(&b3g, p.f3 * (1.0 + glide*0.03), bw3);
                double y1 = bq_process(&b1g, total_in);
                double y2 = bq_process(&b2g, total_in);
                double y3 = bq_process(&b3g, total_in);
                total_in = (y1 + y2 + y3) / 3.0;
            }
            
            double y = bq_process(&b1, total_in) + bq_process(&b2, total_in) + bq_process(&b3, total_in);
            
            // Enhanced envelope with allophonic variations
            double env = 1.0;
            if(do_flap){
                // Quick envelope for flap
                if(t < 0.3) env = t / 0.3;
                else env = 1.0 - (t - 0.3) / 0.7;
            } else {
                if(t < 0.08) env = t / 0.08;  // Slightly slower attack
                else if(t > 0.8) env = (1.0 - t) / 0.2;  // Adjustable release
            }
            
            if(env < 0) env = 0;
            
            // Spectral tilt application
            y *= env * (0.95 + sd.spectral_tilt * 0.01);
            
            // Apply lateral spread for L sounds
            if(sd.lateral_spread > 0.0){
                y *= (1.0 + sin(2*PI*2000*t) * sd.lateral_spread * 0.1);
            }
            
            // Apply rhoticity for R sounds
            if(sd.rhoticity > 0.0){
                y *= (1.0 + sin(2*PI*1500*t) * sd.rhoticity * 0.05);
            }
            
            // Final clipping
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            
            out[i] = (int16_t)lrint(y * 30000.0);
        }
        
        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);
        
        // Adjust gap based on allophone context
        double gap_mult = 1.0;
        if(p.type == 2 && ctx.position == 2) gap_mult = 0.5;  // Shorter gap after final stops
        if(do_flap) gap_mult = 0.3;  // Very short gap after flaps
        
        int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.6 * gap_mult);
        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
        if(gap){ 
            play_buffer(pcm, gap, gap_samples); 
            free(gap); 
        }
    }
}

void synth_letter_de_enhanced(snd_pcm_t *pcm, char letter, AllophoneContext ctx){
    if(letter < 'A' || letter > 'Z') return;
    
    Ph p = map_ph[letter - 'A'];
    
    // Enhanced vowel selection with coarticulation
    if(letter=='A' || letter=='E' || letter=='I' || letter=='O' || letter=='U'){
        p = get_vowel_with_coarticulation(letter, ctx.prev_letter, ctx.next_letter);
    }
    
    Ph phs[3]; 
    phs[0]=(Ph){0,0,0,0,0}; 
    phs[1]=p; 
    phs[2]=(Ph){0,0,0,0,0};
    
    play_syllable_de_enhanced(pcm, phs, 3, NULL, ctx);
}

// ENHANCED: Main TTS function with allophone tracking
void tts_speak_de_enhanced(snd_pcm_t *pcm, const char *text, long fsize){
    long idx = 0;
    AllophoneContext ctx = {0, 0, 0, 0, 0};
    char prev_letter = 0;
    int syllable_num = 0;
    
    while(idx < fsize){
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
        if(cp < 0){ idx++; continue; }
        
        if(cp == ' '){
            play_pause_for_punct(pcm, ' ');
            prev_letter = 0;
            idx += cp_len; 
            continue;
        }
        
        if(cp == ',' || cp == ';' || cp == ':' || cp == '.' || cp == '!' || cp == '?'){
            play_pause_for_punct(pcm, (char)cp);
            prev_letter = 0;
            idx += cp_len; 
            continue;
        }
        
        int adv = 0;
        SyllEntry *entry = find_syllable_at_de(text, fsize, idx, &adv);
        
        // Update context for this syllable
        ctx.prev_letter = prev_letter;
        ctx.syllable_count = syllable_num;
        syllable_num++;
        
        if(entry && adv > 0){
            // Try to get next letter for coarticulation
            char next_letter = 0;
            if(idx + adv < fsize){
                char next_buf[2];
                int next_consumed = 0;
                if(peek_mapped_letters_de(text, fsize, idx + adv, next_buf, &next_consumed) > 0){
                    next_letter = next_buf[0];
                }
            }
            ctx.next_letter = next_letter;
            
            Ph phs[3]; 
            phs[0]=entry->onset; 
            phs[1]=entry->nucleus; 
            phs[2]=entry->coda;
            
            // Determine if syllable is stressed
            ctx.stressed = entry->nucleus_is_stressed;
            
            play_syllable_de_enhanced(pcm, phs, 3, entry, ctx);
            idx += adv;
            
            // Update previous letter
            if(strlen(entry->str) > 0){
                prev_letter = entry->str[strlen(entry->str)-1];
            }
            
            int gap_samples = (int)(INTER_LETTER_GAP / SPEED_FACTOR * SR);
            int16_t *gap = calloc(gap_samples, sizeof(int16_t));
            if(gap){ 
                play_buffer(pcm, gap, gap_samples); 
                free(gap); 
            }
            continue;
        }
        
        char mapped[2];
        int mapped_n = map_codepoint_to_letters_de(cp, mapped);
        if(mapped_n == 0){ 
            idx += cp_len; 
            continue; 
        }
        
        int seg_bytes = cp_len;
        char seg_buf[4] = {0}; 
        int seg_chars = 0;
        
        for(int k=0;k<mapped_n;k++) seg_buf[seg_chars++] = toupper((unsigned char)mapped[k]);
        
        // Check for common German sequences
        int adv2 = 0;
        if(match_mapped_sequence_de(text, fsize, idx, "SCH", &adv2) && adv2>0){
            seg_chars=3; seg_buf[0]='S'; seg_buf[1]='C'; seg_buf[2]='H'; seg_bytes=adv2;
        } else {
            if(match_mapped_sequence_de(text, fsize, idx, "CH", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='C'; seg_buf[1]='H'; seg_bytes=adv2; 
            }
            else if(match_mapped_sequence_de(text, fsize, idx, "ST", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='S'; seg_buf[1]='T'; seg_bytes=adv2; 
            }
            else if(match_mapped_sequence_de(text, fsize, idx, "SP", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='S'; seg_buf[1]='P'; seg_bytes=adv2; 
            }
            else if(match_mapped_sequence_de(text, fsize, idx, "EI", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='E'; seg_buf[1]='I'; seg_bytes=adv2; 
            }
            else if(match_mapped_sequence_de(text, fsize, idx, "AU", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='A'; seg_buf[1]='U'; seg_bytes=adv2; 
            }
            else if(match_mapped_sequence_de(text, fsize, idx, "IE", &adv2) && adv2>0){ 
                seg_chars=2; seg_buf[0]='I'; seg_buf[1]='E'; seg_bytes=adv2; 
            }
        }
        
        // Get next letter for coarticulation
        char next_letter = 0;
        if(idx + seg_bytes < fsize){
            char next_buf[2];
            int next_consumed = 0;
            if(peek_mapped_letters_de(text, fsize, idx + seg_bytes, next_buf, &next_consumed) > 0){
                next_letter = next_buf[0];
            }
        }
        
        // Update context
        ctx.prev_letter = prev_letter;
        ctx.next_letter = next_letter;
        
        // Determine position
        if(idx == 0) ctx.position = 0;  // Initial
        else if(idx + seg_bytes >= fsize) ctx.position = 2;  // Final
        else ctx.position = 1;  // Medial
        
        Ph p;
        int is_diph = 0;
        
        if(seg_chars>=3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){ 
            p=(Ph){1200,2500,3500,0,1}; 
            is_diph=1; 
        }
        else if(seg_chars==2){
            is_diph=1;
            if(seg_buf[0]=='C' && seg_buf[1]=='H') p=(Ph){800,2000,3000,0,1};
            else if(seg_buf[0]=='S' && seg_buf[1]=='T') p=(Ph){300,900,2400,0,2};
            else if(seg_buf[0]=='S' && seg_buf[1]=='P') p=(Ph){300,900,2400,0,2};
            else if(seg_buf[0]=='E' && seg_buf[1]=='I') p = get_vowel_with_coarticulation('E', ctx.prev_letter, ctx.next_letter);
            else if(seg_buf[0]=='A' && seg_buf[1]=='U') p = get_vowel_with_coarticulation('A', ctx.prev_letter, ctx.next_letter);
            else if(seg_buf[0]=='I' && seg_buf[1]=='E') p = get_vowel_with_coarticulation('I', ctx.prev_letter, ctx.next_letter);
            else p = map_ph[seg_buf[0]-'A'];
        } else {
            char up = seg_buf[0];
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                p = get_vowel_with_coarticulation(up, ctx.prev_letter, ctx.next_letter);
            } else p = map_ph[up - 'A'];
        }
        
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        
        // Apply context-specific duration
        dur *= (ctx.stressed ? 1.2 : 0.8);
        if(ctx.position == 2 && p.type == 2) dur *= 0.7;  // Final plosives shorter
        
        int samples = (int)(dur * SR); if(samples<=0) samples=1;
        int16_t *out = malloc(sizeof(int16_t)*samples); if(!out) break;
        
        BQ b1,b2,b3;
        bq_init(&b1, p.f1, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3, (p.type==0?130.0:200.0));
        
        SDParams sd = sd_for_ph_de_enhanced(p, seg_buf[0], ctx);
        
        Biquad notch; 
        biquad_notch_init(&notch, SR, sd.notch_freq, sd.notch_bw);
        BQ nasal_bq; 
        bq_init(&nasal_bq, 260.0, 80.0);
        
        double asp_state = 0.0;
        double phase = 0.0;
        int burst_len = (int)(0.0025 * SR); if(burst_len<1) burst_len=1;
        
        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        
        // Declination: pitch falls through phrase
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
        
        double pitch_end = pitch * (end_of_word ? 0.85 : 0.95);  // More drop at phrase end
        
        // Check for flapping
        int do_flap = 0;
        if(p.type == 2 && ctx.position == 1 && (rand()/(double)RAND_MAX) < sd.flap_probability){
            do_flap = 1;
            samples = (int)(0.05 * SR);
            if(samples < 1) samples = 1;
        }
        
        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            
            double voiced_src = 0.0;
            if(p.voiced && !do_flap) {
                double breathiness = (p.type == 0) ? 0.1 : 0.05;
                voiced_src = generate_voiced_with_jitter(&phase, f0, sd.jitter_cents, sd.shimmer, breathiness);
            }
            
            // Flap generation
            double flap_src = 0.0;
            if(do_flap && s < samples/2){
                flap_src = generate_flap(&phase, samples/2);
            }
            
            double asp = generate_aspiration_with_vot(&asp_state, sd.aspiration_level, 
                                                     sd.spectral_tilt, sd.voice_onset_time, s, samples);
            
            double fric = band_limited_noise(&asp_state, 8000.0) * sd.frication_level;
            
            double burst = 0.0;
            if(sd.burst_level > 0.0 && s < burst_len && !do_flap) {
                burst = generate_burst_with_variation(s, burst_len, sd.burst_level, ctx.position, p.voiced);
            }
            
            // Glottalization for final stops
            double glottal = 0.0;
            if(sd.glottal_strength > 0.0 && ctx.position == 2 && p.type == 2){
                glottal = generate_glottal_stop(s, samples/4, sd.glottal_strength);
            }
            
            double src_mix = voiced_src + flap_src + asp + fric + burst + glottal;
            
            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);
            
            double nasal = nasal_resonator(&nasal_bq, src_mix) * sd.nasal_coupling;
            
            // Vowel nasalization
            if(p.type == 0 && sd.nasalization > 0.0){
                nasal += nasal_resonator(&nasal_bq, voiced_src) * sd.nasalization * 0.3;
            }
            
            double total_in = src_mix * (1.0 - sd.nasal_coupling) + nasal;
            
            // Coarticulation: formant transitions
            if(sd.formant_glide_ratio > 0.0){
                double prev_f2 = (ctx.prev_letter) ? map_ph[toupper(ctx.prev_letter)-'A'].f2 : p.f2;
                double next_f2 = (ctx.next_letter) ? map_ph[toupper(ctx.next_letter)-'A'].f2 : p.f2;
                
                // Interpolate toward neighboring sounds
                double f2_current = p.f2;
                if(t < 0.3) f2_current = prev_f2 * (1.0 - t/0.3) + p.f2 * (t/0.3);
                else if(t > 0.7) f2_current = p.f2 * (1.0 - (t-0.7)/0.3) + next_f2 * ((t-0.7)/0.3);
                
                BQ b2_coart;
                bq_init(&b2_coart, f2_current, (p.type==0?90.0:160.0));
                total_in = bq_process(&b2_coart, total_in);
            }
            
            double y = bq_process(&b1, total_in) + bq_process(&b2, total_in) + bq_process(&b3, total_in);
            
            // Enhanced envelope
            double env = 1.0;
            if(do_flap){
                if(t < 0.3) env = t / 0.3;
                else env = 1.0 - (t - 0.3) / 0.7;
            } else {
                if(t < 0.08) env = t / 0.08;
                else if(t > 0.8) env = (1.0 - t) / 0.2;
            }
            
            if(env < 0) env = 0;
            
            // Apply allophone-specific spectral characteristics
            y *= env * (0.95 + sd.spectral_tilt * 0.01);
            
            // Lateralization for L
            if(sd.lateral_spread > 0.0){
                y *= (1.0 + sin(2*PI*2000*t) * sd.lateral_spread * 0.1);
            }
            
            // Rhoticity for R
            if(sd.rhoticity > 0.0){
                y *= (1.0 + sin(2*PI*1500*t) * sd.rhoticity * 0.05);
            }
            
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            
            out[s] = (int16_t)lrint(y * 30000.0);
        }
        
        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);
        
        // Update previous letter
        prev_letter = seg_buf[seg_chars-1];
        
        long next_idx = idx + seg_bytes;
        if(next_idx < fsize){
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, next_idx, fsize, &la_cp_len);
            if(la_cp >= 0){
                char la_map[2];
                int la_n = map_codepoint_to_letters_de(la_cp, la_map);
                if(la_n){
                    // Shorter gap within word
                    double gap_mult = (do_flap) ? 0.3 : 1.0;
                    int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * gap_mult);
                    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                    if(!gap) break;
                    play_buffer(pcm, gap, gap_samples);
                    free(gap);
                } else {
                    if(la_cp_len == 1){
                        unsigned char nextch = (unsigned char)la_cp;
                        if(nextch == ',' || nextch == ';' || nextch == ':' || 
                           nextch == '.' || nextch == '!' || nextch == '?'){
                            play_pause_for_punct(pcm, nextch);
                            idx = next_idx + la_cp_len;
                            continue;
                        }
                    }
                    // Word boundary gap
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
    tts_speak_de_enhanced(pcm, text, fsize);
    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}