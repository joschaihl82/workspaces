// Datei: tts_digraphs_male_alsa.c
// Kompilieren: gcc -O2 -o tts_digraphs_male_alsa tts_digraphs_male_alsa.c -lasound -lm

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <alsa/asoundlib.h>
#include <time.h>
#include <stdint.h>

#define SAMPLE_RATE 44100
#define CHANNELS 1
#define FORMAT SND_PCM_FORMAT_S16_LE

// Repräsentative männliche Grundfrequenz (F0) für die Synthese
#define MALE_F0 (115.0*2.5)

typedef struct { double b0,b1,b2,a1,a2,x1,x2,y1,y2; } Biquad;
static void biquad_init(Biquad *b){ b->x1=b->x2=b->y1=b->y2=0.0; }

static void biquad_design_bandpass(Biquad *b, double f0, double bw, double fs) {
    double w0 = 2.0*M_PI*f0/fs;
    double Q = f0 / bw;
    double alpha = sin(w0)/(2.0*Q);
    double cosw0 = cos(w0);
    double a0 = 1.0 + alpha;
    b->b0 = alpha / a0;
    b->b1 = 0.0;
    b->b2 = -alpha / a0;
    b->a1 = -2.0 * cosw0 / a0;
    b->a2 = (1.0 - alpha) / a0;
    b->x1=b->x2=b->y1=b->y2=0.0;
}

static void biquad_design_lowpass(Biquad *b, double fc, double fs) {
    double w0 = 2.0*M_PI*fc/fs;
    double cosw0 = cos(w0);
    double alpha = sin(w0)/(2.0*sqrt(2.0));
    double a0 = 1.0 + alpha;
    b->b0 = (1.0 - cosw0)/2.0 / a0;
    b->b1 = (1.0 - cosw0) / a0;
    b->b2 = b->b0;
    b->a1 = -2.0 * cosw0 / a0;
    b->a2 = (1.0 - alpha) / a0;
    b->x1=b->x2=b->y1=b->y2=0.0;
}

static double biquad_process(Biquad *b, double x) {
    double y = b->b0*x + b->b1*b->x1 + b->b2*b->x2 - b->a1*b->y1 - b->a2*b->y2;
    b->x2=b->x1; b->x1=x;
    b->y2=b->y1; b->y1=y;
    return y;
}

typedef struct { double f1,bw1,f2,bw2,f3,bw3; } FormantSet;
static FormantSet vowel_formants(char v) {
    switch (v) {
        case 'a': return (FormantSet){800,80,1150,90,2900,120};
        case 'e': return (FormantSet){400,60,2000,100,2600,120};
        case 'i': return (FormantSet){300,60,2200,100,3000,120};
        case 'o': return (FormantSet){500,70,900,80,2400,120};
        case 'u': return (FormantSet){350,60,600,70,2400,120};
        default:  return (FormantSet){500,80,1500,100,2500,120};
    }
}

static snd_pcm_t* alsa_init(const char *device) {
    snd_pcm_t *pcm; snd_pcm_hw_params_t *params; int err;
    if ((err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        fprintf(stderr,"snd_pcm_open: %s\n", snd_strerror(err)); return NULL;
    }
    snd_pcm_hw_params_malloc(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params, FORMAT);
    snd_pcm_hw_params_set_channels(pcm, params, CHANNELS);
    unsigned int rate = SAMPLE_RATE;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    snd_pcm_uframes_t frames = 1024;
    snd_pcm_hw_params_set_period_size_near(pcm, params, &frames, 0);
    if ((err = snd_pcm_hw_params(pcm, params)) < 0) {
        fprintf(stderr,"snd_pcm_hw_params: %s\n", snd_strerror(err));
        snd_pcm_hw_params_free(params); snd_pcm_close(pcm); return NULL;
    }
    snd_pcm_hw_params_free(params);
    snd_pcm_prepare(pcm);
    return pcm;
}

static double env_rel(double rel) {
    if (rel < 0) return 0.0;
    if (rel < 0.05) return rel/0.05;
    if (rel > 0.9) return (1.0 - rel)/0.1;
    return 1.0;
}
static double white_noise() { return ((double)rand()/RAND_MAX - 0.5) * 2.0; }

// synth_token verwendet jetzt MALE_F0 als Grundfrequenz
static void synth_token(const char *tok, double *outbuf, int samples, double fs, double *time_ptr) {
    Biquad f1,f2,f3,lp;
    biquad_init(&f1); biquad_init(&f2); biquad_init(&f3); biquad_init(&lp);
    double t0 = *time_ptr; double dt = 1.0/fs;
    double base_f0 = MALE_F0;

    // Vokale
    if (strlen(tok) == 1 && strchr("aeiou", tok[0])) {
        FormantSet F = vowel_formants(tok[0]);
        biquad_design_bandpass(&f1, F.f1, F.bw1, fs);
        biquad_design_bandpass(&f2, F.f2, F.bw2, fs);
        biquad_design_bandpass(&f3, F.f3, F.bw3, fs);
        for (int i=0;i<samples;i++) {
            double tt = t0 + i*dt;
            double phase = 2*M_PI*base_f0*tt;
            double source = 0.8*sin(phase) + 0.2*sin(2*phase)*0.3;
            double in = source + white_noise()*0.02;
            double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.7;
            y *= env_rel((double)i/samples);
            outbuf[i] = y;
        }
    }
    // "sch"
    else if (strcmp(tok,"sch")==0) {
        biquad_design_bandpass(&f1, 6000, 1200, fs);
        for (int i=0;i<samples;i++) {
            double n = white_noise() * 1.0;
            double y = biquad_process(&f1, n) * 0.8;
            outbuf[i] = y * env_rel((double)i/samples);
        }
    }
    // "ch"
    else if (strcmp(tok,"ch")==0) {
        biquad_design_bandpass(&f1, 2500, 1200, fs);
        for (int i=0;i<samples;i++) {
            double n = white_noise() * 0.9;
            double y = biquad_process(&f1, n) * 0.6;
            outbuf[i] = y * env_rel((double)i/samples);
        }
    }
    // "tsch"
    else if (strcmp(tok,"tsch")==0) {
        int burst = (int)(0.02*fs);
        for (int i=0;i<samples;i++) outbuf[i]=0.0;
        for (int i=0;i<burst && i<samples;i++) {
            double n = white_noise()*0.9;
            biquad_design_bandpass(&f1, 2500, 800, fs);
            double y = biquad_process(&f1, n) * (1.0 - (double)i/burst);
            outbuf[i] += y;
        }
        biquad_design_bandpass(&f1, 5000, 1200, fs);
        for (int i=burst;i<samples;i++) {
            double n = white_noise()*0.6;
            double y = biquad_process(&f1, n) * 0.5;
            outbuf[i] += y * env_rel((double)i/samples);
        }
    }
    // "ng"
    else if (strcmp(tok,"ng")==0) {
        biquad_design_bandpass(&f1, 250, 80, fs);
        biquad_design_bandpass(&f2, 1200, 120, fs);
        for (int i=0;i<samples;i++) {
            double n = white_noise() * 0.25;
            double y = (biquad_process(&f1,n) + 0.4*biquad_process(&f2,n)) * 0.6;
            outbuf[i] = y * env_rel((double)i/samples);
        }
    }
    // "ei" diphthong
    else if (strcmp(tok,"ei")==0) {
        FormantSet F1 = vowel_formants('e');
        FormantSet F2 = vowel_formants('i');
        for (int i=0;i<samples;i++) {
            double rel = (double)i/samples;
            double f1c = F1.f1*(1.0-rel) + F2.f1*rel;
            double f2c = F1.f2*(1.0-rel) + F2.f2*rel;
            double f3c = F1.f3*(1.0-rel) + F2.f3*rel;
            biquad_design_bandpass(&f1, f1c, 80, fs);
            biquad_design_bandpass(&f2, f2c, 100, fs);
            biquad_design_bandpass(&f3, f3c, 120, fs);
            double tt = t0 + i*dt;
            double src = 0.75*sin(2*M_PI*base_f0*tt);
            double in = src + white_noise()*0.02;
            double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.7;
            outbuf[i] = y * env_rel(rel);
        }
    }
    // "ie" long i
    else if (strcmp(tok,"ie")==0) {
        FormantSet F = vowel_formants('i');
        biquad_design_bandpass(&f1, F.f1, F.bw1, fs);
        biquad_design_bandpass(&f2, F.f2, F.bw2, fs);
        biquad_design_bandpass(&f3, F.f3, F.bw3, fs);
        for (int i=0;i<samples;i++) {
            double tt = t0 + i*dt;
            double src = 0.85*sin(2*M_PI*base_f0*tt);
            double in = src + white_noise()*0.02;
            double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.75;
            outbuf[i] = y * env_rel((double)i/samples);
        }
    }
    // "au" diphthong
    else if (strcmp(tok,"au")==0) {
        FormantSet F1 = vowel_formants('a');
        FormantSet F2 = vowel_formants('u');
        for (int i=0;i<samples;i++) {
            double rel = (double)i/samples;
            double f1c = F1.f1*(1.0-rel) + F2.f1*rel;
            double f2c = F1.f2*(1.0-rel) + F2.f2*rel;
            double f3c = F1.f3*(1.0-rel) + F2.f3*rel;
            biquad_design_bandpass(&f1, f1c, 100, fs);
            biquad_design_bandpass(&f2, f2c, 120, fs);
            biquad_design_bandpass(&f3, f3c, 150, fs);
            double tt = t0 + i*dt;
            double src = 0.8*sin(2*M_PI*base_f0*tt);
            double in = src + white_noise()*0.02;
            double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.7;
            outbuf[i] = y * env_rel(rel);
        }
    }
    // "pf"
    else if (strcmp(tok,"pf")==0) {
        int burst = (int)(0.02*fs);
        for (int i=0;i<samples;i++) outbuf[i]=0.0;
        for (int i=0;i<burst && i<samples;i++) {
            double n = white_noise()*0.9;
            biquad_design_bandpass(&f1, 2000, 900, fs);
            double y = biquad_process(&f1, n) * (1.0 - (double)i/burst);
            outbuf[i] += y;
        }
        biquad_design_bandpass(&f1, 4000, 1200, fs);
        for (int i=burst;i<samples;i++) {
            double n = white_noise()*0.6;
            outbuf[i] += biquad_process(&f1,n) * 0.5 * env_rel((double)i/samples);
        }
    }
    // "qu"
    else if (strcmp(tok,"qu")==0) {
        int closure = (int)(0.02 * fs);
        int burst_len = (int)(0.02 * fs);
        for (int i=0;i<samples;i++) outbuf[i]=0.0;
        int start = closure;
        biquad_design_bandpass(&f1, 2500, 800, fs);
        for (int i=0;i<burst_len && (start+i)<samples;i++) {
            double n = white_noise() * 0.8;
            double y = biquad_process(&f1, n) * 0.8 * env_rel((double)i/burst_len);
            outbuf[start+i] += y;
        }
    }
    // fallback single consonants and others
    else {
        char c = tok[0];
        if (strchr("ptk", c)) {
            int closure = (int)(0.03 * fs);
            int burst_len = (int)(0.02 * fs);
            for (int i=0;i<samples;i++) outbuf[i]=0.0;
            int start = closure;
            biquad_design_bandpass(&f1, 2500, 800, fs);
            for (int i=0;i<burst_len && (start+i)<samples;i++) {
                double n = white_noise() * 0.8;
                double y = biquad_process(&f1, n) * 0.8 * env_rel((double)i/burst_len);
                outbuf[start+i] += y;
            }
        } else if (strchr("bdg", c)) {
            biquad_design_bandpass(&f1, 800, 120, fs);
            biquad_design_bandpass(&f2, 1200, 150, fs);
            for (int i=0;i<samples;i++) {
                double tt = t0 + i*dt;
                double src = 0.6*sin(2*M_PI*(base_f0+10.0)*tt);
                double n = white_noise()*0.05;
                double y = (biquad_process(&f1, src+n) + biquad_process(&f2, src+n)) * 0.6;
                if (i < (int)(0.02*fs)) y += biquad_process(&f1, white_noise()*0.6) * (1.0 - (double)i/(0.02*fs));
                outbuf[i] = y * env_rel((double)i/samples);
            }
        } else if (strchr("sfxhz", c)) {
            double fc = 6000.0;
            if (c=='f') fc = 3000.0;
            if (c=='h') fc = 2000.0;
            biquad_design_bandpass(&f1, fc, fc*0.9, fs);
            for (int i=0;i<samples;i++) {
                double n = white_noise() * 1.0;
                double y = biquad_process(&f1, n) * 0.6;
                if (c=='z') {
                    double tt = t0 + i*dt;
                    y += 0.2 * sin(2*M_PI*base_f0*tt);
                }
                outbuf[i] = y * env_rel((double)i/samples);
            }
        } else if (strchr("mn", c)) {
            biquad_design_bandpass(&f1, 250, 80, fs);
            biquad_design_bandpass(&f2, 1200, 120, fs);
            biquad_design_lowpass(&lp, 1000, fs);
            for (int i=0;i<samples;i++) {
                double n = white_noise() * 0.2;
                double y = (biquad_process(&f1, n) + 0.5*biquad_process(&f2, n)) * 0.6;
                y = biquad_process(&lp, y);
                outbuf[i] = y * env_rel((double)i/samples);
            }
        } else if (strchr("lryw", c)) {
            double fA=400, fB=1200, fC=2600;
            if (c=='l') { fA=300; fB=1200; fC=2500; }
            if (c=='r') { fA=200; fB=800; fC=2400; }
            if (c=='w') { fA=300; fB=900; fC=2200; }
            if (c=='y') { fA=350; fB=2000; fC=3000; }
            biquad_design_bandpass(&f1, fA, 80, fs);
            biquad_design_bandpass(&f2, fB, 120, fs);
            biquad_design_bandpass(&f3, fC, 200, fs);
            for (int i=0;i<samples;i++) {
                double tt = t0 + i*dt;
                double src = 0.7*sin(2*M_PI*(base_f0+5.0)*tt);
                double in = src + white_noise()*0.02;
                double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.6;
                outbuf[i] = y * env_rel((double)i/samples);
            }
        } else if (c==' ') {
            for (int i=0;i<samples;i++) outbuf[i]=0.0;
        } else {
            FormantSet F = vowel_formants('e');
            biquad_design_bandpass(&f1, F.f1, F.bw1, fs);
            biquad_design_bandpass(&f2, F.f2, F.bw2, fs);
            biquad_design_bandpass(&f3, F.f3, F.bw3, fs);
            for (int i=0;i<samples;i++) {
                double tt = t0 + i*dt;
                double src = 0.6*sin(2*M_PI*base_f0*tt);
                double in = src + white_noise()*0.02;
                double y = (biquad_process(&f1,in)+biquad_process(&f2,in)+biquad_process(&f3,in))*0.6;
                outbuf[i] = y * env_rel((double)i/samples);
            }
        }
    }

    *time_ptr += (double)samples / fs;
}

static int write_frames(snd_pcm_t *pcm, int16_t *buf, int frames) {
    snd_pcm_sframes_t r = snd_pcm_writei(pcm, buf, frames);
    if (r < 0) r = snd_pcm_recover(pcm, r, 0);
    if (r < 0) { fprintf(stderr,"snd_pcm_writei failed: %s\n", snd_strerror(r)); return -1; }
    return (int)r;
}

int main(int argc, char **argv) {
    if (argc < 2) { printf("Usage: %s \"text\"\n", argv[0]); return 1; }
    srand((unsigned)time(NULL));
    const char *device = "default";
    snd_pcm_t *pcm = alsa_init(device);
    if (!pcm) return 2;

    char *text = strdup(argv[1]);
    for (size_t i=0;i<strlen(text);i++) text[i] = tolower((unsigned char)text[i]);

    int16_t *outbuf16 = malloc(sizeof(int16_t) * 2048);
    double *floatbuf = malloc(sizeof(double) * 2048);
    if (!outbuf16 || !floatbuf) { fprintf(stderr,"malloc failed\n"); return 3; }

    double t = 0.0; double fs = SAMPLE_RATE;
    size_t i = 0; size_t len = strlen(text);

    while (i < len) {
        const char *tok = NULL;
        if (i+4 <= len) {
            if (strncmp(&text[i],"tsch",3)==0) { tok = "tsch"; i += 3; }
            else if (strncmp(&text[i],"sch",3)==0) { tok = "sch"; i += 3; }
        }
        if (!tok && i+2 <= len) {
            if (strncmp(&text[i],"ch",2)==0) { tok = "ch"; i += 2; }
            else if (strncmp(&text[i],"ng",2)==0) { tok = "ng"; i += 2; }
            else if (strncmp(&text[i],"ei",2)==0) { tok = "ei"; i += 2; }
            else if (strncmp(&text[i],"ie",2)==0) { tok = "ie"; i += 2; }
            else if (strncmp(&text[i],"au",2)==0) { tok = "au"; i += 2; }
            else if (strncmp(&text[i],"eu",2)==0) { tok = "eu"; i += 2; }
            else if (strncmp(&text[i],"pf",2)==0) { tok = "pf"; i += 2; }
            else if (strncmp(&text[i],"qu",2)==0) { tok = "qu"; i += 2; }
            else if (strncmp(&text[i],"ts",2)==0) { tok = "ts"; i += 2; }
        }
        if (!tok) {
            char single[2] = { text[i], 0 };
            tok = single;
            i += 1;
        }

        double dur = 0.12;
        if (strlen(tok)==1 && strchr("aeiou", tok[0])) dur = 0.18;
        if (strcmp(tok,"sch")==0) dur = 0.14;
        if (strcmp(tok,"tsch")==0) dur = 0.14;
        if (strcmp(tok,"ei")==0 || strcmp(tok,"au")==0) dur = 0.20;
        if (strcmp(tok,"qu")==0 || strcmp(tok,"pf")==0) dur = 0.12;
        if (strcmp(tok," ")==0) dur = 0.06;

        int total = (int)(dur * fs);
        int pos = 0;
        while (pos < total) {
            int chunk = (total - pos) > 1024 ? 1024 : (total - pos);
            synth_token(tok, floatbuf, chunk, fs, &t);
            for (int j=0;j<chunk;j++) {
                double v = floatbuf[j];
                if (v > 1.0) v = 1.0;
                if (v < -1.0) v = -1.0;
                outbuf16[j] = (int16_t)(v * 30000.0);
            }
            if (write_frames(pcm, outbuf16, chunk) < 0) break;
            pos += chunk;
        }
        int gap_samples = (int)(0.01 * fs);
        memset(outbuf16, 0, sizeof(int16_t) * (gap_samples>1024?1024:gap_samples));
        int gpos = 0;
        while (gpos < gap_samples) {
            int gchunk = (gap_samples - gpos) > 1024 ? 1024 : (gap_samples - gpos);
            if (write_frames(pcm, outbuf16, gchunk) < 0) break;
            gpos += gchunk;
        }
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(text);
    free(outbuf16);
    free(floatbuf);
    return 0;
}
