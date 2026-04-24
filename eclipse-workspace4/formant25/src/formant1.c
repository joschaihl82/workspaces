/*
 * tts.c
 *
 * Vollständige, gepatchte Version mit ALSA-Ausgabe und "klar"/"natuerlich" Presets.
 * - Portabler EnsureBufferSize (keine malloc_usable_size)
 * - Presets für klarere oder natürlichere Sprache
 * - Postprocessing: smoothing + normalization, 16-bit/44100Hz ALSA playback
 *
 * Kompilieren:
 *   gcc -o tts tts.c -lasound -lm
 *
 * Ausführen:
 *   ./tts input.txt [klar|natuerlich]
 *
 * Hinweis:
 *   Viele Tabellen sind Platzhalter. Für echte SAM-Ausgabe ersetze die Tabellen
 *   (sampleTable, rules, tab36376, freq1data, ampl1data, sinus, rectangle, amplitudeRescale, ...)
 *   durch die originalen Daten aus deinem Projekt.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <alsa/asoundlib.h>

/* ---------------------------
   Platzhalter-Tabellen (ersetzen!)
   --------------------------- */

/* Diese Tabellen sind Platzhalter. Für echte SAM-Ausgabe
   musst du die Originaltabellen aus deinem Projekt einsetzen. */

unsigned char sampleTable[256 * 256]; /* real data required */
unsigned char tab48426[5] = {0x18, 0x1A, 0x17, 0x17, 0x17};
unsigned char tab36376[256];         /* classification table */
unsigned char tab37489[26];          /* rule low bytes */
unsigned char tab37515[26];          /* rule high bytes */
unsigned char rules[4096];           /* rule table 1 (placeholder) */
unsigned char rules2[4096];          /* rule table 2 (placeholder) */

unsigned char freq1data[256];
unsigned char freq2data[256];
unsigned char freq3data[256];
unsigned char ampl1data[256];
unsigned char ampl2data[256];
unsigned char ampl3data[256];
unsigned char sampledConsonantFlags[256];

unsigned char amplitudeRescale[256];

signed char sinus[256];
signed char rectangle[256];

/* ---------------------------
   Globals and buffers
   --------------------------- */

int debug = 0;

/* Output buffer for generated audio (8-bit unsigned samples) */
char *buffer = NULL;
int bufferpos = 0;

/* Track allocated capacity of buffer (portable replacement for malloc_usable_size) */
static int buffer_capacity = 0;

/* Working arrays (256 frames) */
unsigned char pitches[256];
unsigned char frequency1[256];
unsigned char frequency2[256];
unsigned char frequency3[256];
unsigned char amplitude1[256];
unsigned char amplitude2[256];
unsigned char amplitude3[256];
unsigned char sampledConsonantFlag[256];

/* Input/phoneme arrays */
unsigned char phonemeIndexOutput[60];
unsigned char stressOutput[60];
unsigned char phonemeLengthOutput[60];

/* Other globals used by functions (kept for compatibility with original logic) */
unsigned char A, X, Y;
unsigned char mem44, mem47, mem49, mem39, mem50, mem51, mem53, mem56;
unsigned char speed = 72;
unsigned char pitch = 120;
int singmode = 0;

/* timetable for output scheduling (from original) */
int timetable[5][5] = {
    {162, 167, 167, 127, 128},
    {226, 60, 60, 0, 0},
    {225, 60, 59, 0, 0},
    {200, 0, 0, 54, 55},
    {199, 0, 0, 54, 54}
};
static unsigned oldTimetableIndex = 0;

/* ---------------------------
   Prototypes
   --------------------------- */
int TextToPhonemes(unsigned char *input);
void Render(void);
void RenderSample(unsigned char *samplePosPtr);
void SetMouthThroat(unsigned char mouth, unsigned char throat);

/* ---------------------------
   Output helpers
   --------------------------- */

/* EnsureBufferSize: make sure 'buffer' has at least minBytes capacity.
   Portable: uses buffer_capacity to track allocation size. */
void EnsureBufferSize(int minBytes) {
    if (buffer == NULL) {
        /* allocate at least a reasonable initial size */
        buffer_capacity = (minBytes > 16384) ? minBytes : 16384;
        buffer = (char *)malloc(buffer_capacity);
        if (!buffer) {
            fprintf(stderr, "Out of memory allocating audio buffer\n");
            exit(1);
        }
        memset(buffer, 128, buffer_capacity); /* neutral audio value */
        bufferpos = 0;
        return;
    }

    if (buffer_capacity < minBytes) {
        /* grow buffer to at least minBytes, doubling strategy */
        int newCapacity = buffer_capacity ? buffer_capacity : 16384;
        while (newCapacity < minBytes) newCapacity *= 2;
        char *newBuf = (char *)realloc(buffer, newCapacity);
        if (!newBuf) {
            fprintf(stderr, "Out of memory resizing audio buffer\n");
            exit(1);
        }
        /* fill newly allocated area with neutral audio value */
        if (newCapacity > buffer_capacity) {
            memset(newBuf + buffer_capacity, 128, newCapacity - buffer_capacity);
        }
        buffer = newBuf;
        buffer_capacity = newCapacity;
    }
}

/* Output 5 bytes (as in original) */
void Output8BitAry(int index, unsigned char ary[5]) {
    int k;
    bufferpos += timetable[oldTimetableIndex][index];
    oldTimetableIndex = index;
    EnsureBufferSize(bufferpos / 50 + 10);
    for (k = 0; k < 5; ++k) {
        buffer[bufferpos / 50 + k] = (char)ary[k];
    }
}
void Output8Bit(int index, unsigned char value) {
    unsigned char ary[5] = { value, value, value, value, value };
    Output8BitAry(index, ary);
}

/* ---------------------------
   Rule access helper
   --------------------------- */
unsigned char GetRuleByte(unsigned short mem62, unsigned char Y) {
    unsigned int address = mem62;
    if (mem62 >= 37541) {
        address -= 37541;
        return rules2[address + Y];
    }
    address -= 32000;
    return rules[address + Y];
}

/* ---------------------------
   trans: simple transform used by SetMouthThroat
   (kept simple: multiply and clamp)
   --------------------------- */
unsigned char trans(unsigned char a, unsigned char b) {
    int v = (int)a * (int)b / 128;
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (unsigned char)v;
}

/* ---------------------------
   RenderSample: rendert ein Sample (voiced/unvoiced)
   - mem66 pointer replaced durch samplePosPtr
   - entfernt unbenutzte temporäre Variablen
   --------------------------- */
void RenderSample(unsigned char *samplePosPtr) {
    /* current phoneme's index stored in Y (mem49 in original) */
    mem49 = Y;

    /* mask low three bits and subtract 1 get value to convert 0 bits on unvoiced samples. */
    A = mem39 & 7;
    X = A ? (A - 1) : 0;
    mem56 = X;

    /* get value from the table tab48426 */
    mem53 = tab48426[X];
    mem47 = X; /* sample table index */

    /* voiced sample? upper 5 bits zero => voiced */
    A = mem39 & 248;
    if (A == 0) {
        /* voiced phoneme */
        Y = mem49;
        A = pitches[mem49] >> 4;
        /* voiced handling */
        unsigned char phase1 = (unsigned char)(A ^ 255);
        unsigned char y = *samplePosPtr;
        do {
            mem56 = 8;
            unsigned char byte = sampleTable[mem47 * 256 + y];
            do {
                if (byte & 0x80) {
                    Output8Bit(3, (26 & 0x0f) * 16);
                } else {
                    Output8Bit(4, (6 & 0x0f) * 16);
                }
                byte <<= 1;
                mem56--;
            } while (mem56 != 0);
            y++;
            phase1++;
        } while (phase1 != 0);
        A = 1;
        mem44 = 1;
        *samplePosPtr = y;
        Y = mem49;
        return;
    }

    /* unvoiced sample */
    unsigned char y = (unsigned char)(A ^ 255);
    do {
        mem56 = 8;
        unsigned char byte = sampleTable[mem47 * 256 + y];
        do {
            if ((byte & 0x80) == 0) {
                X = mem53;
                Output8Bit(1, (X & 0x0f) * 16);
            } else {
                Output8Bit(2, 5 * 16);
            }
            byte <<= 1;
            mem56--;
        } while (mem56 != 0);
        y++;
    } while (y != 0);

    mem44 = 1;
    Y = mem49;
    return;
}

/* ---------------------------
   SetMouthThroat: passt Formanten an
   --------------------------- */
void SetMouthThroat(unsigned char mouth, unsigned char throat) {
    unsigned char mouthFormants5_29[30] = {
        0,0,0,0,0,10,14,19,24,27,23,21,16,20,14,18,14,18,18,16,13,15,11,18,14,11,9,6,6,6
    };
    unsigned char throatFormants5_29[30] = {
        255,255,255,255,255,84,73,67,63,40,44,31,37,45,73,49,36,30,51,37,29,69,24,50,30,24,83,46,54,86
    };
    unsigned char mouthFormants48_53[6] = {19,27,21,27,18,13};
    unsigned char throatFormants48_53[6] = {72,39,31,43,30,34};

    unsigned char pos = 5;
    while (pos != 30) {
        unsigned char initialFrequency = mouthFormants5_29[pos];
        unsigned char newFrequency = 0;
        if (initialFrequency != 0) newFrequency = trans(mouth, initialFrequency);
        freq1data[pos] = newFrequency;

        initialFrequency = throatFormants5_29[pos];
        if (initialFrequency != 0) newFrequency = trans(throat, initialFrequency);
        freq2data[pos] = newFrequency;
        pos++;
    }

    pos = 48;
    unsigned char i = 0;
    while (i < 6) {
        freq1data[pos] = trans(mouth, mouthFormants48_53[i]);
        freq2data[pos] = trans(throat, throatFormants48_53[i]);
        pos++; i++;
    }
}

/* ---------------------------
   TextToPhonemes: einfache, lesbare Implementierung
   - stark vereinfacht gegenüber Original, aber kompatible Struktur
   - input wird in phonemeIndexOutput[] geschrieben (demo)
   --------------------------- */

static unsigned char inputCopy[256];

int TextToPhonemes(unsigned char *input) {
    /* sichere Kopie und Normalisierung */
    inputCopy[0] = ' ';
    for (int i = 0; i < 254; ++i) {
        unsigned char ch = input[i];
        if (ch == 0) { inputCopy[i+1] = 0; break; }
        unsigned char c = ch & 127;
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        inputCopy[i+1] = c;
    }
    inputCopy[255] = 27;

    /* Sehr einfache demo-Umsetzung: jedes Zeichen -> ein "phoneme index" */
    int out = 0;
    for (int i = 1; i < 256 && inputCopy[i] != 0 && out < 59; ++i) {
        unsigned char ch = inputCopy[i];
        if (ch == ' ') {
            phonemeIndexOutput[out] = 1; /* treat as pause */
            phonemeLengthOutput[out] = 4;
            stressOutput[out] = 0;
            out++;
        } else {
            unsigned char idx = (ch % 50) + 5;
            phonemeIndexOutput[out] = idx;
            phonemeLengthOutput[out] = 6;
            stressOutput[out] = 2;
            out++;
        }
    }
    phonemeIndexOutput[out] = 255; /* terminator */
    return 1;
}

/* ---------------------------
   Debug print helper
   --------------------------- */
void PrintOutput(unsigned char *scf, unsigned char *f1, unsigned char *f2, unsigned char *f3,
                 unsigned char *a1, unsigned char *a2, unsigned char *a3, unsigned char *p) {
    if (!debug) return;
    fprintf(stderr, "Debug PrintOutput: first frames:\n");
    for (int i = 0; i < 8; ++i) {
        fprintf(stderr, "frame %d: p=%u f1=%u f2=%u f3=%u a1=%u a2=%u a3=%u scf=%u\n",
                i, p[i], f1[i], f2[i], f3[i], a1[i], a2[i], a3[i], scf[i]);
    }
}

/* ---------------------------
   Render: komplette Synthese-Schleife (vereinfachte, aber vollständige Version)
   --------------------------- */
void Render(void) {
    unsigned char outPos = 0;
    unsigned char readPos = 0;
    unsigned char speedCounter = 72;
    unsigned char samplePos = 0;
    int i;

    if (phonemeIndexOutput[0] == 255) return;

    /* 1) Expand phonemes into frames */
    outPos = 0;
    readPos = 0;
    while (phonemeIndexOutput[readPos] != 255 && outPos < 256) {
        unsigned char ph = phonemeIndexOutput[readPos];
        unsigned char len = phonemeLengthOutput[readPos];
        unsigned char stress = stressOutput[readPos];
        unsigned char pitchOffset = (stress < 10) ? stress : 0;
        for (int k = 0; k < len && outPos < 256; ++k) {
            frequency1[outPos] = freq1data[ph];
            frequency2[outPos] = freq2data[ph];
            frequency3[outPos] = freq3data[ph];
            amplitude1[outPos] = ampl1data[ph];
            amplitude2[outPos] = ampl2data[ph];
            amplitude3[outPos] = ampl3data[ph];
            sampledConsonantFlag[outPos] = sampledConsonantFlags[ph];
            pitches[outPos] = pitch + pitchOffset;
            outPos++;
        }
        readPos++;
    }

    /* 2) Simple interpolation between frames (linear) */
    for (i = 1; i < outPos; ++i) {
        frequency1[i] = (frequency1[i-1] + frequency1[i]) / 2;
        frequency2[i] = (frequency2[i-1] + frequency2[i]) / 2;
        frequency3[i] = (frequency3[i-1] + frequency3[i]) / 2;
        amplitude1[i] = (amplitude1[i-1] + amplitude1[i]) / 2;
        amplitude2[i] = (amplitude2[i-1] + amplitude2[i]) / 2;
        amplitude3[i] = (amplitude3[i-1] + amplitude3[i]) / 2;
        pitches[i] = (pitches[i-1] + pitches[i]) / 2;
    }

    /* 3) Adjust pitch contour (unless singmode) */
    if (!singmode) {
        for (i = 0; i < 256; ++i) {
            pitches[i] -= (frequency1[i] >> 1);
        }
    }

    /* 4) Rescale amplitudes (use amplitudeRescale table) */
    for (i = 255; i >= 0; --i) {
        amplitude1[i] = amplitudeRescale[amplitude1[i]];
        amplitude2[i] = amplitudeRescale[amplitude2[i]];
        amplitude3[i] = amplitudeRescale[amplitude3[i]];
    }

    if (debug) PrintOutput(sampledConsonantFlag, frequency1, frequency2, frequency3,
                          amplitude1, amplitude2, amplitude3, pitches);

    /* 5) Synthesize frames into buffer */
    EnsureBufferSize(65536);
    bufferpos = 0;
    unsigned char phase1 = 0, phase2 = 0, phase3 = 0;
    int frameIndex = 0;
    int remainingFrames = outPos;
    int glottalCount = (pitches[0] == 0) ? 1 : pitches[0];

    while (remainingFrames > 0) {
        unsigned char scf = sampledConsonantFlag[frameIndex];
        mem39 = scf;

        if ((scf & 248) != 0) {
            /* sampled consonant */
            mem47 = scf & 7; /* sample index placeholder */
            Y = frameIndex;
            RenderSample(&samplePos);
            frameIndex += 2;
            remainingFrames -= 2;
            if (remainingFrames <= 0) break;
            continue;
        } else {
            /* generate 5 output bytes per glottal tick */
            unsigned char ary[5];
            unsigned int p1 = phase1 * 256;
            unsigned int p2 = phase2 * 256;
            unsigned int p3 = phase3 * 256;
            for (int k = 0; k < 5; ++k) {
                signed char s1 = sinus[0xff & (p1 >> 8)];
                signed char s2 = sinus[0xff & (p2 >> 8)];
                signed char r3 = rectangle[0xff & (p3 >> 8)];
                int sin1 = s1 * ((unsigned char)amplitude1[frameIndex] & 0x0f);
                int sin2 = s2 * ((unsigned char)amplitude2[frameIndex] & 0x0f);
                int rect = r3 * ((unsigned char)amplitude3[frameIndex] & 0x0f);
                int mux = sin1 + sin2 + rect;
                mux /= 32;
                mux += 128;
                if (mux < 0) mux = 0;
                if (mux > 255) mux = 255;
                ary[k] = (unsigned char)mux;
                p1 += frequency1[frameIndex] * 256 / 4;
                p2 += frequency2[frameIndex] * 256 / 4;
                p3 += frequency3[frameIndex] * 256 / 4;
            }
            Output8BitAry(0, ary);
            speedCounter--;
            if (speedCounter == 0) {
                frameIndex++;
                remainingFrames--;
                speedCounter = speed;
            }
            /* decrement glottal counters */
            glottalCount--;
            if (glottalCount == 0) {
                glottalCount = (pitches[frameIndex] == 0) ? 1 : pitches[frameIndex];
                phase1 = phase2 = phase3 = 0;
            } else {
                phase1 += frequency1[frameIndex];
                phase2 += frequency2[frameIndex];
                phase3 += frequency3[frameIndex];
            }
        }
    }
}

/* ------------------------------------------------------------------
   PostProcessAndConvert + play_alsa_16bit_mono_44100
   These functions implement smoothing + normalization and playback
   at 16-bit/44100Hz. They are added to improve clarity.
   ------------------------------------------------------------------ */

/* Postprocessing: smoothing (simple 3-tap low-pass) + normalize to 16-bit signed */
static short *PostProcessAndConvert(const unsigned char *in8, int inBytes, int *outSamples) {
    if (!in8 || inBytes <= 0) return NULL;
    float *tmp = (float *)malloc(sizeof(float) * inBytes);
    if (!tmp) return NULL;

    /* center and convert */
    for (int i = 0; i < inBytes; ++i) tmp[i] = ((int)in8[i] - 128) / 128.0f;

    /* simple 3-sample smoothing low-pass to reduce high-frequency noise */
    for (int i = 1; i < inBytes - 1; ++i) {
        tmp[i] = (tmp[i-1] * 0.25f) + (tmp[i] * 0.5f) + (tmp[i+1] * 0.25f);
    }

    /* find peak for normalization */
    float peak = 1e-6f;
    for (int i = 0; i < inBytes; ++i) {
        float a = fabsf(tmp[i]);
        if (a > peak) peak = a;
    }

    /* convert to 16-bit signed, normalize to -0.9..0.9 to avoid clipping */
    float gain = (peak > 0.0f) ? (0.9f / peak) : 1.0f;
    short *out16 = (short *)malloc(sizeof(short) * inBytes);
    if (!out16) { free(tmp); return NULL; }

    for (int i = 0; i < inBytes; ++i) {
        float v = tmp[i] * gain;
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        out16[i] = (short)(v * 32767.0f);
    }

    free(tmp);
    *outSamples = inBytes;
    return out16;
}

/* ALSA playback: expects 16-bit signed mono at 44100 Hz */
static int play_alsa_16bit_mono_44100(const char *device, const unsigned char *buf8, int bytes8) {
    if (!buf8 || bytes8 <= 0) return -1;

    int outSamples = 0;
    short *pcm16 = PostProcessAndConvert(buf8, bytes8, &outSamples);
    if (!pcm16) return -1;

    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *params = NULL;
    int rc;
    unsigned int sample_rate = 44100;
    snd_pcm_uframes_t frames = 1024;

    rc = snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) { free(pcm16); return -1; }

    snd_pcm_hw_params_malloc(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    rc = snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    if (rc < 0) goto alsa_err;
    rc = snd_pcm_hw_params_set_channels(pcm, params, 1);
    if (rc < 0) goto alsa_err;
    rc = snd_pcm_hw_params_set_rate_near(pcm, params, &sample_rate, 0);
    if (rc < 0) goto alsa_err;
    rc = snd_pcm_hw_params_set_period_size_near(pcm, params, &frames, 0);
    if (rc < 0) goto alsa_err;

    rc = snd_pcm_hw_params(pcm, params);
    if (rc < 0) goto alsa_err;

    snd_pcm_hw_params_free(params);
    snd_pcm_prepare(pcm);

    int offset = 0;
    while (offset < outSamples) {
        int to_write = outSamples - offset;
        if (to_write > (int)frames) to_write = (int)frames;
        rc = snd_pcm_writei(pcm, pcm16 + offset, to_write);
        if (rc == -EPIPE) {
            snd_pcm_prepare(pcm);
            continue;
        } else if (rc < 0) {
            break;
        } else {
            offset += rc;
        }
    }

    snd_pcm_drain(pcm);
    snd_pcm_close(pcm);
    free(pcm16);
    return 0;

alsa_err:
    snd_pcm_hw_params_free(params);
    if (pcm) snd_pcm_close(pcm);
    free(pcm16);
    return -1;
}

/* ---------------------------
   File reading helper
   --------------------------- */
static unsigned char *read_text_file(const char *filename, size_t *out_len) {
    FILE *f = fopen(filename, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    unsigned char *data = (unsigned char *)malloc((size_t)sz + 2);
    if (!data) { fclose(f); return NULL; }
    size_t r = fread(data, 1, (size_t)sz, f);
    fclose(f);
    data[r] = 0;
    data[r+1] = 0;
    if (out_len) *out_len = r;
    return data;
}

/* ---------------------------
   main: argv[1] = input.txt, argv[2] optional preset ("klar" or "natuerlich")
   --------------------------- */
int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s input.txt [klar|natuerlich]\n", argv[0]);
        return 1;
    }

    /* Initialize placeholder tables with simple values so demo runs.
       Replace these initializations with your real tables. */
    for (int i = 0; i < 256; ++i) {
        sinus[i] = (signed char)(127 * sin(2.0 * M_PI * i / 256.0));
        rectangle[i] = (i < 128) ? 127 : -128;
        tab36376[i] = 0;
        sampleTable[i] = 0;
    }
    for (int i = 0; i < 256; ++i) {
        freq1data[i] = (unsigned char)(50 + (i & 31));
        freq2data[i] = (unsigned char)(100 + (i & 31));
        freq3data[i] = (unsigned char)(150 + (i & 31));
        ampl1data[i] = (unsigned char)(i & 15);
        ampl2data[i] = (unsigned char)(i & 15);
        ampl3data[i] = (unsigned char)(i & 15);
        sampledConsonantFlags[i] = 0;
    }

    /* Default amplitudeRescale: neutral mapping (will be adjusted by presets) */
    for (int i = 0; i < 256; ++i) amplitudeRescale[i] = (unsigned char)i;

    /* Preset selection: argv[2] may be "klar" or "natuerlich" (or "natural") */
    const char *preset = (argc >= 3) ? argv[2] : "klar";
    if (strcmp(preset, "natuerlich") == 0 || strcmp(preset, "natural") == 0) {
        /* natural preset */
        /* moderate amplitude boost, natural pitch and tempo */
        speed = 78;    /* slightly slower than default */
        pitch = 125;   /* moderate pitch */
        for (int i = 0; i < 256; ++i) {
            /* gentle curve: emphasize mid amplitudes */
            int v = i;
            int scaled = (int)(v * 1.6f);
            if (scaled > 255) scaled = 255;
            amplitudeRescale[i] = (unsigned char)scaled;
        }
    } else {
        /* "klar" preset (default) - clearer, more intelligible speech */
        speed = 92;    /* slower glottal ticks -> clearer articulation */
        pitch = 135;   /* slightly higher pitch for clarity */
        for (int i = 0; i < 256; ++i) {
            /* stronger boost for lower amplitudes to make formants stand out */
            int v = i;
            int scaled;
            if (v < 64) scaled = v * 4;        /* strong boost for quiet bins */
            else if (v < 128) scaled = 64 + (v - 64) * 2;
            else scaled = 192 + (v - 128);
            if (scaled > 255) scaled = 255;
            amplitudeRescale[i] = (unsigned char)scaled;
        }
    }

    size_t in_len;
    unsigned char *text = read_text_file(argv[1], &in_len);
    if (!text) {
        fprintf(stderr, "Fehler beim Lesen der Datei: %s\n", argv[1]);
        return 2;
    }

    /* Text -> Phoneme */
    if (!TextToPhonemes(text)) {
        fprintf(stderr, "TextToPhonemes fehlgeschlagen\n");
        free(text);
        return 3;
    }

    /* Render erzeugt globalen 'buffer' und setzt 'bufferpos' */
    Render();

    /* Bestimme Ausgabelänge (Originalcode nutzte bufferpos/50 indexing) */
    int out_bytes = (bufferpos / 50) + 10;
    if (!buffer || out_bytes <= 0) {
        fprintf(stderr, "Kein Audio erzeugt (bufferpos=%d)\n", bufferpos);
        free(text);
        return 4;
    }

    /* ALSA abspielen: wir verwenden Postprocessing + 16-bit/44100Hz playback */
    const char *alsa_device = "default";
    if (play_alsa_16bit_mono_44100(alsa_device, (unsigned char *)buffer, out_bytes) != 0) {
        fprintf(stderr, "Fehler beim Abspielen über ALSA\n");
        free(text);
        return 5;
    }

    free(text);
    if (buffer) free(buffer);
    return 0;
}
