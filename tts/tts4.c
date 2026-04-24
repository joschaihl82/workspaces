/* synth_alsa_fast_vowels.c
   TTS mit Deutsch/Englisch Umschaltung + deutscher Satzmelodie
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
#define SPEED_FACTOR 2.0
#define PI 3.141592653589793

/* Zeiten */
#define DUR_LETTER_BASE 0.30
#define DUR_VOWEL_MULT 1.10
#define DUR_DIPH_MULT 1.20
#define INTER_LETTER_GAP 0.035
#define INTER_WORD_GAP 0.18
#define PAUSE_COMMA 0.28
#define PAUSE_SEMICOLON 0.40
#define PAUSE_PERIOD 0.60
#define PAUSE_EXCL_QUEST 0.70

/* Tuning */
double GLOTTAL_BANDLIMIT = 0.6;
double PRE_EMPH = 0.97;
double TARGET_RMS = 0.08;
double PITCH_BASE = 110.0;
double PITCH_VARIANCE = 8.0;

/* deutsche Pitch-Kontur */
double DE_PITCH_SENTENCE_FALL = -18.0;
double DE_PITCH_QUESTION_RISE = 22.0;
double DE_PITCH_COMMA_RISE = 6.0;
double DE_PITCH_EXCL_BOOST = 10.0;

typedef enum { LANG_EN, LANG_DE } Language;
Language g_lang = LANG_EN;
char g_last_punct = 0;

/* phoneme */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
typedef struct { double f,bw,r,theta,s1,s2; } BQ;

/* ===== Resonator ===== */
void bq_init(BQ *b,double freq,double bw){
    b->f=freq; b->bw=bw;
    b->r=exp(-PI*bw/SR);
    b->theta=2*PI*freq/SR;
    b->s1=b->s2=0;
}
double bq_process(BQ *b,double in){
    double a1=-2*b->r*cos(b->theta);
    double a2=b->r*b->r;
    double out=in-a1*b->s1-a2*b->s2;
    b->s2=b->s1; b->s1=out;
    return out*(1-b->r);
}

/* ===== Vokale ===== */
Ph vowel_A[3]={{700,1200,2600,1,0},{750,1300,2700,1,0},{680,1150,2500,1,0}};
Ph vowel_E[3]={{500,1700,2500,1,0},{450,1600,2400,1,0},{520,1800,2600,1,0}};
Ph vowel_I[3]={{300,2200,3000,1,0},{280,2100,2900,1,0},{320,2300,3100,1,0}};
Ph vowel_O[3]={{400,800,2600,1,0},{420,900,2700,1,0},{380,750,2500,1,0}};
Ph vowel_U[3]={{350,600,2700,1,0},{330,580,2600,1,0},{370,650,2800,1,0}};
Ph vowel_AE[3]={{650,1700,2600,1,0},{620,1650,2500,1,0},{680,1750,2700,1,0}};
Ph vowel_OE[3]={{450,1100,2600,1,0},{430,1050,2500,1,0},{480,1150,2700,1,0}};
Ph vowel_UE[3]={{320,1500,2500,1,0},{300,1450,2400,1,0},{340,1550,2600,1,0}};

Ph choose_vowel(char v){
    int r=rand()%3;
    switch(v){
        case 'A': return vowel_A[r];
        case 'E': return vowel_E[r];
        case 'I': return vowel_I[r];
        case 'O': return vowel_O[r];
        case 'U': return vowel_U[r];
        case 'Ä': return vowel_AE[r];
        case 'Ö': return vowel_OE[r];
        case 'Ü': return vowel_UE[r];
    }
    return vowel_E[0];
}

/* ===== Glottis & Noise ===== */
double glottal(double *p,double f0){
    *p+=f0/SR; if(*p>=1)*p-=1;
    static double s=0;
    double saw=2*(*p)-1;
    s=0.6*s+0.4*saw;
    return s*0.9;
}
double noise(int t){
    double n=((double)rand()/RAND_MAX)*2-1;
    return n*(t?0.6:0.4);
}

/* ===== Digraph ===== */
int dig(const char*s,int i,const char*d){
    for(int k=0;d[k];k++)
        if(toupper(s[i+k])!=d[k]) return 0;
    return 1;
}

/* ===== ALSA ===== */
int setup_alsa(snd_pcm_t **h){
    snd_pcm_open(h,"default",SND_PCM_STREAM_PLAYBACK,0);
    snd_pcm_hw_params_t*p; snd_pcm_hw_params_alloca(&p);
    snd_pcm_hw_params_any(*h,p);
    snd_pcm_hw_params_set_format(*h,p,SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(*h,p,1);
    unsigned r=SR;
    snd_pcm_hw_params_set_rate_near(*h,p,&r,0);
    snd_pcm_hw_params(*h,p);
    return 0;
}
void play(snd_pcm_t*h,int16_t*b,int n){
    while(n>0){
        int r=snd_pcm_writei(h,b,n);
        if(r<0){ snd_pcm_prepare(h); continue; }
        b+=r; n-=r;
    }
}

/* ===== MAIN ===== */
int main(int argc,char**argv){
    if(argc<2){ puts("usage: synth [-de|-en] file"); return 1; }
    int a=1;
    if(!strcmp(argv[a],"-de")){ g_lang=LANG_DE; a++; }
    if(!strcmp(argv[a],"-en")){ g_lang=LANG_EN; a++; }

    FILE*f=fopen(argv[a],"r");
    fseek(f,0,SEEK_END); long L=ftell(f); rewind(f);
    char*t=malloc(L+1); fread(t,1,L,f); t[L]=0; fclose(f);

    srand(time(NULL));
    snd_pcm_t*h; setup_alsa(&h);

    for(long i=0;i<L;){
        if(!isalpha((unsigned char)t[i])){
            g_last_punct=t[i];
            i++; continue;
        }

        char seg[4]={0}; int len=1;
        if(g_lang==LANG_DE && i+2<L && dig(t,i,"SCH")){ strcpy(seg,"SCH"); len=3; }
        else if(i+1<L){
            if(g_lang==LANG_DE){
                if(dig(t,i,"CH")){ strcpy(seg,"CH"); len=2; }
                else if(dig(t,i,"EI")){ strcpy(seg,"EI"); len=2; }
                else if(dig(t,i,"IE")){ strcpy(seg,"IE"); len=2; }
                else if(dig(t,i,"EU")){ strcpy(seg,"EU"); len=2; }
                else if(dig(t,i,"AU")){ strcpy(seg,"AU"); len=2; }
            }
        }
        if(len==1){ seg[0]=toupper(t[i]); }

        Ph p;
        if(!strcmp(seg,"SCH")) p=(Ph){1800,2600,3500,0,1};
        else if(!strcmp(seg,"CH")) p=(Ph){1200,2500,3800,0,1};
        else if(!strcmp(seg,"EI")) p=choose_vowel('A');
        else if(!strcmp(seg,"IE")) p=choose_vowel('I');
        else if(!strcmp(seg,"EU")) p=choose_vowel('O');
        else if(!strcmp(seg,"AU")) p=choose_vowel('A');
        else if(seg[0]=='ß') p=(Ph){4000,6000,8000,0,1};
        else if(strchr("AEIOUÄÖÜ",seg[0])) p=choose_vowel(seg[0]);
        else p=(Ph){500,1500,2500,1,0};

        double pitch=PITCH_BASE+(rand()/(double)RAND_MAX-0.5)*PITCH_VARIANCE;
        if(g_lang==LANG_DE){
            if(g_last_punct=='.') pitch+=DE_PITCH_SENTENCE_FALL;
            if(g_last_punct=='?') pitch+=DE_PITCH_QUESTION_RISE;
            if(g_last_punct=='!') pitch+=DE_PITCH_EXCL_BOOST;
            if(g_last_punct==',') pitch+=DE_PITCH_COMMA_RISE;
        }

        double pitch_end=pitch-10;
        int N=(int)((DUR_LETTER_BASE/SPEED_FACTOR)*SR);
        int16_t*out=calloc(N,sizeof(int16_t));
        BQ b1,b2,b3;
        bq_init(&b1,p.f1,80); bq_init(&b2,p.f2,120); bq_init(&b3,p.f3,180);

        double ph=0;
        for(int s=0;s<N;s++){
            double t0=(double)s/N;
            double f0=pitch*(1-t0)+pitch_end*t0;
            double src=p.voiced?glottal(&ph,f0):noise(p.type);
            double y=bq_process(&b1,src)+bq_process(&b2,src)+bq_process(&b3,src);
            out[s]=(int16_t)(y*12000);
        }
        play(h,out,N);
        free(out);
        i+=len;
        g_last_punct=0;
    }

    snd_pcm_drain(h);
    snd_pcm_close(h);
    free(t);
    return 0;
}

