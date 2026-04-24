/*
 * synth.c
 * Reines C Programm: Text -> einfache phonem-basierte Synthese -> WAV
 *
 * Kompilieren: gcc -O2 -lm -o synth synth.c
 *
 * Hinweis: Ersetze die Beispiel-Arrays s_vocab und s_phonemes durch deine
 * vollständigen Arrays (ohne PROGMEM). Die Strukturtypen VOCAB und PHONEME
 * sind hier definiert; deine Daten müssen das gleiche Format haben.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

/* Audio parameters */
#define SAMPLE_RATE 22050
#define BITS_PER_SAMPLE 16
#define CHANNELS 1

/* Data structures (wie in deinem Header, aber ohne PROGMEM) */
typedef struct Vocab {
    const char *txt;
    const char *phoneme;
} VOCAB;

typedef struct Phoneme {
    const char *txt;
    const char *phoneme;
    uint8_t attenuate;
} PHONEME;

/* ---------------------------
   Beispiel-Daten (klein)
   Ersetze diese durch deine vollständigen Arrays (ohne PROGMEM).
   --------------------------- */
static const VOCAB s_vocab[] = {
    { "HELLO", "HH EH L OW" },
    { "WORLD", "W ER L D" },
    { "A", "AH" },
    { "I", "AY" },
    { "YOU", "Y UW" },
    { " ", " " }
};
static const size_t VOCAB_COUNT = sizeof(s_vocab) / sizeof(s_vocab[0]);

/* Phoneme table: maps phoneme token to internal symbol (we keep phoneme->text mapping) */
static const PHONEME s_phonemes[] = {
    { "AH", "AH", 0 }, { "EH", "EH", 0 }, { "IY", "IY", 0 }, { "AY", "AY", 0 },
    { "OW", "OW", 0 }, { "UW", "UW", 0 }, { "ER", "ER", 0 }, { "HH", "HH", 0 },
    { "L", "L", 0 }, { "D", "D", 0 }, { "W", "W", 0 }, { "Y", "Y", 0 },
    { "SIL", "SIL", 0 }, { " ", " ", 0 }
};
static const size_t PHONEME_COUNT = sizeof(s_phonemes) / sizeof(s_phonemes[0]);

/* Utility: write little-endian integers to file */
static void write_le_uint32(FILE *f, uint32_t v) {
    uint8_t b[4];
    b[0] = v & 0xFF;
    b[1] = (v >> 8) & 0xFF;
    b[2] = (v >> 16) & 0xFF;
    b[3] = (v >> 24) & 0xFF;
    fwrite(b, 1, 4, f);
}
static void write_le_uint16(FILE *f, uint16_t v) {
    uint8_t b[2];
    b[0] = v & 0xFF;
    b[1] = (v >> 8) & 0xFF;
    fwrite(b, 1, 2, f);
}

/* WAV header writer (placeholder sizes; will be patched) */
static void write_wav_header(FILE *f, uint32_t sample_count) {
    uint32_t byte_rate = SAMPLE_RATE * CHANNELS * (BITS_PER_SAMPLE / 8);
    uint16_t block_align = CHANNELS * (BITS_PER_SAMPLE / 8);
    uint32_t data_bytes = sample_count * CHANNELS * (BITS_PER_SAMPLE / 8);
    uint32_t chunk_size = 36 + data_bytes;

    fwrite("RIFF", 1, 4, f);
    write_le_uint32(f, chunk_size);
    fwrite("WAVE", 1, 4, f);

    /* fmt chunk */
    fwrite("fmt ", 1, 4, f);
    write_le_uint32(f, 16); /* subchunk1 size */
    write_le_uint16(f, 1);  /* PCM */
    write_le_uint16(f, CHANNELS);
    write_le_uint32(f, SAMPLE_RATE);
    write_le_uint32(f, byte_rate);
    write_le_uint16(f, block_align);
    write_le_uint16(f, BITS_PER_SAMPLE);

    /* data chunk */
    fwrite("data", 1, 4, f);
    write_le_uint32(f, data_bytes);
}

/* Simple envelope: linear attack-decay */
static void apply_envelope(float *buf, size_t len, float sr, float attack_s, float decay_s) {
    size_t attack_samples = (size_t)(attack_s * sr);
    size_t decay_samples = (size_t)(decay_s * sr);
    if (attack_samples + decay_samples > len) {
        /* scale down */
        attack_samples = (size_t)(0.2f * len);
        decay_samples = len - attack_samples;
    }
    size_t i;
    for (i = 0; i < attack_samples && i < len; ++i) {
        float a = (float)i / (float)attack_samples;
        buf[i] *= a;
    }
    for (i = 0; i < decay_samples && (attack_samples + i) < len; ++i) {
        float a = 1.0f - ((float)i / (float)decay_samples);
        buf[attack_samples + i] *= a;
    }
    for (i = attack_samples + decay_samples; i < len; ++i) {
        buf[i] = 0.0f;
    }
}

/* Generate a sine wave for vowel-like phonemes */
static void synth_vowel(float *out, size_t len, float sr, float freq, float amp) {
    size_t i;
    for (i = 0; i < len; ++i) {
        float t = (float)i / sr;
        out[i] = amp * sinf(2.0f * M_PI * freq * t);
    }
    /* apply short envelope */
    apply_envelope(out, len, sr, 0.01f, 0.05f);
}

/* Generate a short burst (plosive) */
static void synth_plosive(float *out, size_t len, float sr, float amp) {
    size_t i;
    /* short click: high-frequency damped noise */
    for (i = 0; i < len; ++i) {
        float n = ((float)rand() / RAND_MAX) * 2.0f - 1.0f;
        /* high-pass-ish by multiplying with decaying factor */
        float decay = expf(-5.0f * ((float)i / (float)len));
        out[i] = amp * n * decay;
    }
    apply_envelope(out, len, sr, 0.001f, 0.02f);
}

/* Generate fricative (s, sh, f, etc.) */
static void synth_fricative(float *out, size_t len, float sr, float amp, float center_freq) {
    size_t i;
    for (i = 0; i < len; ++i) {
        float n = ((float)rand() / RAND_MAX) * 2.0f - 1.0f;
        /* simple bandpass-ish by modulating with sin at center_freq */
        float t = (float)i / sr;
        out[i] = amp * n * 0.5f * (1.0f + sinf(2.0f * M_PI * center_freq * t));
    }
    apply_envelope(out, len, sr, 0.005f, 0.03f);
}

/* Map phoneme token to a synthesis action */
static void synthesize_phoneme_token(const char *token, float **outbuf, size_t *outlen) {
    /* default durations (seconds) */
    float dur = 0.12f; /* vowel default */
    float sr = SAMPLE_RATE;
    float *buf;
    size_t len;

    /* simple classification by token string */
    if (strcmp(token, "AH") == 0 || strcmp(token, "EH") == 0 || strcmp(token, "IY") == 0 ||
        strcmp(token, "AY") == 0 || strcmp(token, "OW") == 0 || strcmp(token, "UW") == 0 ||
        strcmp(token, "ER") == 0) {
        /* vowel: choose frequency by token */
        float freq = 220.0f;
        if (strcmp(token, "IY") == 0) freq = 330.0f;
        if (strcmp(token, "AY") == 0) freq = 260.0f;
        if (strcmp(token, "OW") == 0) freq = 200.0f;
        if (strcmp(token, "UW") == 0) freq = 180.0f;
        if (strcmp(token, "ER") == 0) freq = 150.0f;
        dur = 0.12f;
        len = (size_t)(dur * sr);
        buf = (float*)malloc(sizeof(float) * len);
        if (!buf) { *outbuf = NULL; *outlen = 0; return; }
        synth_vowel(buf, len, sr, freq, 0.6f);
    } else if (strcmp(token, "HH") == 0) {
        /* breathy: noise */
        dur = 0.06f;
        len = (size_t)(dur * sr);
        buf = (float*)malloc(sizeof(float) * len);
        synth_fricative(buf, len, sr, 0.3f, 800.0f);
    } else if (strcmp(token, "S") == 0 || strcmp(token, "SH") == 0 || strcmp(token, "F") == 0) {
        dur = 0.08f;
        len = (size_t)(dur * sr);
        buf = (float*)malloc(sizeof(float) * len);
        synth_fricative(buf, len, sr, 0.5f, (strcmp(token,"SH")==0)?3000.0f:5000.0f);
    } else if (strcmp(token, "D") == 0 || strcmp(token, "T") == 0 || strcmp(token, "K") == 0 || strcmp(token, "G") == 0) {
        dur = 0.04f;
        len = (size_t)(dur * sr);
        buf = (float*)malloc(sizeof(float) * len);
        synth_plosive(buf, len, sr, 0.7f);
    } else if (strcmp(token, "L") == 0 || strcmp(token, "R") == 0 || strcmp(token, "W") == 0 || strcmp(token, "Y") == 0) {
        /* approximant: short vowel-like */
        dur = 0.08f;
        len = (size_t)(dur * sr);
        buf = (float*)malloc(sizeof(float) * len);
        synth_vowel(buf, len, sr, 220.0f, 0.4f);
    } else if (strcmp(token, " ") == 0 || strcmp(token, "SIL") == 0) {
        dur = 0.06f;
        len = (size_t)(dur * sr);
        buf = (float*)calloc(len, sizeof(float));
    } else {
        /* unknown: short silence */
        dur = 0.05f;
        len = (size_t)(dur * sr);
        buf = (float*)calloc(len, sizeof(float));
    }

    *outbuf = buf;
    *outlen = len;
}

/* Tokenize input text into vocabulary tokens using longest-match greedy algorithm.
   Input text should be uppercase. */
static char *text_to_phoneme_sequence(const char *text) {
    size_t tlen = strlen(text);
    char *out = (char*)malloc(tlen * 8 + 1024); /* rough estimate */
    if (!out) return NULL;
    out[0] = '\0';

    size_t pos = 0;
    while (pos < tlen) {
        /* skip whitespace */
        if (isspace((unsigned char)text[pos])) {
            strcat(out, " ");
            pos++;
            continue;
        }
        /* find longest matching vocab entry starting at pos */
        size_t best_len = 0;
        const char *best_ph = NULL;
        size_t i;
        for (i = 0; i < VOCAB_COUNT; ++i) {
            const char *v = s_vocab[i].txt;
            size_t vlen = strlen(v);
            if (vlen == 0) continue;
            /* compare case-insensitive */
            if (pos + vlen <= tlen) {
                size_t k;
                int match = 1;
                for (k = 0; k < vlen; ++k) {
                    char a = toupper((unsigned char)text[pos + k]);
                    char b = toupper((unsigned char)v[k]);
                    if (a != b) { match = 0; break; }
                }
                if (match && vlen > best_len) {
                    best_len = vlen;
                    best_ph = s_vocab[i].phoneme;
                }
            }
        }
        if (best_len == 0) {
            /* no vocab match: consume one char and try to map letter to phoneme */
            char ch = toupper((unsigned char)text[pos]);
            /* simple letter-to-phoneme fallback */
            if (ch >= 'A' && ch <= 'Z') {
                char tmp[8];
                tmp[0] = ch;
                tmp[1] = '\0';
                /* append a space then letter as token (user can map letters in vocab) */
                strcat(out, " ");
                strncat(out, tmp, sizeof(tmp));
                strcat(out, " ");
            } else {
                /* punctuation -> short pause */
                strcat(out, " SIL ");
            }
            pos++;
        } else {
            /* append phoneme string */
            strcat(out, " ");
            strcat(out, best_ph);
            strcat(out, " ");
            pos += best_len;
        }
    }
    return out;
}

/* Split phoneme sequence into tokens (space separated) */
static char **split_tokens(const char *seq, size_t *count) {
    char *copy = strdup(seq);
    if (!copy) return NULL;
    size_t cap = 64;
    char **arr = (char**)malloc(sizeof(char*) * cap);
    size_t n = 0;
    char *p = strtok(copy, " \t\r\n");
    while (p) {
        if (n + 1 >= cap) {
            cap *= 2;
            arr = (char**)realloc(arr, sizeof(char*) * cap);
        }
        arr[n++] = strdup(p);
        p = strtok(NULL, " \t\r\n");
    }
    free(copy);
    *count = n;
    return arr;
}

/* Convert float buffer [-1..1] to 16-bit PCM and write to file */
static void write_pcm16(FILE *f, const float *buf, size_t len) {
    size_t i;
    for (i = 0; i < len; ++i) {
        float v = buf[i];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        int16_t s = (int16_t) (v * 32767.0f);
        write_le_uint16(f, (uint16_t)s);
    }
}

/* Main synthesis pipeline */
int main(int argc, char **argv) {
    srand((unsigned int)time(NULL));

    const char *text = NULL;
    const char *outname = "out.wav";
    if (argc >= 2) {
        text = argv[1];
        if (argc >= 3) outname = argv[2];
    } else {
        /* read a line from stdin */
        char buf[1024];
        if (!fgets(buf, sizeof(buf), stdin)) {
            fprintf(stderr, "No input text provided.\n");
            return 1;
        }
        /* strip newline */
        size_t L = strlen(buf);
        if (L && buf[L-1] == '\n') buf[L-1] = '\0';
        text = strdup(buf);
    }

    /* Uppercase the input for matching */
    char *upper = strdup(text);
    for (size_t i = 0; i < strlen(upper); ++i) upper[i] = toupper((unsigned char)upper[i]);

    /* Convert text to phoneme sequence */
    char *phoneme_seq = text_to_phoneme_sequence(upper);
    if (!phoneme_seq) {
        fprintf(stderr, "Failed to convert text to phonemes.\n");
        free(upper);
        return 1;
    }

    /* Split into tokens */
    size_t token_count = 0;
    char **tokens = split_tokens(phoneme_seq, &token_count);
    if (!tokens) {
        fprintf(stderr, "Tokenization failed.\n");
        free(phoneme_seq);
        free(upper);
        return 1;
    }

    /* Synthesize each token and accumulate samples in memory (float) */
    float *acc = NULL;
    size_t acc_len = 0;
    size_t i;
    for (i = 0; i < token_count; ++i) {
        float *seg = NULL;
        size_t seglen = 0;
        synthesize_phoneme_token(tokens[i], &seg, &seglen);
        if (!seg || seglen == 0) {
            /* skip */
            if (seg) free(seg);
            continue;
        }
        /* append seg to acc */
        acc = (float*)realloc(acc, sizeof(float) * (acc_len + seglen));
        if (!acc) { fprintf(stderr, "Out of memory\n"); return 1; }
        memcpy(acc + acc_len, seg, sizeof(float) * seglen);
        acc_len += seglen;
        free(seg);
    }

    /* Open output file and write WAV header + PCM */
    FILE *f = fopen(outname, "wb");
    if (!f) {
        fprintf(stderr, "Cannot open output file %s\n", outname);
        free(acc);
        return 1;
    }

    /* Write header */
    write_wav_header(f, (uint32_t)acc_len);

    /* Convert and write samples */
    write_pcm16(f, acc, acc_len);

    fclose(f);

    /* Cleanup */
    for (i = 0; i < token_count; ++i) free(tokens[i]);
    free(tokens);
    free(phoneme_seq);
    free(upper);
    free(acc);

    printf("WAV written to %s (samples: %zu, rate: %d)\n", outname, acc_len, SAMPLE_RATE);
    return 0;
}

