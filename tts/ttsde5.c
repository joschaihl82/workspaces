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

// ENHANCED: Play syllable with allophonic variations and per-phoneme decay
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

        // --- Per-phoneme decay calculation ---
        double decay_time = 0.05; // default short decay
        if(p.type == 0){
            double vl = sd.vowel_length;
            if(vl <= 0.0) vl = 1.0;
            decay_time = 0.06 + 0.12 * vl + fabs(sd.spectral_tilt) * 0.002;
            if(ctx.stressed || (entry && entry->nucleus_is_stressed)) decay_time *= 1.25;
        } else if(p.type == 2){
            decay_time = 0.01 + 0.02 * (1.0 + sd.burst_level);
            if(sd.unreleased_prob > 0.5) decay_time *= 1.2;
        } else if(p.type == 1){
            decay_time = 0.02 + 0.08 * sd.frication_level;
            decay_time *= (1.0 + sd.spectral_tilt * 0.01);
        } else if(p.type == 3){
            decay_time = 0.03 + 0.06 * sd.nasal_coupling + 0.02 * sd.nasalization;
        } else {
            decay_time = 0.03 + 0.05 * sd.vowel_length;
        }
        if(decay_time < 0.005) decay_time = 0.005;
        if(decay_time > 0.6) decay_time = 0.6;
        double decay_denom = decay_time * SR;
        if(decay_denom <= 0.0) decay_denom = 1.0;
        // --- end decay calculation ---
        
        for(int i=0;i<samples;i++){
            double t = (double)i / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            
            double voiced_src = 0.0;
            if(p.voiced && !do_flap) {
                double breathiness = (p.type == 0) ? 0.1 : 0.05;
                voiced_src = generate_voiced_with_jitter(&phase, f0, sd.jitter_cents, sd.shimmer, breathiness);
            }
            
            double flap_src = 0.0;
            if(do_flap && i < samples/2){
                flap_src = generate_flap(&phase, samples/2);
            }
            
            double asp = generate_aspiration_with_vot(&asp_state, sd.aspiration_level, 
                                                     sd.spectral_tilt, sd.voice_onset_time, i, samples);
            
            double fric = band_limited_noise(&asp_state, 8000.0) * sd.frication_level;
            
            double burst = 0.0;
            if(sd.burst_level > 0.0 && i < burst_len && !do_flap) {
                burst = generate_burst_with_variation(i, burst_len, sd.burst_level, ctx.position, p.voiced);
            }
            
            double glottal = 0.0;
            if(sd.glottal_strength > 0.0 && ctx.position == 2 && p.type == 2){
                glottal = generate_glottal_stop(i, samples/4, sd.glottal_strength);
            }
            
            double src_mix = voiced_src + flap_src + asp + fric + burst + glottal;
            
            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);
            
            double nasal = nasal_resonator(&nasal_bq, src_mix) * sd.nasal_coupling;
            
            if(p.type == 0 && sd.nasalization > 0.0){
                nasal += nasal_resonator(&nasal_bq, voiced_src) * sd.nasalization * 0.3;
            }
            
            double total_in = src_mix * (1.0 - sd.nasal_coupling) + nasal;
            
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
            
            double env = 1.0;
            if(do_flap){
                if(t < 0.3) env = t / 0.3;
                else env = 1.0 - (t - 0.3) / 0.7;
            } else {
                if(t < 0.08) env = t / 0.08;
                else if(t > 0.8) env = (1.0 - t) / 0.2;
            }
            if(env < 0) env = 0;
            
            // apply per-phoneme exponential decay
            double decay = exp(- (double)i / decay_denom);
            env *= decay;
            
            y *= env * (0.95 + sd.spectral_tilt * 0.01);
            
            if(sd.lateral_spread > 0.0){
                y *= (1.0 + sin(2*PI*2000*t) * sd.lateral_spread * 0.1);
            }
            
            if(sd.rhoticity > 0.0){
                y *= (1.0 + sin(2*PI*1500*t) * sd.rhoticity * 0.05);
            }
            
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            
            out[i] = (int16_t)lrint(y * 30000.0);
        }
        
        normalize_rms(out, samples, TARGET_RMS);
        play_buffer(pcm, out, samples);
        free(out);
        
        double gap_mult = 1.0;
        if(p.type == 2 && ctx.position == 2) gap_mult = 0.5;
        if(do_flap) gap_mult = 0.3;
        
        int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR * 0.6 * gap_mult);
        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
        if(gap){ 
            play_buffer(pcm, gap, gap_samples); 
            free(gap);
        }
    }
}

// Simple helper: map ASCII letter to Ph (A-Z)
int letter_to_ph(char L, Ph *out){
    if(L < 'A' || L > 'Z') return 0;
    *out = map_ph[L - 'A'];
    return 1;
}

// Very small synthesizer loop: read text, map letters, find syllables, play
int main(int argc, char **argv){
    srand((unsigned int)time(NULL));
    init_map();
    
    // Read input text (file or stdin)
    char *text = NULL;
    long fsize = 0;
    if(argc > 1){
        FILE *f = fopen(argv[1], "rb");
        if(!f){ fprintf(stderr, "Cannot open %s\n", argv[1]); return 1; }
        fseek(f, 0, SEEK_END);
        fsize = ftell(f);
        fseek(f, 0, SEEK_SET);
        text = malloc(fsize+1);
        if(!text){ fclose(f); return 1; }
        fread(text,1,fsize,f);
        text[fsize] = 0;
        fclose(f);
    } else {
        // read stdin into buffer
        size_t cap = 4096;
        text = malloc(cap);
        if(!text) return 1;
        size_t len = 0;
        int c;
        while((c = getchar()) != EOF){
            if(len+2 >= cap){ cap *= 2; text = realloc(text, cap); if(!text) return 1; }
            text[len++] = (char)c;
        }
        text[len] = 0;
        fsize = len;
    }
    
    snd_pcm_t *pcm = NULL;
    if(setup_alsa(&pcm) != 0){
        fprintf(stderr, "ALSA setup failed, continuing without audio output (will not play)\n");
        pcm = NULL;
    }
    
    // iterate through UTF-8 text, map to letters and syllables
    long idx = 0;
    char prev_letter = 0;
    while(idx < fsize){
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
        if(cp < 0) break;
        
        // punctuation handling
        if(cp == ',' || cp == '.' || cp == ';' || cp == ':' || cp == '!' || cp == '?'){
            if(pcm) play_pause_for_punct(pcm, (char)cp);
            idx += cp_len;
            prev_letter = 0;
            continue;
        }
        
        // whitespace -> word gap
        if(isspace(cp)){
            if(pcm){
                int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
            }
            idx += cp_len;
            prev_letter = 0;
            continue;
        }
        
        // try to match a syllable at this position
        int adv = 0;
        SyllEntry *syl = find_syllable_at_de(text, fsize, idx, &adv);
        if(syl && adv > 0){
            // build phoneme array: onset, nucleus, coda (if present)
            Ph phs[3];
            int phcount = 0;
            if(syl->onset.f1 || syl->onset.f2 || syl->onset.f3){ phs[phcount++] = syl->onset; }
            if(syl->nucleus.f1 || syl->nucleus.f2 || syl->nucleus.f3){ phs[phcount++] = syl->nucleus; }
            if(syl->coda.f1 || syl->coda.f2 || syl->coda.f3){ phs[phcount++] = syl->coda; }
            
            AllophoneContext ctx = { .prev_letter = prev_letter, .next_letter = 0, .position = 1, .stressed = syl->nucleus_is_stressed, .syllable_count = 0 };
            // attempt to peek next mapped letter for context
            int next_consumed = 0;
            char next_mapped[2] = {0};
            int npeek = peek_mapped_letters_de(text, fsize, idx+adv, next_mapped, &next_consumed);
            if(npeek > 0) ctx.next_letter = next_mapped[0];
            
            if(pcm) play_syllable_de_enhanced(pcm, phs, phcount, syl, ctx);
            
            // advance
            // set prev_letter to last letter of matched syllable if available
            // simple heuristic: take last ASCII letter in matched bytes
            long endpos = idx + adv;
            for(long p = endpos-1; p >= (long)idx; p--){
                unsigned char ch = (unsigned char)text[p];
                if(isalpha(ch)){ prev_letter = toupper(ch); break; }
            }
            idx += adv;
            continue;
        }
        
        // fallback: map single codepoint to letters
        char mapped[2] = {0};
        int nmap = map_codepoint_to_letters_de(cp, mapped);
        if(nmap > 0){
            for(int m=0;m<nmap;m++){
                char L = mapped[m];
                Ph p;
                if(letter_to_ph(L, &p)){
                    AllophoneContext ctx = { .prev_letter = prev_letter, .next_letter = 0, .position = 1, .stressed = 0, .syllable_count = 0 };
                    // peek next letter
                    int next_consumed = 0;
                    char next_mapped[2] = {0};
                    int npeek = peek_mapped_letters_de(text, fsize, idx+cp_len, next_mapped, &next_consumed);
                    if(npeek > 0) ctx.next_letter = next_mapped[0];
                    Ph phs[1]; phs[0] = p;
                    if(pcm) play_syllable_de_enhanced(pcm, phs, 1, NULL, ctx);
                    prev_letter = L;
                }
            }
        }
        idx += cp_len;
    }
    
    if(pcm) snd_pcm_close(pcm);
    free(text);
    return 0;
}

