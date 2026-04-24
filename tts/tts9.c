/*
 synth_alsa_fast_vowels_improved_legato.c
 Verbesserte Version mit flüssigeren Übergängen zwischen Segmenten:
 - prev_in und phase über Segmente hinweg beibehalten (Kontinuität)
 - Crossfade/Overlap (Legato) zwischen Segmenten
 - Formant-Interpolation (sanfter Übergang der Formanten)
 - weichere ADSR-Hüllkurve (raised-cosine Attack/Release)
 - Legato-Gap-Reduktion bei Vokal-Folge
 - UTF-8 robust, ß->SS Mapping, SCH-Erkennung, etc.

 Compile:
   gcc synth_alsa_fast_vowels_improved_legato.c -lm -lasound -o synth_alsa_fast_vowels_improved_legato

 Usage:
   ./synth_alsa_fast_vowels_improved_legato [-de] input.txt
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

/* language flag (0 = english/default, 1 = german) */
int LANG_DE = 0;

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
/* English/default variants (kept from original) */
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

/* German vowel variants (slightly tuned) */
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

/* Utility: is ASCII vowel (A,E,I,O,U) */
int is_ascii_vowel(char c){
    return (c=='A' || c=='E' || c=='I' || c=='O' || c=='U');
}

int main(int argc, char **argv){
    if(argc < 2){ fprintf(stderr,"Usage: %s [-de] input.txt\n", argv[0]); return 1; }

    /* parse args */
    const char *infile = NULL;
    for(int a=1;a<argc;a++){
        if(strcmp(argv[a], "-de")==0){ LANG_DE = 1; }
        else { infile = argv[a]; }
    }
    if(!infile){ fprintf(stderr,"No input file specified.\nUsage: %s [-de] input.txt\n", argv[0]); return 1; }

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

    /* global continuity variables across segments */
    double prev_in = 0.0;
    double phase = 0.0;

    /* previous output buffer for crossfade */
    int16_t *prev_out = NULL;
    int prev_len = 0;
    int overlap_ms = 30; /* 20..40 ms ausprobieren */
    int overlap_samples = (int)(overlap_ms * 0.001 * SR);

    /* previous formant targets for interpolation (initialize to neutral) */
    double prev_f1 = 500.0, prev_f2 = 1500.0, prev_f3 = 2500.0;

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
        if(match_mapped_sequence(text, fsize, i, "SCH", &adv) && adv > 0){
            /* consume bytes for SCH */
            seg_chars = 3;
            seg_buf[0] = 'S'; seg_buf[1] = 'C'; seg_buf[2] = 'H';
            seg_bytes = adv;
        } else {
            /* try two-letter digraphs: TH, SH, CH, AI, OU, EE */
            if(match_mapped_sequence(text, fsize, i, "TH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='T'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "SH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='S'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "CH", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='C'; seg_buf[1]='H'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "AI", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='A'; seg_buf[1]='I'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "OU", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='O'; seg_buf[1]='U'; seg_bytes = adv;
            } else if(match_mapped_sequence(text, fsize, i, "EE", &adv) && adv > 0){
                seg_chars = 2; seg_buf[0]='E'; seg_buf[1]='E'; seg_bytes = adv;
            } else {
                /* single mapped letter already in seg_buf, seg_bytes already cp_len */
            }
        }

        /* Build phoneme p for the segment */
        Ph p;
        int is_diph = 0;
        if(seg_chars >= 3 && seg_buf[0]=='S' && seg_buf[1]=='C' && seg_buf[2]=='H'){
            /* SCH: treat similar to SH */
            p = (Ph){1200,2500,3500,0,1};
            is_diph = 1;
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

        /* duration */
        double dur = DUR_LETTER_BASE / SPEED_FACTOR;
        if(p.type==0) dur *= DUR_VOWEL_MULT;
        if(is_diph) dur *= DUR_DIPH_MULT;
        int samples = (int)(dur * SR);
        if(samples <= 0) samples = 1;
        int16_t *out = malloc(sizeof(int16_t) * samples);
        if(!out) break;

        /* initialize BQ with starting values based on previous formants to allow interpolation */
        BQ b1,b2,b3;
        /* start from previous formants to create smooth portamento */
        bq_init(&b1, prev_f1, (p.type==0?60.0:120.0));
        bq_init(&b2, prev_f2, (p.type==0?90.0:160.0));
        bq_init(&b3, prev_f3, (p.type==0?130.0:200.0));

        /* target formants are p.f1..p.f3 */
        double f1_start = b1.f, f2_start = b2.f, f3_start = b3.f;
        double f1_tgt = p.f1, f2_tgt = p.f2, f3_tgt = p.f3;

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

        /* Envelope parameters (in ms) */
        double attack_ms = 8.0 / SPEED_FACTOR;
        double release_ms = 40.0 / SPEED_FACTOR;
        int attack_samples = (int)(attack_ms * 0.001 * SR);
        int release_samples = (int)(release_ms * 0.001 * SR);
        if(attack_samples < 1) attack_samples = 1;
        if(release_samples < 1) release_samples = 1;

        /* per-sample processing with formant interpolation and continuity */
        for(int s=0;s<samples;s++){
            double t = (double)s / (samples-1);
            double f0 = pitch * (1.0 - t) + pitch_end * t;

            /* interpolate formants linearly */
            double f1_now = f1_start * (1.0 - t) + f1_tgt * t;
            double f2_now = f2_start * (1.0 - t) + f2_tgt * t;
            double f3_now = f3_start * (1.0 - t) + f3_tgt * t;

            /* update BQ parameters (theta and r) for smoother transitions */
            b1.theta = 2.0*PI*f1_now/SR;
            b2.theta = 2.0*PI*f2_now/SR;
            b3.theta = 2.0*PI*f3_now/SR;
            /* keep bw constant per filter type, but r depends on bw */
            b1.r = exp(-PI * b1.bw / SR);
            b2.r = exp(-PI * b2.bw / SR);
            b3.r = exp(-PI * b3.bw / SR);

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

            /* pre-emphasis using persistent prev_in for continuity */
            double in_pe = src - PRE_EMPH * prev_in;
            prev_in = src;

            double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);

            /* smoother raised-cosine attack/release envelope */
            double env = 1.0;
            if(s < attack_samples){
                double x = (double)s / attack_samples;
                env = 0.5 - 0.5 * cos(PI * x); /* 0..1 */
            } else if(s > samples - release_samples){
                double x = (double)(s - (samples - release_samples)) / release_samples;
                if(x < 0) x = 0;
                if(x > 1) x = 1;
                env = 0.5 + 0.5 * cos(PI * x); /* 1..0 */
            } else {
                env = 1.0;
            }
            if(env < 0) env = 0;

            y *= env * 0.9;
            if(y > 1.0) y = 1.0;
            if(y < -1.0) y = -1.0;
            out[s] = (int16_t)(y * 16000.0);
        }

        /* normalize and prepare for playback */
        normalize_rms(out, samples, TARGET_RMS);

        /* Crossfade with prev_out if present */
        if(prev_out && prev_len > 0 && overlap_samples > 0){
            int ov = overlap_samples;
            if(ov > prev_len) ov = prev_len;
            if(ov > samples) ov = samples;

            /* play previous buffer up to its non-overlapped part */
            int prev_play = prev_len - ov;
            if(prev_play > 0){
                play_buffer(pcm, prev_out, prev_play);
            }

            /* mix overlap: tail of prev_out with head of out */
            for(int k=0;k<ov;k++){
                double a = (double)k / (ov - 1.0); /* 0..1 */
                int idx_prev = prev_len - ov + k;
                int idx_new  = k;
                double v_prev = prev_out[idx_prev] / 32768.0;
                double v_new  = out[idx_new] / 32768.0;
                double mixed = v_prev * (1.0 - a) + v_new * a;
                /* clamp */
                if(mixed > 1.0) mixed = 1.0;
                if(mixed < -1.0) mixed = -1.0;
                out[idx_new] = (int16_t)lrint(mixed * 32767.0);
            }

            /* play the new buffer (full) */
            play_buffer(pcm, out, samples);
        } else {
            /* no previous buffer: play directly */
            play_buffer(pcm, out, samples);
        }

        /* free previous and keep current as previous for next iteration */
        if(prev_out) free(prev_out);
        prev_out = malloc(sizeof(int16_t) * samples);
        if(prev_out) memcpy(prev_out, out, sizeof(int16_t) * samples);
        prev_len = samples;

        free(out);

        /* update prev formants to current targets for next interpolation */
        prev_f1 = f1_tgt; prev_f2 = f2_tgt; prev_f3 = f3_tgt;

        /* word/letter gap logic with Legato: reduce gap if next mapped char is vowel */
        long next_idx = i + seg_bytes;
        if(next_idx < fsize){
            int la_cp_len = 0;
            int la_cp = utf8_decode_codepoint(text, next_idx, fsize, &la_cp_len);
            if(la_cp >= 0){
                char la_map[2];
                int la_n = map_codepoint_to_letters(la_cp, la_map);
                if(la_n){
                    /* if next mapped letter is vowel, reduce gap (legato) */
                    char next_up = toupper((unsigned char)la_map[0]);
                    int is_vowel = is_ascii_vowel(next_up);
                    int gap_samples;
                    if(is_vowel){
                        gap_samples = (int)((INTER_LETTER_GAP * 0.05 / SPEED_FACTOR) * SR); /* very small gap */
                    } else {
                        gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
                    }
                    if(gap_samples > 0){
                        int16_t *gap = calloc(gap_samples, sizeof(int16_t));
                        if(!gap) break;
                        play_buffer(pcm, gap, gap_samples);
                        free(gap);
                    }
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

    /* play any remaining part of prev_out that wasn't played (if any) */
    if(prev_out && prev_len > 0){
        /* If previous buffer was fully played already, this will be silence; safe to attempt */
        play_buffer(pcm, prev_out, prev_len);
        free(prev_out);
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}

