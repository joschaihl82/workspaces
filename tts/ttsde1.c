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
} SDParams;

SDParams SD_DEFAULT = {0.02,0.0,0.0,0.0,0.0,0.0,0.0,4.0,0.008,-6.0};
SDParams SD_PLOSIVE  = {0.12,0.9,0.02,0.0,0.0,0.0,0.0,10.0,0.02,-8.0};
SDParams SD_FRIC     = {0.06,0.0,0.9,0.0,0.0,0.0,0.0,3.0,0.01,-4.0};
SDParams SD_NASAL    = {0.03,0.0,0.05,0.8,1200.0,300.0,0.01,4.0,0.01,-10.0};
SDParams SD_APPROX   = {0.02,0.0,0.02,0.0,0.0,0.0,0.02,3.0,0.01,-6.0};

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

Ph vowel_variants_A_DE[3] = {
    {750,1200,2600,1,0},
    {720,1250,2700,1,0},
    {700,1150,2500,1,0}
};
Ph vowel_variants_E_DE[3] = {
    {500,1700,2500,1,0},
    {480,1600,2400,1,0},
    {520,1750,2600,1,0}
};
Ph vowel_variants_I_DE[3] = {
    {280,2100,2900,1,0},
    {300,2200,3000,1,0},
    {260,2000,2800,1,0}
};
Ph vowel_variants_O_DE[3] = {
    {400,800,2600,1,0},
    {420,850,2700,1,0},
    {380,780,2500,1,0}
};
Ph vowel_variants_U_DE[3] = {
    {350,600,2700,1,0},
    {340,580,2600,1,0},
    {370,650,2800,1,0}
};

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

SDParams sd_for_ph_de(Ph p, char letter){
    if(p.type == 2){ SDParams s = SD_PLOSIVE; if(!p.voiced) s.aspiration_level *= 1.2; return s; }
    if(p.type == 1){ SDParams s = SD_FRIC; if(letter=='S') s.spectral_tilt = -3.0; return s; }
    if(p.type == 3){ SDParams s = SD_NASAL; return s; }
    SDParams s = SD_APPROX;
    if(letter=='A'||letter=='E'||letter=='I'||letter=='O'||letter=='U'){ s.jitter_cents = 3.5; s.shimmer = 0.007; }
    return s;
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
        BQ b1,b2,b3;
        bq_init(&b1, p.f1>0? p.f1:500, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2>0? p.f2:1500, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3>0? p.f3:2500, (p.type==0?130.0:200.0));
        char letter = 0;
        SDParams sd = sd_for_ph_de(p, letter);
        Biquad notch; biquad_notch_init(&notch, SR, sd.notch_freq, sd.notch_bw);
        BQ nasal_bq; bq_init(&nasal_bq, 260.0, 80.0);
        double asp_state = 0.0;
        double phase = 0.0;
        int burst_len = (int)(0.0025 * SR); if(burst_len<1) burst_len=1;
        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        if(entry && entry->nucleus_is_stressed && pi==1) pitch += 5.0;
        double pitch_end = pitch + (p.voiced ? 2.0 : -2.0);
        for(int i=0;i<samples;i++){
            double t = (double)i / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            double voiced_src = 0.0;
            if(p.voiced) voiced_src = generate_voiced_with_jitter(&phase, f0, sd.jitter_cents, sd.shimmer);
            double asp = generate_aspiration(&asp_state, sd.aspiration_level, sd.spectral_tilt);
            double fric = band_limited_noise(&asp_state, 8000.0) * sd.frication_level;
            double burst = 0.0;
            if(sd.burst_level > 0.0 && i < burst_len) burst = generate_burst(i, burst_len, sd.burst_level);
            double src_mix = voiced_src + asp + fric + burst;
            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);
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
    Ph phs[3]; phs[0]=(Ph){0,0,0,0,0}; phs[1]=p; phs[2]=(Ph){0,0,0,0,0};
    play_syllable_de(pcm, phs, 3, NULL);
}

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
        if(seg_chars>=3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){ p=(Ph){1200,2500,3500,0,1}; is_diph=1; }
        else if(seg_chars==2){
            is_diph=1;
            if(seg_buf[0]=='C' && seg_buf[1]=='H') p=(Ph){800,2000,3000,0,1};
            else if(seg_buf[0]=='S' && seg_buf[1]=='T') p=(Ph){300,900,2400,0,2};
            else if(seg_buf[0]=='S' && seg_buf[1]=='P') p=(Ph){300,900,2400,0,2};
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
        BQ b1,b2,b3;
        bq_init(&b1, p.f1, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3, (p.type==0?130.0:200.0));
        SDParams sd = sd_for_ph_de(p, seg_buf[0]);
        Biquad notch; biquad_notch_init(&notch, SR, sd.notch_freq, sd.notch_bw);
        BQ nasal_bq; bq_init(&nasal_bq, 260.0, 80.0);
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
        for(int s=0;s<samples;s++){
            double t = (double)s / samples;
            double f0 = pitch * (1.0 - t) + pitch_end * t;
            double voiced_src = 0.0;
            if(p.voiced) voiced_src = generate_voiced_with_jitter(&phase, f0, sd.jitter_cents, sd.shimmer);
            double asp = generate_aspiration(&asp_state, sd.aspiration_level, sd.spectral_tilt);
            double fric = band_limited_noise(&asp_state, 8000.0) * sd.frication_level;
            double burst = 0.0;
            if(sd.burst_level > 0.0 && s < burst_len) burst = generate_burst(s, burst_len, sd.burst_level);
            double src_mix = voiced_src + asp + fric + burst;
            if(sd.notch_freq > 0.0) src_mix = biquad_process(&notch, src_mix);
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

