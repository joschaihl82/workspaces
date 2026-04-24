/*
 synth_alsa_fast_vowels_enhanced.c
 Verbesserte, natürlichere Vorlese-Synthese auf Basis des ursprünglichen
 synth_alsa_fast_vowels.c mit:
  - Satz-/Phrasen-Erkennung
  - Intonationskonturen (Frage/Fall)
  - Atemgeräusch vor Sätzen
  - Plosive-/Frikativ-/Nasal-Effekte
  - Formant-Interpolation (Coarticulation)
  - Vokallängen- und Betonungsheuristik
  - CLI: -de, -speed <factor>, -breath <0|1>

 Compile:
   gcc synth_alsa_fast_vowels_enhanced.c -lm -lasound -o synth_alsa_fast_vowels_enhanced

 Usage:
   ./synth_alsa_fast_vowels_enhanced [-de] [-speed 1.0] [-breath 1] input.txt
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
#define PI 3.141592653589793

/* Default tuning (can be scaled by speed factor) */
double GLOBAL_SPEED = 1.0; /* 1.0 normal, >1 faster, <1 slower */
int ENABLE_BREATH = 1;
int LANG_DE = 0;

/* Base timing (will be divided by SPEED_FACTOR and GLOBAL_SPEED) */
#define BASE_SPEED_FACTOR 2.0 /* original program used 2.0 */
#define SPEED_FACTOR (BASE_SPEED_FACTOR * GLOBAL_SPEED)

double DUR_LETTER_BASE = 0.30;
double DUR_VOWEL_MULT = 1.10;
double DUR_DIPH_MULT = 1.20;
double INTER_LETTER_GAP = 0.035;
double INTER_WORD_GAP = 0.18;
double PAUSE_COMMA = 0.28;
double PAUSE_SEMICOLON = 0.40;
double PAUSE_PERIOD = 0.60;
double PAUSE_EXCL_QUEST = 0.70;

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

/* vowel variants (english + german) */
Ph vowel_variants_A[3] = {{700,1200,2600,1,0},{750,1300,2700,1,0},{680,1150,2500,1,0}};
Ph vowel_variants_E[3] = {{500,1700,2500,1,0},{450,1600,2400,1,0},{520,1800,2600,1,0}};
Ph vowel_variants_I[3] = {{300,2200,3000,1,0},{280,2100,2900,1,0},{320,2300,3100,1,0}};
Ph vowel_variants_O[3] = {{400,800,2600,1,0},{420,900,2700,1,0},{380,750,2500,1,0}};
Ph vowel_variants_U[3] = {{350,600,2700,1,0},{330,580,2600,1,0},{370,650,2800,1,0}};

Ph vowel_variants_A_DE[3] = {{750,1200,2600,1,0},{720,1250,2700,1,0},{700,1150,2500,1,0}};
Ph vowel_variants_E_DE[3] = {{500,1700,2500,1,0},{480,1600,2400,1,0},{520,1750,2600,1,0}};
Ph vowel_variants_I_DE[3] = {{280,2100,2900,1,0},{300,2200,3000,1,0},{260,2000,2800,1,0}};
Ph vowel_variants_O_DE[3] = {{400,800,2600,1,0},{420,850,2700,1,0},{380,780,2500,1,0}};
Ph vowel_variants_U_DE[3] = {{350,600,2700,1,0},{340,580,2600,1,0},{370,650,2800,1,0}};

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

/* glottal source (simple bandlimited saw) */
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

/* small helper: clamp */
static inline double clampd(double v, double a, double b){ if(v<a) return a; if(v>b) return b; return v; }

/* punctuation pause (samples) */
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

/* breath noise: short lowpass noise burst */
void play_breath(snd_pcm_t *pcm, double dur_s){
    if(!ENABLE_BREATH) return;
    int samples = (int)(dur_s * SR);
    if(samples <= 0) return;
    int16_t *buf = malloc(sizeof(int16_t) * samples);
    if(!buf) return;
    double state = 0.0;
    for(int i=0;i<samples;i++){
        double n = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * 0.6;
        state = 0.95 * state + 0.05 * n;
        double env = 1.0 - (double)i / samples;
        double v = state * env * 4000.0;
        buf[i] = (int16_t)lrint(clampd(v, -32767, 32767));
    }
    play_buffer(pcm, buf, samples);
    free(buf);
}

/* choose vowel variant */
Ph choose_vowel_variant(char v){
    int r = rand() % 3;
    if(!LANG_DE){
        if(v=='A') return vowel_variants_A[r];
        if(v=='E') return vowel_variants_E[r];
        if(v=='I') return vowel_variants_I[r];
        if(v=='O') return vowel_variants_O[r];
        if(v=='U') return vowel_variants_U[r];
    } else {
        if(v=='A') return vowel_variants_A_DE[r];
        if(v=='E') return vowel_variants_E_DE[r];
        if(v=='I') return vowel_variants_I_DE[r];
        if(v=='O') return vowel_variants_O_DE[r];
        if(v=='U') return vowel_variants_U_DE[r];
    }
    return (Ph){500,1500,2500,1,0};
}

/* UTF-8 decode (robust) */
int utf8_decode_codepoint(const char *s, long idx, long fsize, int *cp_len){
    if(idx >= fsize) return -1;
    unsigned char c0 = (unsigned char)s[idx];
    if(c0 < 0x80){ *cp_len = 1; return c0; }
    if((c0 & 0xE0) == 0xC0 && idx+1 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        if((c1 & 0xC0) != 0x80) return -1;
        *cp_len = 2;
        return ((c0 & 0x1F) << 6) | (c1 & 0x3F);
    }
    if((c0 & 0xF0) == 0xE0 && idx+2 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        unsigned char c2 = (unsigned char)s[idx+2];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80)) return -1;
        *cp_len = 3;
        return ((c0 & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
    }
    if((c0 & 0xF8) == 0xF0 && idx+3 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        unsigned char c2 = (unsigned char)s[idx+2];
        unsigned char c3 = (unsigned char)s[idx+3];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80) || ((c3 & 0xC0) != 0x80)) return -1;
        *cp_len = 4;
        return ((c0 & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
    }
    return -1;
}

/* Map Unicode codepoint to 1..2 ASCII letters (uppercased).
   ß -> SS, Ä/ä->A, Ö/ö->O, Ü/ü->U */
int map_codepoint_to_letters(int cp, char out[2]){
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

/* Peek mapped letters at idx without advancing (returns count and bytes consumed) */
int peek_mapped_letters(const char *text, long fsize, long idx, char buf[2], int *bytes_consumed){
    int cp_len = 0;
    int cp = utf8_decode_codepoint(text, idx, fsize, &cp_len);
    if(cp < 0) return 0;
    int n = map_codepoint_to_letters(cp, buf);
    *bytes_consumed = cp_len;
    return n;
}

/* Match mapped sequence (pattern ASCII) starting at idx; returns bytes advanced if matched */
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

/* Heuristic: is this vowel letter? */
int is_vowel_letter(char c){
    c = toupper((unsigned char)c);
    return (c=='A'||c=='E'||c=='I'||c=='O'||c=='U');
}

/* Heuristic: lengthen vowel if word is long or at phrase boundary */
double vowel_length_factor(const char *text, long fsize, long idx, int seg_bytes){
    /* simple heuristic: look at word length (count letters until space/punct) */
    long i = idx;
    int letters = 0;
    while(i < fsize){
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, i, fsize, &cp_len);
        if(cp < 0) break;
        char mapped[2];
        int n = map_codepoint_to_letters(cp, mapped);
        if(n==0) break;
        letters += n;
        i += cp_len;
    }
    double factor = 1.0;
    if(letters >= 8) factor *= 1.35;
    else if(letters >= 5) factor *= 1.15;
    /* if at sentence start, slightly longer */
    if(idx == 0) factor *= 1.05;
    return factor;
}

/* Add plosive burst at onset (short high-energy noise) */
void add_plosive_burst(double *buf, int samples, double strength){
    int burst_len = (int)(0.006 * SR); /* 6 ms burst */
    if(burst_len > samples) burst_len = samples;
    for(int i=0;i<burst_len;i++){
        double n = ((rand()/(double)RAND_MAX)*2.0 - 1.0);
        double env = 1.0 - (double)i / burst_len;
        buf[i] += n * strength * env;
    }
}

/* Add fricative noise (highpass) across buffer */
void add_fricative(double *buf, int samples, double strength){
    double state = 0.0;
    for(int i=0;i<samples;i++){
        double n = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * 0.6;
        /* simple highpass: subtract lowpassed state */
        state = 0.995 * state + 0.005 * n;
        double hp = n - state;
        buf[i] += hp * strength;
    }
}

/* Main: read file, parse, synthesize with improved prosody */
int main(int argc, char **argv){
    if(argc < 2){ fprintf(stderr,"Usage: %s [-de] [-speed 1.0] [-breath 1] input.txt\n", argv[0]); return 1; }

    const char *infile = NULL;
    for(int a=1;a<argc;a++){
        if(strcmp(argv[a], "-de")==0) LANG_DE = 1;
        else if(strcmp(argv[a], "-breath")==0 && a+1<argc){ ENABLE_BREATH = atoi(argv[++a]); }
        else if(strcmp(argv[a], "-speed")==0 && a+1<argc){ GLOBAL_SPEED = atof(argv[++a]); if(GLOBAL_SPEED<=0) GLOBAL_SPEED=1.0; }
        else infile = argv[a];
    }
    if(!infile){ fprintf(stderr,"No input file specified.\n"); return 1; }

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

    /* iterate over text, produce segments with prosody */
    long i = 0;
    while(i < fsize){
        /* Skip leading whitespace and play small pause */
        int cp_len = 0;
        int cp = utf8_decode_codepoint(text, i, fsize, &cp_len);
        if(cp < 0){ i++; continue; }
        if(cp_len==1 && isspace((unsigned char)cp)){
            int gap_samples = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
            int16_t *gap = calloc(gap_samples, sizeof(int16_t));
            if(!gap) break;
            play_buffer(pcm, gap, gap_samples);
            free(gap);
            i += cp_len;
            continue;
        }

        /* If punctuation, handle pause and continue */
        if(cp_len==1){
            unsigned char ch = (unsigned char)cp;
            if(ch==','||ch==';'||ch==':'||ch=='.'||ch=='!'||ch=='?'){
                play_pause_for_punct(pcm, ch);
                i += cp_len;
                continue;
            }
        }

        /* At sentence start: optional breath */
        if(ENABLE_BREATH){
            /* simple heuristic: if previous char was punctuation or start of file */
            int prev = (i==0) ? 1 : 0;
            if(!prev){
                /* check previous non-space char */
                long j = i-1;
                while(j>0 && isspace((unsigned char)text[j])) j--;
                if(j==0) prev = 1;
                else if(text[j]=='.' || text[j]=='!' || text[j]=='?') prev = 1;
            }
            if(prev){
                play_breath(pcm, 0.08 / GLOBAL_SPEED); /* 80ms breath */
            }
        }

        /* Build a segment: prefer SCH trigraph, then digraphs, else single mapped letter(s) */
        char seg_buf[4] = {0};
        int seg_chars = 0;
        int seg_bytes = 0;

        /* Try to match SCH (mapped) */
        int adv = 0;
        if(match_mapped_sequence(text, fsize, i, "SCH", &adv) && adv>0){
            seg_buf[0]='S'; seg_buf[1]='C'; seg_buf[2]='H'; seg_chars=3; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "TH", &adv) && adv>0){
            seg_buf[0]='T'; seg_buf[1]='H'; seg_chars=2; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "SH", &adv) && adv>0){
            seg_buf[0]='S'; seg_buf[1]='H'; seg_chars=2; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "CH", &adv) && adv>0){
            seg_buf[0]='C'; seg_buf[1]='H'; seg_chars=2; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "AI", &adv) && adv>0){
            seg_buf[0]='A'; seg_buf[1]='I'; seg_chars=2; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "OU", &adv) && adv>0){
            seg_buf[0]='O'; seg_buf[1]='U'; seg_chars=2; seg_bytes=adv;
        } else if(match_mapped_sequence(text, fsize, i, "EE", &adv) && adv>0){
            seg_buf[0]='E'; seg_buf[1]='E'; seg_chars=2; seg_bytes=adv;
        } else {
            /* single codepoint mapping */
            int cp_len2 = 0;
            int cp2 = utf8_decode_codepoint(text, i, fsize, &cp_len2);
            char mapped[2];
            int n = map_codepoint_to_letters(cp2, mapped);
            if(n==0){ i += cp_len2; continue; }
            for(int k=0;k<n;k++) seg_buf[seg_chars++] = mapped[k];
            seg_bytes = cp_len2;
        }

        /* Build phoneme for segment */
        Ph p;
        int is_diph = 0;
        if(seg_chars>=3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){
            p = (Ph){1200,2500,3500,0,1}; is_diph=1;
        } else if(seg_chars==2){
            is_diph = 1;
            if(seg_buf[0]=='T' && seg_buf[1]=='H'){ p = (Ph){250,2200,3000,0,1}; }
            else if(seg_buf[0]=='S' && seg_buf[1]=='H'){ p = (Ph){1200,2500,3500,0,1}; }
            else if(seg_buf[0]=='C' && seg_buf[1]=='H'){ p = (Ph){800,2000,3000,0,2}; }
            else if(seg_buf[0]=='A' && seg_buf[1]=='I'){ p = choose_vowel_variant('A'); }
            else if(seg_buf[0]=='O' && seg_buf[1]=='U'){ p = choose_vowel_variant('O'); }
            else if(seg_buf[0]=='E' && seg_buf[1]=='E'){ p = choose_vowel_variant('E'); }
            else { p = map_ph[seg_buf[0]-'A']; }
        } else {
            char up = seg_buf[0];
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                p = choose_vowel_variant(up);
            } else {
                p = map_ph[up - 'A'];
            }
        }

        /* Determine duration with vowel length heuristic */
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        /* lengthen vowels in long words or phrase boundaries */
        if(p.type==0){
            double vfact = vowel_length_factor(text, fsize, i, seg_bytes);
            dur *= vfact;
        }
        int samples = (int)(dur * SR);
        if(samples < 1) samples = 1;

        /* Prepare resonators with possibility of interpolating from previous formants */
        static double prev_f1=0, prev_f2=0, prev_f3=0;
        double start_f1 = (prev_f1>0)? prev_f1 : p.f1;
        double start_f2 = (prev_f2>0)? prev_f2 : p.f2;
        double start_f3 = (prev_f3>0)? prev_f3 : p.f3;
        /* We'll interpolate linearly from start_* to p.f* across samples */
        BQ b1,b2,b3;
        bq_init(&b1, start_f1, (p.type==0?60.0:120.0));
        bq_init(&b2, start_f2, (p.type==0?90.0:160.0));
        bq_init(&b3, start_f3, (p.type==0?130.0:200.0));

        /* Pitch contour: if sentence ends with '?' then rising; else falling slightly */
        /* Determine if this segment is near sentence end: look ahead for punctuation */
        int lookahead_idx = i + seg_bytes;
        int sentence_end = 0;
        long la = lookahead_idx;
        while(la < fsize){
            int la_len = 0;
            int la_cp = utf8_decode_codepoint(text, la, fsize, &la_len);
            if(la_cp < 0) break;
            if(la_len==1){
                unsigned char ch = (unsigned char)la_cp;
                if(ch=='.' || ch=='!' || ch=='?'){ sentence_end = (ch=='?')?2:1; break; }
                if(isspace(ch)){ la += la_len; continue; }
                break;
            } else break;
        }

        double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
        double pitch_end = pitch + (sentence_end==2 ? 8.0 : -6.0); /* rise for question, fall for statement */

        /* Synthesis buffer (double for intermediate processing) */
        double *dbuf = calloc(samples, sizeof(double));
        if(!dbuf) break;

        /* Reset prev_in for pre-emphasis per segment */
        double prev_in = 0.0;
        double phase = 0.0;

        /* If consonant is plosive (P,T,K,B,D,G) add burst at onset */
        int is_plosive = 0;
        char c0 = seg_buf[0];
        if(c0=='P'||c0=='T'||c0=='K'||c0=='B'||c0=='D'||c0=='G') is_plosive = 1;
        int is_fric = (c0=='S' || (seg_chars>=2 && seg_buf[1]=='H')); /* S, SH */

        for(int s=0;s<samples;s++){
            double tnorm = (double)s / (samples>1 ? (samples-1) : 1);
            /* interpolate formants smoothly */
            double cur_f1 = start_f1 * (1.0 - tnorm) + p.f1 * tnorm;
            double cur_f2 = start_f2 * (1.0 - tnorm) + p.f2 * tnorm;
            double cur_f3 = start_f3 * (1.0 - tnorm) + p.f3 * tnorm;
            /* update resonators' theta/r if frequency changed significantly (approx) */
            b1.theta = 2.0*PI*cur_f1/SR;
            b2.theta = 2.0*PI*cur_f2/SR;
            b3.theta = 2.0*PI*cur_f3/SR;

            double f0 = pitch * (1.0 - tnorm) + pitch_end * tnorm;
            double src = 0.0;
            if(p.voiced){
                src = glottal_next(&phase, f0);
            } else {
                src = noise_shaped(p.type);
            }

            /* plosive burst at onset */
            if(is_plosive && s < (int)(0.008 * SR)){ /* 8ms burst */
                double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) * (1.0 - (double)s / (0.008 * SR));
                src += burst * 0.9;
            }

            /* pre-emphasis */
            double in_pe = src - PRE_EMPH * prev_in;
            prev_in = src;

            /* process through resonators */
            double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);

            /* envelope: softer attack/release for naturalness */
            double env;
            double attack = 0.02; /* 20ms attack */
            double release = 0.12; /* 120ms release */
            if(tnorm < attack) env = tnorm / attack;
            else if(tnorm > 1.0 - release) env = (1.0 - tnorm) / release;
            else env = 1.0;
            if(env < 0) env = 0;
            y *= env * 0.9;

            dbuf[s] = y;
        }

        /* Add fricative energy if needed */
        if(is_fric){
            add_fricative(dbuf, samples, 0.6);
        }

        /* Convert to int16 buffer with normalization and optional plosive shaping */
        int16_t *out = malloc(sizeof(int16_t) * samples);
        if(!out){ free(dbuf); break; }

        /* normalize to TARGET_RMS */
        /* compute RMS of dbuf */
        double sumsq = 0.0;
        for(int s=0;s<samples;s++) sumsq += dbuf[s]*dbuf[s];
        double rms = sqrt(sumsq / samples);
        double scale = 1.0;
        if(rms > 1e-9) scale = (TARGET_RMS / rms);
        for(int s=0;s<samples;s++){
            double v = dbuf[s] * scale * 16000.0;
            if(v > 32767.0) v = 32767.0;
            if(v < -32768.0) v = -32768.0;
            out[s] = (int16_t)lrint(v);
        }

        /* play */
        play_buffer(pcm, out, samples);

        /* free */
        free(dbuf);
        free(out);

        /* store previous formants for interpolation */
        prev_f1 = p.f1; prev_f2 = p.f2; prev_f3 = p.f3;

        /* word/phrase gap logic: look at next mapped char */
        long next_idx = i + seg_bytes;
        if(next_idx < fsize){
            int la_len = 0;
            int la_cp = utf8_decode_codepoint(text, next_idx, fsize, &la_len);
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
                    if(la_len==1){
                        unsigned char nextch = (unsigned char)la_cp;
                        if(nextch == ',' || nextch == ';' || nextch == ':' || nextch == '.' || nextch == '!' || nextch == '?'){
                            play_pause_for_punct(pcm, nextch);
                            i = next_idx + la_len;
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

