/*
 tts.c
 Amalgamierte Version von synth_de.c mit sanfteren Ein-/Ausblendungen für Laute,
 Verbesserungen für klare deutsche Aussprache (Vokale, Frikative, Auslautverhärtung)
 und angepasster Prosodie/Pausen für Nachrichten‑/Interviewtexte.

 Kompilieren:
   gcc -O2 -o tts tts.c -lasound -lm
 Ausführen:
   ./tts input.txt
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

/* Timing und Tuning – etwas langsamer und deutlicher */
#define SPEED_FACTOR      1.5
#define DUR_LETTER_BASE   0.32
#define DUR_VOWEL_MULT    1.25   /* Vokale länger für bessere Verständlichkeit */
#define DUR_DIPH_MULT     1.30
#define INTER_LETTER_GAP  0.020
#define INTER_WORD_GAP    0.18
#define PAUSE_COMMA       0.26
#define PAUSE_PERIOD      0.60
#define PAUSE_QUESTION    0.55

/* Klangparameter */
static double GLOTTAL_BANDLIMIT = 0.6;
/* etwas geringere Pre-Emphasis, damit Formanten klarer und weniger zischelig wirken */
static double PRE_EMPH = 0.94;
static double TARGET_RMS = 0.08;

/* Ruhigere Grundfrequenz, klarere deutsche Prosodie */
static double PITCH_BASE = 115.0;
static double PITCH_VARIANCE = 4.0;

/* German default */
static int LANG_DE = 1;

/* Phonemstruktur */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
typedef struct { double f,bw,r,theta,s1,s2; } BQ;

/* Resonator */
static void bq_init(BQ *b, double freq, double bw){
    b->f = freq; b->bw = bw;
    b->r = exp(-PI*bw/SR);
    b->theta = 2.0*PI*freq/SR;
    b->s1 = b->s2 = 0.0;
}
static double bq_process(BQ *b, double in){
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1;
    b->s1 = out;
    return out * (1.0 - b->r);
}

/* Vokalvarianten (deutsch, noch klarer artikuliert) */
static Ph V_A[3] = {
    { 780, 1300, 2600, 1, 0 },
    { 750, 1250, 2500, 1, 0 },
    { 800, 1350, 2700, 1, 0 }
};
static Ph V_E[3] = {
    { 500, 2000, 2700, 1, 0 },
    { 480, 1950, 2600, 1, 0 },
    { 520, 2100, 2800, 1, 0 }
};
static Ph V_I[3] = {
    { 300, 2500, 3100, 1, 0 },
    { 280, 2400, 3000, 1, 0 },
    { 320, 2600, 3200, 1, 0 }
};
static Ph V_O[3] = {
    { 420, 950, 2600, 1, 0 },
    { 440, 1000, 2700, 1, 0 },
    { 400, 920, 2500, 1, 0 }
};
static Ph V_U[3] = {
    { 360, 750, 2700, 1, 0 },
    { 350, 720, 2600, 1, 0 },
    { 380, 800, 2800, 1, 0 }
};

/* Basismapping für Konsonanten */
static Ph map_ph[26];
static void init_map(){
    for(int i=0;i<26;i++){
        map_ph[i].voiced=1;
        map_ph[i].f1=500; map_ph[i].f2=1500; map_ph[i].f3=2500;
        map_ph[i].type=0;
    }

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

    /* Frikative /S/ und /Z/ etwas realistischer */
    map_ph['S'-'A'] = (Ph){4000,6500,8000,0,1}; /* stimmlose alveolare Frikative */
    map_ph['T'-'A'] = (Ph){3000,5000,7000,0,2};
    map_ph['V'-'A'] = (Ph){400,3000,5000,1,1}; /* stimmhaftes v im Inlaut */
    map_ph['W'-'A'] = (Ph){300,900,2400,1,0};
    map_ph['X'-'A'] = (Ph){2000,4000,6000,0,1};
    map_ph['Y'-'A'] = (Ph){300,2200,3000,1,0};
    map_ph['Z'-'A'] = (Ph){3500,6000,7500,1,1}; /* stimmhaftes /z/ */
}

/* ALSA Setup */
static int setup_alsa(snd_pcm_t **handle){
    int err; snd_pcm_t *pcm;
    if((err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0){
        fprintf(stderr,"ALSA open error: %s\n", snd_strerror(err)); return err;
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
        fprintf(stderr,"ALSA hw params error: %s\n", snd_strerror(err)); snd_pcm_close(pcm); return err;
    }
    *handle = pcm;
    return 0;
}

/* Playback helper */
static int play_buffer(snd_pcm_t *pcm, int16_t *buf, int samples){
    int written = 0;
    while(written < samples){
        int frames = snd_pcm_writei(pcm, buf + written, samples - written);
        if(frames == -EPIPE){ snd_pcm_prepare(pcm); continue; }
        else if(frames < 0){ frames = snd_pcm_recover(pcm, frames, 0); if(frames < 0) return frames; continue; }
        written += frames;
    }
    return 0;
}

/* RMS Normalisierung */
static double compute_rms(int16_t *buf, int n){
    double sum=0;
    for(int i=0;i<n;i++){ double v = buf[i]/32768.0; sum += v*v; }
    return sqrt(sum / n);
}
static void normalize_rms(int16_t *buf, int n, double target){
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

/* Glottalquelle (leicht bandbegrenzte Sägezahnähnliche Welle) */
static double glottal_next(double *phase, double f0){
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;
    double saw = 2.0 * (*phase) - 1.0;
    static double state = 0.0;
    state = GLOTTAL_BANDLIMIT * state + (1.0 - GLOTTAL_BANDLIMIT) * saw;
    return state * 0.9;
}

/* Weißes Rauschen mit Typen für Frikative/Plosive */
static double noise_shaped(int type){
    double n = ((rand()/(double)RAND_MAX)*2.0 - 1.0);
    if(type==1){
        static double prev_n = 0.0;
        double diff = n - 0.95 * prev_n;
        prev_n = n;
        return diff * 1.0;
    }
    if(type==2) return n * 0.9;
    if(type==3) return n * 0.35;
    return n * 0.45;
}

/* UTF-8 Decodierung */
static int utf8_decode(const char *s, long idx, long fsize, int *cp_len){
    if(idx >= fsize) return -1;
    unsigned char c0 = (unsigned char)s[idx];
    if(c0 < 0x80){ *cp_len = 1; return c0; }
    if((c0 & 0xE0) == 0xC0 && idx+1 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1];
        if((c1 & 0xC0) != 0x80) return -1;
        *cp_len = 2; return ((c0 & 0x1F) << 6) | (c1 & 0x3F);
    }
    if((c0 & 0xF0) == 0xE0 && idx+2 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1], c2 = (unsigned char)s[idx+2];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80)) return -1;
        *cp_len = 3; return ((c0 & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
    }
    if((c0 & 0xF8) == 0xF0 && idx+3 < fsize){
        unsigned char c1 = (unsigned char)s[idx+1], c2 = (unsigned char)s[idx+2], c3 = (unsigned char)s[idx+3];
        if(((c1 & 0xC0) != 0x80) || ((c2 & 0xC0) != 0x80) || ((c3 & 0xC0) != 0x80)) return -1;
        *cp_len = 4; return ((c0 & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
    }
    return -1;
}

/* Map Unicode zu 1..2 ASCII Buchstaben (Großbuchstaben) */
static int map_cp_to_letters(int cp, char out[2]){
    if(cp <= 0x7F){
        unsigned char ch = (unsigned char)cp;
        if(isalpha(ch)){ out[0] = (char)toupper(ch); return 1; }
        return 0;
    }
    if(cp == 0x00C4 || cp == 0x00E4){ out[0] = 'A'; return 1; } /* Ä/ä -> A */
    if(cp == 0x00D6 || cp == 0x00F6){ out[0] = 'O'; return 1; } /* Ö/ö -> O */
    if(cp == 0x00DC || cp == 0x00FC){ out[0] = 'U'; return 1; } /* Ü/ü -> U */
    if(cp == 0x00DF){ out[0] = 'S'; out[1] = 'S'; return 2; }   /* ß -> SS */
    return 0;
}

/* Peek mapped letters */
static int peek_mapped(const char *text, long fsize, long idx, char buf[2], int *bytes){
    int cp_len=0; int cp = utf8_decode(text, idx, fsize, &cp_len);
    if(cp < 0) return 0;
    int n = map_cp_to_letters(cp, buf);
    *bytes = cp_len;
    return n;
}

/* Match mapped sequence like "SCH", "TSCH", "AU", "EI" */
static int match_mapped_seq(const char *text, long fsize, long idx, const char *pat, int *bytes_adv){
    long cur = idx; int p = 0; int plen = (int)strlen(pat); *bytes_adv = 0;
    while(p < plen && cur < fsize){
        char mapped[2]; int consumed=0;
        int n = peek_mapped(text, fsize, cur, mapped, &consumed);
        if(n == 0) return 0;
        for(int k=0;k<n && p<plen;k++){
            if(toupper((unsigned char)mapped[k]) != (unsigned char)pat[p]) return 0;
            p++;
        }
        cur += consumed;
        *bytes_adv = (int)(cur - idx);
    }
    return (p == plen);
}

/* Hilfsfunktionen für Kontext */
static int get_prev_cp(const char *text, long fsize, long idx, long *prev_idx, int *cp_out, int *cp_len_out){
    if(idx <= 0) return -1;
    long j = idx - 1;
    while(j >= 0 && ((unsigned char)text[j] & 0xC0) == 0x80) j--;
    if(j < 0) return -1;
    int cp_len=0; int cp = utf8_decode(text, j, fsize, &cp_len);
    if(cp < 0) return -1;
    *prev_idx = j; *cp_out = cp; *cp_len_out = cp_len;
    return 0;
}
static int prev_is_front_vowel(const char *text, long fsize, long idx){
    long prev; int cp, cp_len;
    if(get_prev_cp(text,fsize,idx,&prev,&cp,&cp_len) < 0) return 0;
    if(cp=='e' || cp=='E' || cp=='i' || cp=='I' || cp=='y' || cp=='Y') return 1;
    if(cp==0x00C4 || cp==0x00E4 || cp==0x00D6 || cp==0x00F6 || cp==0x00DC || cp==0x00FC) return 1;
    return 0;
}
static int at_word_start(const char *text, long fsize, long idx){
    if(idx <= 0) return 1;
    long prev; int cp, cp_len;
    if(get_prev_cp(text,fsize,idx,&prev,&cp,&cp_len) < 0) return 1;
    char mapped[2]; int n = map_cp_to_letters(cp, mapped);
    return (n == 0);
}

/* Wortende? (kein weiterer Buchstabe nach diesem Segment) */
static int at_word_end(const char *text, long fsize, long idx, int seg_bytes){
    long end = idx + seg_bytes;
    if (end >= fsize) return 1;
    int cp_len = 0; int cp = utf8_decode(text, end, fsize, &cp_len);
    if (cp < 0) return 1;
    if (cp <= 0x7F && isalpha((unsigned char)cp)) return 0;
    return 1;
}

/* Auslautverhärtung: stimmlose Entsprechung bestimmter Konsonanten */
static char devoiced_char(char c){
    switch(c){
        case 'B': return 'P';
        case 'D': return 'T';
        case 'G': return 'K';
        case 'V': return 'F';
        default:  return c;
    }
}

/* Play pause for punctuation (inkl. :, ;, - und !) */
static void play_punct(snd_pcm_t *pcm, char punct){
    double pause_s = INTER_WORD_GAP / SPEED_FACTOR;
    if(punct == ',' || punct == ':' || punct == ';' || punct == '-')
        pause_s = PAUSE_COMMA / SPEED_FACTOR;
    else if(punct == '.' || punct == '!' )
        pause_s = PAUSE_PERIOD / SPEED_FACTOR;
    else if(punct == '?')
        pause_s = PAUSE_QUESTION / SPEED_FACTOR;

    int gap = (int)(pause_s * SR);
    int16_t *buf = calloc(gap, sizeof(int16_t));
    if(buf){ play_buffer(pcm, buf, gap); free(buf); }
}

/* Wähle Vokalvariante */
static Ph choose_vowel(char v){
    int r = rand() % 3;
    if(v=='A') return V_A[r];
    if(v=='E') return V_E[r];
    if(v=='I') return V_I[r];
    if(v=='O') return V_O[r];
    if(v=='U') return V_U[r];
    return (Ph){500,1500,2500,1,0};
}

/* Raised-cosine Hüllkurve (0..1) für n in [0..N] */
static double raised_cosine(double n, double N){
    if(N <= 0) return 1.0;
    double x = n / N;
    if(x <= 0.0) return 0.0;
    if(x >= 1.0) return 1.0;
    return 0.5 * (1.0 - cos(PI * x));
}

/* Synthese eines Segments (ein Buchstabe oder Digraph) mit Formant‑Interpolation */
static void synth_segment(snd_pcm_t *pcm, Ph p, int is_diph, const char *text, long fsize, long idx, int seg_bytes){
    double dur = DUR_LETTER_BASE / SPEED_FACTOR;
    if(p.type==0) dur *= DUR_VOWEL_MULT;
    if(is_diph)   dur *= DUR_DIPH_MULT;

    /* Kürzung für Frikative */
    if(p.type == 1){
        dur *= 0.80;
    }

    int samples = (int)(dur * SR);
    if(samples < 1) samples = 1;
    int16_t *out = malloc(sizeof(int16_t) * samples);
    if(!out) return;

    /* Wähle Bandbreiten abhängig vom Typ – engere Vokalbandbreiten für Klarheit */
    double bw1 = (p.type==0 ? 45.0 : 120.0);
    double bw2 = (p.type==0 ? 75.0 : 160.0);
    double bw3 = (p.type==0 ? 105.0 : 200.0);
    if(p.type == 1){
        bw1 = 300.0;
        bw2 = 500.0;
        bw3 = 1200.0;
    }

    BQ b1,b2,b3;
    bq_init(&b1, p.f1>0? p.f1:500,  bw1);
    bq_init(&b2, p.f2>0? p.f2:1500, bw2);
    bq_init(&b3, p.f3>0? p.f3:2500, bw3);

    /* Prosodie: leichte Kontur, Fragezeichen hebt am Ende */
    double pitch = PITCH_BASE + (rand()/(double)RAND_MAX - 0.5) * PITCH_VARIANCE;
    long la = idx + seg_bytes;
    int end_of_sentence = 0;
    if(la < fsize){
        int cp_len=0; int cp = utf8_decode(text, la, fsize, &cp_len);
        if(cp == '?' ) end_of_sentence = 2;
        else if(cp == '.' || cp == '!') end_of_sentence = 1;
    } else end_of_sentence = 1;

    double pitch_end;
    if (end_of_sentence == 2) {
        pitch_end = pitch + 10.0; /* Frage: deutlicher Anstieg */
    } else if (end_of_sentence == 1) {
        pitch_end = pitch - 8.0;  /* Punkt/Ausruf: leichte Senkung */
    } else {
        pitch_end = pitch + 2.0;  /* innerhalb der Phrase: leicht ansteigend */
    }

    /* Attack/Release in Samples: basierend auf Segmentlänge, mit Typ-spezif. Faktoren */
    int attack_samples, release_samples;
    attack_samples = (int)(0.06 * samples);
    release_samples = (int)(0.15 * samples);

    if(attack_samples < 1) attack_samples = 1;
    if(release_samples < 1) release_samples = 1;
    if(attack_samples > samples/2) attack_samples = samples/2;
    if(release_samples > samples/2) release_samples = samples/2;

    if(p.type == 1){
        attack_samples  = (int)fmax(1.0, samples * 0.03);
        release_samples = (int)fmax(1.0, samples * 0.30);
    }
    if(p.type == 2){
        attack_samples  = (int)fmax(1.0, samples * 0.005);
        release_samples = (int)fmax(1.0, samples * 0.10);
    }
    if(p.type == 3){
        attack_samples  = (int)fmax(1.0, samples * 0.04);
        release_samples = (int)fmax(1.0, samples * 0.12);
    }

    double prev_in = 0.0;
    double phase = 0.0;
    double prev_noise = 0.0;

    for(int s=0;s<samples;s++){
        double t = (double)s / (double)samples;
        double f0 = pitch * (1.0 - t) + pitch_end * t;
        double src = 0.0;

        if(p.type == 1){
            /* Frikativ: HF-betontes Rauschen */
            src = noise_shaped(1);
            double hp = src - 0.98 * prev_noise;
            prev_noise = src;
            src = hp * 1.15;
        } else {
            if(p.voiced) src = glottal_next(&phase, f0);
            else         src = noise_shaped(p.type);

            if(p.type==2 && s < (int)(0.012 * SR / SPEED_FACTOR)){
                double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0)
                               * (1.0 - (double)s / ((0.012 * SR / SPEED_FACTOR)));
                src += burst * 0.9;
            }
        }

        double in_pe = src - PRE_EMPH * prev_in;
        prev_in = src;
        double y = bq_process(&b1, in_pe) + bq_process(&b2, in_pe) + bq_process(&b3, in_pe);

        /* Raised-cosine Attack/Release */
        double env;
        if(s < attack_samples){
            env = raised_cosine((double)s, (double)attack_samples);
        } else if(s >= samples - release_samples){
            env = raised_cosine((double)(samples - s), (double)release_samples);
        } else {
            env = 1.0;
        }

        /* Typabhängige Verstärkung:
           Vokale leicht lauter, Konsonanten minimal zurückgenommen */
        double type_gain = 1.0;
        if (p.type == 0) type_gain = 1.08; /* Vokale */
        if (p.type == 1) type_gain = 0.98; /* Frikative leicht leiser */
        if (p.type == 2) type_gain = 1.02; /* Plosive moderat */
        if (p.type == 3) type_gain = 0.95; /* Nasale etwas leiser */

        y *= env * type_gain * 0.90;

        if(y > 1.0) y = 1.0;
        if(y < -1.0) y = -1.0;
        out[s] = (int16_t)(y * 16000.0);
    }

    /* Ziel-RMS je nach Typ leicht anpassen */
    double target = TARGET_RMS;
    if(p.type == 0) target *= 1.10; /* Vokale noch etwas prominenter */
    if(p.type == 1) target *= 0.88; /* Zischlaute etwas zügeln */
    if(p.type == 2) target *= 1.02; /* Plosive leicht lauter als Basis */
    normalize_rms(out, samples, target);

    play_buffer(pcm, out, samples);
    free(out);

    /* kurzer Buchstabenabstand */
    int gap_samples = (int)((INTER_LETTER_GAP / SPEED_FACTOR) * SR);
    int16_t *gap = calloc(gap_samples, sizeof(int16_t));
    if(gap){ play_buffer(pcm, gap, gap_samples); free(gap); }
}

/* Hauptverarbeitung: Tokenisierung mit Priorität für längere Muster */
int main(int argc, char **argv){
    if(argc < 2){
        fprintf(stderr,"Usage: %s [-en] input.txt\n", argv[0]);
        return 1;
    }
    const char *infile = NULL;
    for(int a=1;a<argc;a++){
        if(strcmp(argv[a],"-en")==0) LANG_DE=0;
        else infile = argv[a];
    }
    if(!infile){
        fprintf(stderr,"No input file\n");
        return 1;
    }

    srand((unsigned)time(NULL));
    init_map();

    FILE *f = fopen(infile,"rb");
    if(!f){ perror("open"); return 1; }
    if(fseek(f,0,SEEK_END)!=0){ perror("fseek"); fclose(f); return 1; }
    long fsize = ftell(f);
    if(fsize < 0){ perror("ftell"); fclose(f); return 1; }
    fseek(f,0,SEEK_SET);
    char *text = malloc(fsize+2);
    if(!text){ fclose(f); fprintf(stderr,"malloc\n"); return 1; }
    if(fread(text,1,fsize,f) != (size_t)fsize){
        fclose(f); free(text); fprintf(stderr,"read\n"); return 1;
    }
    text[fsize]=0; fclose(f);

    snd_pcm_t *pcm;
    if(setup_alsa(&pcm) < 0){
        free(text);
        return 1;
    }

    for(long i=0;i<fsize;){
        int cp_len=0; int cp = utf8_decode(text, i, fsize, &cp_len);
        if(cp < 0){ i++; continue; }

        /* ASCII punctuation and whitespace */
        if(cp_len==1){
            unsigned char ch = (unsigned char)cp;

            /* Satzzeichen inkl. Doppelpunkt, Strich, Semikolon, Ausrufezeichen */
            if(ch==',' || ch=='.' || ch=='?' || ch==':' || ch==';' || ch=='-' || ch=='!'){
                play_punct(pcm, ch);
                i += cp_len;
                continue;
            }

            if(isspace(ch)){
                /* Absatz: doppelter Zeilenumbruch -> längere Pause wie Punkt */
                if(ch=='\n' && (i+1 < fsize) && text[i+1]=='\n'){
                    int gap = (int)((PAUSE_PERIOD / SPEED_FACTOR) * SR);
                    int16_t *g = calloc(gap,sizeof(int16_t));
                    if(g){ play_buffer(pcm,g,gap); free(g); }
                    i += 2; /* beide Newlines überspringen */
                    continue;
                } else {
                    int gap = (int)((INTER_WORD_GAP / SPEED_FACTOR) * SR);
                    int16_t *g = calloc(gap,sizeof(int16_t));
                    if(g){ play_buffer(pcm,g,gap); free(g); }
                    i += cp_len;
                    continue;
                }
            }
        }

        /* Priorisierte Muster: TSCH, SCH, CH, PF, QU, AU, EI, IE, NG */
        int adv=0;
        char seg[5] = {0};
        int seg_chars=0;
        int seg_bytes = cp_len;

        if(match_mapped_seq(text,fsize,i,"TSCH",&adv) && adv>0){
            seg_chars=4; seg[0]='T'; seg[1]='S'; seg[2]='C'; seg[3]='H'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"SCH",&adv) && adv>0){
            seg_chars=3; seg[0]='S'; seg[1]='C'; seg[2]='H'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"CH",&adv) && adv>0){
            seg_chars=2; seg[0]='C'; seg[1]='H'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"PF",&adv) && adv>0){
            seg_chars=2; seg[0]='P'; seg[1]='F'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"QU",&adv) && adv>0){
            seg_chars=2; seg[0]='Q'; seg[1]='U'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"AU",&adv) && adv>0){
            seg_chars=2; seg[0]='A'; seg[1]='U'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"EI",&adv) && adv>0){
            seg_chars=2; seg[0]='E'; seg[1]='I'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"IE",&adv) && adv>0){
            seg_chars=2; seg[0]='I'; seg[1]='E'; seg_bytes=adv;
        } else if(match_mapped_seq(text,fsize,i,"NG",&adv) && adv>0){
            seg_chars=2; seg[0]='N'; seg[1]='G'; seg_bytes=adv;
        } else {
            /* single mapped letter */
            char mapped[2]; int m = peek_mapped(text,fsize,i,mapped,&adv);
            if(m==0){ i += adv; continue; }
            for(int k=0;k<m;k++) seg[seg_chars++] = mapped[k];
            seg_bytes = adv;
        }

        /* Auslautverhärtung für einfache Konsonanten am Wortende */
        if (seg_chars == 1 && at_word_end(text, fsize, i, seg_bytes)) {
            seg[0] = devoiced_char(seg[0]);
        }

        /* Build phonem p with German rules */
        Ph p; int is_diph = 0;
        if(seg_chars>=4 && seg[0]=='T' && seg[1]=='S' && seg[2]=='C' && seg[3]=='H'){
            /* „tsch“-Laut */
            p = (Ph){2500,3500,4500,0,2}; is_diph=1;
        } else if(seg_chars>=3 && seg[0]=='S' && seg[1]=='C' && seg[2]=='H'){
            /* /ʃ/ (SCH) – stimmlose palatale Frikative */
            p = (Ph){1500,3500,6500,0,1}; is_diph=1;
        } else if(seg_chars==2){
            is_diph=1;
            if(seg[0]=='C' && seg[1]=='H'){
                if(prev_is_front_vowel(text,fsize,i))
                    p = (Ph){2000,3500,6000,0,1}; /* ich-Laut */
                else
                    p = (Ph){800,1800,3000,0,1};  /* ach-Laut */
            } else if(seg[0]=='P' && seg[1]=='F'){
                p = (Ph){2000,4000,6000,0,2};
            } else if(seg[0]=='Q' && seg[1]=='U'){
                p = (Ph){150,800,2200,0,2};
            } else if(seg[0]=='A' && seg[1]=='U'){
                /* Diphthong AU: mittlere Formanten zwischen A und U */
                Ph A = choose_vowel('A'); Ph U = choose_vowel('U');
                p.f1 = (A.f1 + U.f1) * 0.5;
                p.f2 = (A.f2 + U.f2) * 0.5;
                p.f3 = (A.f3 + U.f3) * 0.5;
                p.voiced=1; p.type=0;
            } else if(seg[0]=='E' && seg[1]=='I'){
                Ph E = choose_vowel('E'); Ph I = choose_vowel('I');
                p.f1=(E.f1+I.f1)/2;
                p.f2=(E.f2+I.f2)/2;
                p.f3=(E.f3+I.f3)/2;
                p.voiced=1; p.type=0;
            } else if(seg[0]=='I' && seg[1]=='E'){
                p = choose_vowel('I');
            } else if(seg[0]=='N' && seg[1]=='G'){
                p = (Ph){250,1200,2400,1,3};
            } else {
                p = map_ph[seg[0]-'A'];
            }
        } else {
            char up = seg[0];
            if(up=='A' || up=='E' || up=='I' || up=='O' || up=='U'){
                p = choose_vowel(up);
            } else {
                p = map_ph[up - 'A'];
            }
        }

        /* Special: SP/ST at word start -> sch-ähnlich + Konsonant */
        if(seg_chars==2 && (seg[0]=='S' && (seg[1]=='P' || seg[1]=='T')) && at_word_start(text,fsize,i)){
            Ph sch = (Ph){1500,3500,6500,0,1};
            synth_segment(pcm, sch, 1, text, fsize, i, seg_bytes);
            Ph cons = map_ph[seg[1]-'A'];
            synth_segment(pcm, cons, 0, text, fsize, i, seg_bytes);
            i += seg_bytes;
            continue;
        }

        /* Synthesize segment */
        synth_segment(pcm, p, is_diph, text, fsize, i, seg_bytes);
        i += seg_bytes;
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    return 0;
}

