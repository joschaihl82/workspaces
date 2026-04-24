/* synth_alsa_fast_vowels.c
   Deutsch/Englisch TTS mit deutlichen Mitlauten + Pitch-Kontur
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

/* Dauer */
#define DUR_LETTER_BASE 0.30
#define DUR_VOWEL_MULT 1.15
#define DUR_DIPH_MULT 1.25
#define INTER_LETTER_GAP 0.035
#define INTER_WORD_GAP 0.18

/* Pitch */
double PITCH_BASE = 110.0;
double PITCH_VARIANCE = 8.0;

/* deutsche Satzmelodie */
double DE_PITCH_FALL = -18.0;
double DE_PITCH_RISE = 22.0;
double DE_PITCH_COMMA = 6.0;
double DE_PITCH_EXCL = 10.0;

/* Lauttypen */
#define TYPE_VOWEL     0
#define TYPE_FRICATIVE 1
#define TYPE_PLOSIVE   2
#define TYPE_NASAL     3

typedef enum { LANG_EN, LANG_DE } Language;
Language g_lang = LANG_EN;
char g_last_punct = 0;

/* Phonem */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
typedef struct { double r,theta,s1,s2; } BQ;

/* ================= Filter ================= */
void bq_init(BQ *b,double freq,double bw){
    if(freq <= 0){ b->r=0; b->theta=0; return; }
    b->r = exp(-PI*bw/SR);
    b->theta = 2*PI*freq/SR;
    b->s1=b->s2=0;
}
double bq_process(BQ *b,double in){
    if(b->r==0) return 0;
    double a1=-2*b->r*cos(b->theta);
    double a2=b->r*b->r;
    double out=in-a1*b->s1-a2*b->s2;
    b->s2=b->s1; b->s1=out;
    return out*(1-b->r);
}

/* ================= Quellen ================= */
double glottal(double *p,double f0){
    *p += f0 / SR;
    if(*p >= 1) *p -= 1;
    static double s = 0;
    double saw = 2*(*p)-1;
    s = 0.6*s + 0.4*saw;
    return s * 0.9;
}
double noise(){
    return ((double)rand()/RAND_MAX)*2-1;
}

/* klare Mitlaute */
double make_source(Ph *p,double *ph,double f0,int s){
    if(p->type == TYPE_VOWEL)
        return glottal(ph,f0);

    if(p->type == TYPE_NASAL)
        return glottal(ph,f0)*0.7 + noise()*0.15;

    if(p->type == TYPE_FRICATIVE)
        return noise()*1.4;

    if(p->type == TYPE_PLOSIVE){
        int burst = (int)(0.012*SR/SPEED_FACTOR);
        if(s < burst){
            double e = 1.0 - (double)s/burst;
            return noise()*e*2.5;
        }
        return 0;
    }
    return 0;
}

/* ================= Vokale ================= */
Ph VA[3]={{700,1200,2600,1,TYPE_VOWEL},{750,1300,2700,1,TYPE_VOWEL},{680,1150,2500,1,TYPE_VOWEL}};
Ph VE[3]={{500,1700,2500,1,TYPE_VOWEL},{450,1600,2400,1,TYPE_VOWEL},{520,1800,2600,1,TYPE_VOWEL}};
Ph VI[3]={{300,2200,3000,1,TYPE_VOWEL},{280,2100,2900,1,TYPE_VOWEL},{320,2300,3100,1,TYPE_VOWEL}};
Ph VO[3]={{400,800,2600,1,TYPE_VOWEL},{420,900,2700,1,TYPE_VOWEL},{380,750,2500,1,TYPE_VOWEL}};
Ph VU[3]={{350,600,2700,1,TYPE_VOWEL},{330,580,2600,1,TYPE_VOWEL},{370,650,2800,1,TYPE_VOWEL}};

Ph choose_vowel(char c){
    int r = rand()%3;
    if(c=='A') return VA[r];
    if(c=='E') return VE[r];
    if(c=='I') return VI[r];
    if(c=='O') return VO[r];
    if(c=='U') return VU[r];
    return VE[0];
}

/* ================= ALSA ================= */
void play_buf(snd_pcm_t *h,int16_t *b,int n){
    while(n>0){
        int r=snd_pcm_writei(h,b,n);
        if(r<0){ snd_pcm_prepare(h); continue; }
        b+=r; n-=r;
    }
}

/* ================= MAIN ================= */
int main(int argc,char **argv){
    if(argc<2){ puts("usage: synth [-de|-en] text.txt"); return 1; }

    int a=1;
    if(!strcmp(argv[a],"-de")){ g_lang=LANG_DE; a++; }
    if(!strcmp(argv[a],"-en")){ g_lang=LANG_EN; a++; }

    FILE *f=fopen(argv[a],"r");
    fseek(f,0,SEEK_END); long L=ftell(f); rewind(f);
    char *t=malloc(L+1); fread(t,1,L,f); t[L]=0; fclose(f);

    srand(time(NULL));

    snd_pcm_t *h;
    snd_pcm_open(&h,"default",SND_PCM_STREAM_PLAYBACK,0);
    snd_pcm_hw_params_t *p; snd_pcm_hw_params_alloca(&p);
    snd_pcm_hw_params_any(h,p);
    snd_pcm_hw_params_set_format(h,p,SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(h,p,1);
    unsigned r=SR;
    snd_pcm_hw_params_set_rate_near(h,p,&r,0);
    snd_pcm_hw_params(h,p);

    for(long i=0;i<L;i++){
        if(!isalpha((unsigned char)t[i])){
            g_last_punct=t[i];
            continue;
        }

        Ph ph;
        char c=toupper(t[i]);
        if(strchr("AEIOU",c)) ph=choose_vowel(c);
        else if(c=='M'||c=='N') ph=(Ph){250,800,0,1,TYPE_NASAL};
        else if(strchr("STFHC",c)) ph=(Ph){3000,6000,8000,0,TYPE_FRICATIVE};
        else ph=(Ph){300,900,2500,0,TYPE_PLOSIVE};

        double pitch=PITCH_BASE+(rand()/(double)RAND_MAX-0.5)*PITCH_VARIANCE;
        if(g_lang==LANG_DE){
            if(g_last_punct=='.') pitch+=DE_PITCH_FALL;
            if(g_last_punct=='?') pitch+=DE_PITCH_RISE;
            if(g_last_punct=='!') pitch+=DE_PITCH_EXCL;
            if(g_last_punct==',') pitch+=DE_PITCH_COMMA;
        }

        int N=(int)((DUR_LETTER_BASE/SPEED_FACTOR)*SR);
        int16_t *out=calloc(N,sizeof(int16_t));
        BQ b1,b2,b3;
        bq_init(&b1,ph.f1,80);
        bq_init(&b2,ph.f2,120);
        bq_init(&b3,ph.f3,180);

        double phase=0;
        for(int s=0;s<N;s++){
            double t0=(double)s/N;
            double f0=pitch*(1-t0)+(pitch-8)*t0;
            double src=make_source(&ph,&phase,f0,s);
            double y=bq_process(&b1,src)+bq_process(&b2,src)+bq_process(&b3,src);
            double gain=(ph.type==TYPE_PLOSIVE?1.8:(ph.type==TYPE_FRICATIVE?1.5:1.0));
            out[s]=(int16_t)(y*gain*14000);
        }
        play_buf(h,out,N);
        free(out);
        g_last_punct=0;
    }

    snd_pcm_drain(h);
    snd_pcm_close(h);
    free(t);
    return 0;
}

