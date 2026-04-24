/* synth_alsa_fast_vowels.c
   Schneller (2x) und mit mehreren Vokalvarianten.
   Compile: gcc synth_alsa_fast_vowels.c -lm -lasound -o synth_alsa_fast_vowels
   Run: ./synth_alsa_fast_vowels input.txt

   Änderungen:
   - SPEED_FACTOR = 2.0 -> alle Zeiten werden durch 2 geteilt (doppelte Sprechgeschwindigkeit)
   - Für A,E,I,O,U gibt es mehrere Formant‑Varianten; bei jedem Auftreten wird zufällig eine Variante gewählt.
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
Ph vowel_variants_A[3] = {
    {700,1200,2600,1,0},
    {750,1300,2700,1,0},
    {680,1150,2500,1,0}
};
Ph vowel_variants_E[3] = {
    {500,1700,2500,1,0},
    {450,1600,2400,1,0},
    {520,1800,2600,1,0}
};
Ph vowel_variants_I[3] = {
    {300,2200,3000,1,0},
    {280,2100,2900,1,0},
    {320,2300,3100,1,0}
};
Ph vowel_variants_O[3] = {
    {400,800,2600,1,0},
    {420,900,2700,1,0},
    {380,750,2500,1,0}
};
Ph vowel_variants_U[3] = {
    {350,600,2700,1,0},
    {330,580,2600,1,0},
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
    /* vowels will be handled separately with variants */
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

/* digraph detection */
int is_digraph(const char *s, int i, const char *d){
    int len = strlen(d);
    for(int k=0;k<len;k++){
        if(i+k >= (int)strlen(s)) return 0;
        if(toupper(s[i+k]) != d[k]) return 0;
    }
    return 1;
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

int main(int argc, char **argv){
    if(argc < 2){ fprintf(stderr,"Usage: %s input.txt\n", argv[0]); return 1; }
    srand((unsigned)time(NULL));
    init_map();

    FILE *in = fopen(argv[1],"r");
    if(!in){ perror("open input"); return 1; }
    fseek(in,0,SEEK_END);
    long fsize = ftell(in);
    fseek(in,0,SEEK_SET);
    char *text = malloc(fsize+2);
    if(!text){ fclose(in); fprintf(stderr,"malloc failed\n"); return 1; }
    fread(text,1,fsize,in);
    text[fsize]=0;
    fclose(in);

    snd_pcm_t *pcm;
    if(setup_alsa(&pcm) < 0){ free(text); return 1; }

    for(long i=0;i<fsize;){
        unsigned char ch = text[i];
        if(!isalpha(ch)){
            if(ch == ',' || ch == ';' || ch == ':' || ch == '.' || ch == '!' || ch == '?'){
                play_pause_for_punct(pcm, ch);
            } else {
                int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                if(!gap) break;
                play_buffer(pcm, gap, gap_samples);
                free(gap);
            }
            i++; continue;
        }

        /* detect digraphs */
        int seg_len = 1;
        char seg[4] = {0};
        if(i+1 < fsize){
            if(is_digraph(text,i,"TH")){ strcpy(seg,"TH"); seg_len=2; }
            else if(is_digraph(text,i,"SH")){ strcpy(seg,"SH"); seg_len=2; }
            else if(is_digraph(text,i,"CH")){ strcpy(seg,"CH"); seg_len=2; }
            else if(is_digraph(text,i,"AI")){ strcpy(seg,"AI"); seg_len=2; }
            else if(is_digraph(text,i,"OU")){ strcpy(seg,"OU"); seg_len=2; }
            else if(is_digraph(text,i,"EE")){ strcpy(seg,"EE"); seg_len=2; }
        }
        if(seg_len==1){ seg[0] = toupper(text[i]); seg[1]=0; }

        Ph p;
        int is_diph = 0;
        if(seg_len==2){
            is_diph = 1;
            if(strcmp(seg,"TH")==0){ p = (Ph){250,2200,3000,0,1}; }
            else if(strcmp(seg,"SH")==0){ p = (Ph){1200,2500,3500,0,1}; }
            else if(strcmp(seg,"CH")==0){ p = (Ph){800,2000,3000,0,2}; }
            else if(strcmp(seg,"AI")==0){ p = choose_vowel_variant('A'); /* treat as A then I; simplified */ }
            else if(strcmp(seg,"OU")==0){ p = choose_vowel_variant('O'); }
            else if(strcmp(seg,"EE")==0){ p = choose_vowel_variant('E'); }
            else { p = map_ph[toupper(seg[0]) - 'A']; }
        } else {
            char up = toupper(seg[0]);
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                p = choose_vowel_variant(up);
            } else {
                p = map_ph[up - 'A'];
            }
        }

        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        int samples = (int)(dur * SR);
        int16_t *out = malloc(sizeof(int16_t) * samples);
        if(!out) break;

        BQ b1,b2,b3;
        bq_init(&b1, p.f1, (p.type==0?60.0:120.0));
        bq_init(&b2, p.f2, (p.type==0?90.0:160.0));
        bq_init(&b3, p.f3, (p.type==0?130.0:200.0));

        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        int lookahead = i + seg_len;
        int end_of_word = (lookahead >= fsize) || !isalpha((unsigned char)text[lookahead]);
        double pitch_end = pitch + (end_of_word ? -6.0 : 4.0);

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
            static double prev_in = 0.0;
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

        /* word-level gap logic (halbe Zeiten wegen SPEED_FACTOR) */
        long next_idx = i + seg_len;
        if(next_idx < fsize){
            unsigned char nextch = text[next_idx];
            if(isalpha(nextch)){
                int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
                int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                if(!gap) break;
                play_buffer(pcm, gap, gap_samples);
                free(gap);
            } else if(nextch == ',' || nextch == ';' || nextch == ':' || nextch == '.' || nextch == '!' || nextch == '?'){
                play_pause_for_punct(pcm, nextch);
                i = next_idx + 1;
                continue;
            } else {
                int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                if(!gap) break;
                play_buffer(pcm, gap, gap_samples);
                free(gap);
            }
        }

        i += seg_len;
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}

