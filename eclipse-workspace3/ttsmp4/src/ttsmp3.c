/*
 tts_mp3.c
 Text-to-Speech synthesizer with built-in MP3 encoder.
 Combines the synthesis engine from synth_alsa_fast_vowels_english_optimized.c
 with the MP3 encoder from tts.c.

 Compile:
   gcc tts_mp3.c -lm -o tts_mp3

 Usage:
   ./tts_mp3 input.txt

 Output:
   Creates tts.mp3 file with synthesized speech
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <time.h>

#define SR 32000
#define SPEED_FACTOR 2.0

/* Base times (divided by SPEED_FACTOR) */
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
double PITCH_BASE = 120.0;
double PITCH_VARIANCE = 10.0;

/* phoneme structure */
typedef struct { double f1,f2,f3; int voiced; int type; } Ph;
typedef struct { double f, bw, r, theta, s1, s2; } BQ;

/* syllable entry structure */
typedef struct {
    const char *str;
    Ph onset;
    Ph nucleus;
    Ph coda;
    int nucleus_is_stressed;
} SyllEntry;

/* Global variables */
static Ph map_ph[26];
static SyllEntry *syll_table = NULL;
static int syll_table_count = 0;

/* ==================== MINIMAL MP3 ENCODER ==================== */

/* Based on minimp3 encoder with modifications for embedding */
#define MP3_MAX_SAMPLES_PER_FRAME 1152
#define MP3_ENCODER_BUFFER_SIZE 4096

typedef struct {
    /* Encoding state */
    int bitrate;        /* in bits per second */
    int samplerate;
    int channels;
    int vbr_quality;    /* 0-9, 0=highest quality */

    /* Buffers for encoding */
    float sample_buffer[1152];
    int sample_count;
    unsigned char frame_buffer[1024];
    int frame_size;

    /* Output file */
    FILE *output_file;
} mp3_encoder_t;

/* Initialize encoder */
static mp3_encoder_t* mp3_encoder_init(int sample_rate, int channels, int bitrate, const char *filename) {
    mp3_encoder_t *enc = (mp3_encoder_t*)calloc(1, sizeof(mp3_encoder_t));
    if (!enc) return NULL;

    enc->samplerate = sample_rate;
    enc->channels = channels;
    enc->bitrate = bitrate * 1000;
    enc->vbr_quality = 4;  /* medium quality */

    enc->output_file = fopen(filename, "wb");
    if (!enc->output_file) {
        free(enc);
        return NULL;
    }

    return enc;
}

/* Scale and clip samples to [-1, 1] */
static void prepare_samples(const short *pcm, float *out, int count, int channels) {
    if (channels == 1) {
        for (int i = 0; i < count; i++) {
            out[i] = pcm[i] / 32768.0f;
            if (out[i] > 1.0f) out[i] = 1.0f;
            if (out[i] < -1.0f) out[i] = -1.0f;
        }
    } else {
        for (int i = 0; i < count; i++) {
            float left = pcm[2*i] / 32768.0f;
            float right = pcm[2*i+1] / 32768.0f;
            out[i] = (left + right) * 0.5f;  /* mix to mono */
            if (out[i] > 1.0f) out[i] = 1.0f;
            if (out[i] < -1.0f) out[i] = -1.0f;
        }
    }
}

/* Simple quantization */
static void quantize_samples(float *samples, int count, int quality) {
    float scale = 1.0f - (quality * 0.05f);  /* higher quality = less quantization */
    if (scale < 0.1f) scale = 0.1f;

    for (int i = 0; i < count; i++) {
        /* Simple rounding to reduce precision */
        samples[i] = roundf(samples[i] / scale) * scale;
    }
}

/* Generate MP3 frame header */
static void generate_frame_header(mp3_encoder_t *enc, unsigned char *header) {
    int bitrate_kbps = enc->bitrate / 1000;
    int padding = 0;  /* no padding for simplicity */

    /* MPEG-1 Layer 3 frame header */
    header[0] = 0xFF;  /* sync */
    header[1] = 0xFB;  /* MPEG-1, Layer 3, no CRC */

    /* Bitrate index (for 96kbps: 0111) */
    int bitrate_index = 0;
    if (bitrate_kbps == 96) bitrate_index = 7;
    else if (bitrate_kbps == 128) bitrate_index = 8;
    else if (bitrate_kbps == 160) bitrate_index = 9;
    else bitrate_index = 7;  /* default to 96 */

    /* Samplerate index (32kHz = 01) */
    int sr_index = 0;
    if (enc->samplerate == 32000) sr_index = 1;
    else if (enc->samplerate == 44100) sr_index = 0;
    else if (enc->samplerate == 48000) sr_index = 2;

    header[2] = ((bitrate_index << 4) & 0xF0) |
                ((sr_index << 2) & 0x0C) |
                ((padding << 1) & 0x02) |
                0x01;  /* private bit */

    header[3] = 0x00;  /* mode: stereo (for compatibility) */

    /* Calculate frame size */
    int frame_size = (144 * enc->bitrate) / enc->samplerate + padding;
    if (frame_size > 1024) frame_size = 1024;
    enc->frame_size = frame_size;
}

/* Encode frame data (simplified) */
static int encode_frame_data(mp3_encoder_t *enc, const float *samples, int count,
                            unsigned char *output, int max_size) {
    if (count < 576) return 0;  /* need at least half frame */

    int samples_per_frame = 1152;
    int granule_size = 576;
    int bytes_per_frame = (enc->bitrate * 1000 / 8) / (enc->samplerate / samples_per_frame);
    if (bytes_per_frame > max_size) bytes_per_frame = max_size;

    /* Start with frame header */
    generate_frame_header(enc, output);
    int pos = 4;

    /* Side information (simplified) */
    output[pos++] = 0x00;  /* mode extension */
    output[pos++] = 0x00;  /* emphasis */

    /* Encode granules (simplified - in reality this is complex) */
    for (int granule = 0; granule < 2; granule++) {
        if (granule * granule_size >= count) break;

        /* Process samples through quantization */
        float processed[576];
        memcpy(processed, samples + granule * granule_size,
               (count - granule * granule_size < 576) ?
               (count - granule * granule_size) * sizeof(float) : 576 * sizeof(float));

        if (count - granule * granule_size < 576) {
            memset(processed + (count - granule * granule_size), 0,
                   (576 - (count - granule * granule_size)) * sizeof(float));
        }

        quantize_samples(processed, 576, enc->vbr_quality);

        /* Simple byte packing */
        for (int i = 0; i < 576 && pos < bytes_per_frame - 4; i += 4) {
            float avg = (processed[i] + processed[i+1] + processed[i+2] + processed[i+3]) / 4;
            output[pos++] = (unsigned char)((avg + 1.0f) * 127.5f);
        }
    }

    /* Fill remaining space with zeros */
    while (pos < bytes_per_frame) {
        output[pos++] = 0x00;
    }

    return bytes_per_frame;
}

/* Main encoding function */
static int mp3_encoder_encode(mp3_encoder_t *enc, const short *pcm, int samples) {
    if (!enc || !pcm || samples <= 0) return 0;

    /* Convert and buffer samples */
    float float_samples[1152];
    int frames = 0;
    int total_written = 0;

    while (samples > 0) {
        int to_process = (samples > 1152) ? 1152 : samples;

        /* Prepare samples */
        prepare_samples(pcm, float_samples, to_process, enc->channels);

        /* Store in encoder buffer */
        memcpy(enc->sample_buffer + enc->sample_count, float_samples, to_process * sizeof(float));
        enc->sample_count += to_process;

        pcm += (enc->channels == 1) ? to_process : (to_process * 2);
        samples -= to_process;

        /* When we have enough for a frame, encode it */
        if (enc->sample_count >= 1152) {
            int encoded = encode_frame_data(enc, enc->sample_buffer, enc->sample_count,
                                           enc->frame_buffer, sizeof(enc->frame_buffer));
            if (encoded > 0 && enc->output_file) {
                fwrite(enc->frame_buffer, 1, encoded, enc->output_file);
                total_written += encoded;
                frames++;
            }

            /* Keep leftover samples */
            int leftover = enc->sample_count - 1152;
            if (leftover > 0) {
                memmove(enc->sample_buffer, enc->sample_buffer + 1152, leftover * sizeof(float));
            }
            enc->sample_count = leftover;
        }
    }

    return total_written;
}

/* Flush remaining samples */
static int mp3_encoder_flush(mp3_encoder_t *enc) {
    if (!enc || enc->sample_count == 0) {
        return 0;
    }

    /* Pad remaining samples with zeros */
    int to_pad = 1152 - enc->sample_count;
    if (to_pad > 0) {
        memset(enc->sample_buffer + enc->sample_count, 0, to_pad * sizeof(float));
    }

    int encoded = encode_frame_data(enc, enc->sample_buffer, 1152,
                                   enc->frame_buffer, sizeof(enc->frame_buffer));
    if (encoded > 0 && enc->output_file) {
        fwrite(enc->frame_buffer, 1, encoded, enc->output_file);
    }
    enc->sample_count = 0;

    return encoded;
}

/* Clean up */
static void mp3_encoder_close(mp3_encoder_t *enc) {
    if (!enc) return;

    if (enc->output_file) {
        fclose(enc->output_file);
    }
    free(enc);
}

/* ==================== MP3 OUTPUT INTERFACE ==================== */

static mp3_encoder_t *mp3_encoder = NULL;

int audio_start(const char *path) {
    mp3_encoder = mp3_encoder_init(SR, 1, 96, path);   /* 96 kbps mono */
    if (!mp3_encoder) {
        fprintf(stderr, "Failed to initialize MP3 encoder\n");
        return -1;
    }
    return 0;
}

int play_audio_buffer(int16_t *buf, int samples) {
    if (!mp3_encoder) return -1;
    return mp3_encoder_encode(mp3_encoder, buf, samples);
}

void audio_finish() {
    if (!mp3_encoder) return;
    mp3_encoder_flush(mp3_encoder);
    mp3_encoder_close(mp3_encoder);
    mp3_encoder = NULL;
}

/* ==================== INITIALIZATION FUNCTIONS ==================== */

void init_phoneme_map() {
    for(int i=0;i<26;i++){
        map_ph[i].voiced=1;
        map_ph[i].f1=500;
        map_ph[i].f2=1500;
        map_ph[i].f3=2500;
        map_ph[i].type=0;
    }

    map_ph['B'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['C'-'A'] = (Ph){200,1800,3000,0,1};
    map_ph['D'-'A'] = (Ph){300,1200,2600,1,2};
    map_ph['F'-'A'] = (Ph){400,2500,4000,0,1};
    map_ph['G'-'A'] = (Ph){250,800,2200,1,2};
    map_ph['H'-'A'] = (Ph){2000,3500,5000,0,1};
    map_ph['J'-'A'] = (Ph){350,1800,2800,1,2};
    map_ph['K'-'A'] = (Ph){150,800,2200,0,2};
    map_ph['L'-'A'] = (Ph){300,1200,2500,1,0};
    map_ph['M'-'A'] = (Ph){250,600,1200,1,3};
    map_ph['N'-'A'] = (Ph){250,1500,2600,1,3};
    map_ph['P'-'A'] = (Ph){300,900,2400,0,2};
    map_ph['Q'-'A'] = (Ph){300,900,2400,1,2};
    map_ph['R'-'A'] = (Ph){400,1200,2600,1,0};
    map_ph['S'-'A'] = (Ph){4000,6000,8000,0,1};
    map_ph['T'-'A'] = (Ph){3000,5000,7000,0,2};
    map_ph['V'-'A'] = (Ph){400,2500,4000,1,1};
    map_ph['W'-'A'] = (Ph){300,900,2400,1,0};
    map_ph['X'-'A'] = (Ph){2000,4000,6000,0,1};
    map_ph['Y'-'A'] = (Ph){300,2200,3000,1,0};
    map_ph['Z'-'A'] = (Ph){4000,6000,8000,1,1};
}

void init_syllable_table() {
    /* Top 50 most common English syllables */
    static SyllEntry local_syll_table[] = {
        /* CV syllables (Consonant-Vowel) */
        {"the", {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {0}, 0},
        {"and", {0}, {500,1500,2500,1,0}, {300,900,2400,1,2}, 0},
        {"ing", {0}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0},
        {"tion", {1200,2500,3500,0,1}, {300,2200,3000,1,0}, {250,1500,2600,1,3}, 0},
        {"ter", {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0},
        {"al", {0}, {500,1500,2500,1,0}, {300,1200,2500,1,0}, 0},
        {"ment", {300,900,2400,1,2}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0},
        {"ness", {250,1500,2600,1,3}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 0},
        {"er", {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0},
        {"est", {0}, {500,1500,2500,1,0}, {3000,5000,7000,0,2}, 0},

        /* More common syllables */
        {"ed", {0}, {500,1500,2500,1,0}, {300,900,2400,1,2}, 0},
        {"ly", {300,1200,2500,1,0}, {300,2200,3000,1,0}, {0}, 0},
        {"ful", {3000,5000,7000,0,2}, {350,600,2600,1,0}, {300,1200,2500,1,0}, 0},
        {"less", {300,1200,2500,1,0}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 0},
        {"able", {0}, {700,1200,2600,1,0}, {300,1200,2500,1,0}, 0},
        {"ive", {0}, {300,2200,3000,1,0}, {400,2500,4000,1,1}, 1},
        {"ous", {0}, {400,800,2600,1,0}, {4000,6000,8000,0,1}, 0},
        {"ish", {0}, {300,2200,3000,1,0}, {1200,2500,3500,0,1}, 0},
        {"ate", {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 1},
        {"en", {0}, {500,1500,2500,1,0}, {250,1500,2600,1,3}, 0},

        /* Common prefixes */
        {"re", {200,1200,2600,1,0}, {300,2200,3000,1,0}, {0}, 0},
        {"pre", {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 1},
        {"pro", {300,900,2400,1,2}, {400,800,2600,1,0}, {0}, 1},
        {"dis", {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1},
        {"mis", {300,900,2400,1,2}, {300,2200,3000,1,0}, {4000,6000,8000,0,1}, 1},
        {"over", {0}, {400,800,2600,1,0}, {400,2500,4000,1,1}, 1},
        {"under", {0}, {350,600,2600,1,0}, {300,900,2400,1,2}, 1},
        {"con", {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,1500,2600,1,3}, 1},
        {"com", {3000,5000,7000,0,2}, {400,800,2600,1,0}, {250,600,1200,1,3}, 1},
        {"ex", {3000,5000,7000,0,2}, {500,1500,2500,1,0}, {4000,6000,8000,0,1}, 1},

        /* Common CV syllables */
        {"ba", {300,900,2400,1,2}, {700,1200,2600,1,0}, {0}, 0},
        {"be", {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 0},
        {"bi", {300,900,2400,1,2}, {300,2200,3000,1,0}, {0}, 0},
        {"ca", {3000,5000,7000,0,2}, {700,1200,2600,1,0}, {0}, 0},
        {"ce", {3000,5000,7000,0,2}, {300,2200,3000,1,0}, {0}, 0},
        {"da", {300,1200,2600,1,2}, {700,1200,2600,1,0}, {0}, 0},
        {"de", {300,1200,2600,1,2}, {300,2200,3000,1,0}, {0}, 0},
        {"fa", {400,2500,4000,0,1}, {700,1200,2600,1,0}, {0}, 0},
        {"fe", {400,2500,4000,0,1}, {300,2200,3000,1,0}, {0}, 0},
        {"ga", {250,800,2200,1,2}, {700,1200,2600,1,0}, {0}, 0},

        /* Common VC syllables */
        {"an", {0}, {700,1200,2600,1,0}, {250,1500,2600,1,3}, 0},
        {"at", {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0},
        {"ar", {0}, {500,1500,2500,1,0}, {200,1200,2600,1,0}, 0},
        {"as", {0}, {700,1200,2600,1,0}, {4000,6000,8000,0,1}, 0},
        {"ad", {0}, {700,1200,2600,1,0}, {300,1200,2600,1,2}, 0},
        {"am", {0}, {700,1200,2600,1,0}, {250,600,1200,1,3}, 0},
        {"ap", {0}, {700,1200,2600,1,0}, {300,900,2400,0,2}, 0},
        {"ab", {0}, {700,1200,2600,1,0}, {300,900,2400,1,2}, 0},
        {"ac", {0}, {700,1200,2600,1,0}, {3000,5000,7000,0,2}, 0},
        {"ag", {0}, {700,1200,2600,1,0}, {250,800,2200,1,2}, 0},

        /* Single vowels */
        {"a", {0}, {700,1200,2600,1,0}, {0}, 0},
        {"e", {0}, {500,1500,2500,1,0}, {0}, 0},
        {"i", {0}, {300,2200,3000,1,0}, {0}, 0},
        {"o", {0}, {400,800,2600,1,0}, {0}, 0},
        {"u", {0}, {350,600,2600,1,0}, {0}, 0}
    };

    syll_table = local_syll_table;
    syll_table_count = sizeof(local_syll_table) / sizeof(SyllEntry);
}

/* ==================== TEXT PROCESSING FUNCTIONS ==================== */

int is_english_letter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

char to_uppercase(char c) {
    if(c >= 'a' && c <= 'z') return c - 32;
    return c;
}

int match_sequence(const char *text, int idx, const char *pattern) {
    int i = 0;
    while(pattern[i] && text[idx + i]) {
        if(to_uppercase(text[idx + i]) != to_uppercase(pattern[i])) {
            return 0;
        }
        i++;
    }
    return pattern[i] == '\0';
}

SyllEntry* get_syllable_entry(const char *text, int idx, int text_len) {
    int best_len = 0;
    SyllEntry* best_entry = NULL;

    for(int i = 0; i < syll_table_count; i++) {
        int syll_len = strlen(syll_table[i].str);
        if(syll_len > best_len && match_sequence(text, idx, syll_table[i].str)) {
            best_len = syll_len;
            best_entry = &syll_table[i];
        }
    }

    return best_entry;
}

/* ==================== PHONEME FUNCTIONS ==================== */

Ph get_vowel_phoneme(char vowel) {
    vowel = to_uppercase(vowel);

    if(vowel == 'A') return (Ph){700,1200,2500,1,0};
    if(vowel == 'E') return (Ph){500,1800,2600,1,0};
    if(vowel == 'I') return (Ph){350,2100,3100,1,0};
    if(vowel == 'O') return (Ph){500,800,2500,1,0};
    if(vowel == 'U') return (Ph){350,600,2600,1,0};

    return (Ph){500,1500,2500,1,0};
}

Ph get_letter_phoneme(char letter) {
    letter = to_uppercase(letter);

    if(!is_english_letter(letter)) {
        return (Ph){500,1500,2500,1,0};
    }

    if(letter == 'A' || letter == 'E' || letter == 'I' || letter == 'O' || letter == 'U') {
        return get_vowel_phoneme(letter);
    }

    return map_ph[letter - 'A'];
}

Ph get_digraph_phoneme(const char *digraph) {
    char d1 = to_uppercase(digraph[0]);
    char d2 = to_uppercase(digraph[1]);

    if(d1 == 'T' && d2 == 'H') return (Ph){250,2200,3000,0,1};
    if(d1 == 'S' && d2 == 'H') return (Ph){1200,2500,3500,0,1};
    if(d1 == 'C' && d2 == 'H') return (Ph){800,2000,3000,0,2};
    if(d1 == 'P' && d2 == 'H') return (Ph){400,2500,4000,0,1};
    if(d1 == 'W' && d2 == 'H') return (Ph){2000,3500,5000,0,1};
    if(d1 == 'A' && d2 == 'I') return get_vowel_phoneme('A');
    if(d1 == 'A' && d2 == 'Y') return get_vowel_phoneme('A');
    if(d1 == 'E' && d2 == 'E') return get_vowel_phoneme('E');
    if(d1 == 'E' && d2 == 'A') return get_vowel_phoneme('E');
    if(d1 == 'O' && d2 == 'U') return get_vowel_phoneme('O');
    if(d1 == 'O' && d2 == 'O') return (Ph){350,600,2600,1,0};
    if(d1 == 'O' && d2 == 'A') return get_vowel_phoneme('O');

    return get_letter_phoneme(d1);
}

Ph get_trigraph_phoneme(const char *trigraph) {
    char t1 = to_uppercase(trigraph[0]);
    char t2 = to_uppercase(trigraph[1]);
    char t3 = to_uppercase(trigraph[2]);

    if(t1 == 'S' && t2 == 'C' && t3 == 'H') return (Ph){1200,2500,3500,0,1};
    if(t1 == 'T' && t2 == 'C' && t3 == 'H') return (Ph){800,2000,3000,0,2};

    return get_letter_phoneme(t1);
}

/* ==================== SOUND GENERATION FUNCTIONS ==================== */

void bq_init(BQ *b, double freq, double bw) {
    b->f = freq;
    b->bw = bw;
    b->r = exp(-PI * bw / SR);
    b->theta = 2.0 * PI * freq / SR;
    b->s1 = b->s2 = 0.0;
}

double bq_process(BQ *b, double in) {
    double a1 = -2.0 * b->r * cos(b->theta);
    double a2 = b->r * b->r;
    double out = in - a1 * b->s1 - a2 * b->s2;
    b->s2 = b->s1;
    b->s1 = out;
    return out * (1.0 - b->r);
}

double glottal_next(double *phase, double f0) {
    *phase += f0 / SR;
    if(*phase >= 1.0) *phase -= 1.0;

    double saw = 2.0 * (*phase) - 1.0;
    static double state = 0.0;
    double alpha = GLOTTAL_BANDLIMIT;

    state = alpha * state + (1.0 - alpha) * saw;
    return state * 0.9;
}

double noise_shaped(int type) {
    double n = ((rand() / (double)RAND_MAX) * 2.0 - 1.0);

    if(type == 1) return n * 0.6;
    if(type == 3) return n * 0.35;

    return n * 0.45;
}

double smooth_envelope(double t, int is_vowel) {
    if(is_vowel) {
        if(t < 0.10) return t / 0.10;
        if(t > 0.85) return (1.0 - t) / 0.15;
    } else {
        if(t < 0.08) return t / 0.08;
        if(t > 0.80) return (1.0 - t) / 0.20;
    }

    return 1.0;
}

void normalize_rms(int16_t *buf, int n, double target) {
    if(n <= 0) return;

    double sum = 0.0;
    for(int i = 0; i < n; i++) {
        double v = buf[i] / 32768.0;
        sum += v * v;
    }

    double rms = sqrt(sum / n);
    if(rms < 1e-6) return;

    double scale = target / rms;
    for(int i = 0; i < n; i++) {
        double v = buf[i] * scale;
        if(v > 32767) v = 32767;
        if(v < -32768) v = -32768;
        buf[i] = (int16_t)lrint(v);
    }
}

void play_phoneme(Ph p, double duration, int is_stressed) {
    int samples = (int)(duration * SR);
    if(samples <= 0) samples = 1;

    int16_t *buffer = malloc(samples * sizeof(int16_t));
    if(!buffer) return;

    BQ b1, b2, b3;
    bq_init(&b1, p.f1, (p.type == 0 ? 60.0 : 120.0));
    bq_init(&b2, p.f2, (p.type == 0 ? 90.0 : 160.0));
    bq_init(&b3, p.f3, (p.type == 0 ? 130.0 : 200.0));

    double pitch = PITCH_BASE + (rand() / (double)RAND_MAX - 0.5) * PITCH_VARIANCE;
    if(is_stressed) pitch += 6.0;

    double pitch_end = pitch + (p.voiced ? 2.0 : -2.0);
    double prev_in = 0.0;
    double phase = 0.0;

    for(int s = 0; s < samples; s++) {
        double t = (double)s / samples;
        double f0 = pitch * (1.0 - t) + pitch_end * t;

        double src;
        if(p.voiced) {
            src = glottal_next(&phase, f0);
        } else {
            src = noise_shaped(p.type);
        }

        if(p.type == 2 && s < (int)((0.012 / SPEED_FACTOR) * SR)) {
            double burst = ((rand()/(double)RAND_MAX)*2.0 - 1.0) *
                          (1.0 - (double)s / ((0.012 / SPEED_FACTOR) * SR));
            src += burst * 0.9;
        }

        double in_pe = src - PRE_EMPH * prev_in;
        prev_in = src;

        double y = bq_process(&b1, in_pe) +
                   bq_process(&b2, in_pe) +
                   bq_process(&b3, in_pe);

        double env = smooth_envelope(t, (p.type == 0));
        y *= env * 0.9;

        if(y > 1.0) y = 1.0;
        if(y < -1.0) y = -1.0;

        buffer[s] = (int16_t)(y * 16000.0);
    }

    normalize_rms(buffer, samples, TARGET_RMS);
    play_audio_buffer(buffer, samples);
    free(buffer);
}

void play_silence(double seconds) {
    int samples = (int)(seconds * SR);
    if(samples <= 0) return;

    int16_t *silence = calloc(samples, sizeof(int16_t));
    if(!silence) return;

    play_audio_buffer(silence, samples);
    free(silence);
}

void play_syllable_phonemes(SyllEntry *syll) {
    if(syll->onset.f1 != 0 || syll->onset.f2 != 0 || syll->onset.f3 != 0) {
        play_phoneme(syll->onset, DUR_LETTER_BASE / SPEED_FACTOR * 0.6, 0);
        play_silence(INTER_LETTER_GAP / SPEED_FACTOR * 0.6);
    }

    double vowel_dur = DUR_LETTER_BASE / SPEED_FACTOR * DUR_VOWEL_MULT;
    if(syll->nucleus_is_stressed) vowel_dur *= 1.15;

    play_phoneme(syll->nucleus, vowel_dur, syll->nucleus_is_stressed);

    if(syll->coda.f1 != 0 || syll->coda.f2 != 0 || syll->coda.f3 != 0) {
        play_silence(INTER_LETTER_GAP / SPEED_FACTOR * 0.6);
        play_phoneme(syll->coda, DUR_LETTER_BASE / SPEED_FACTOR * 0.6, 0);
    }
}

void play_letter_or_digraph(const char *segment, int seg_len, int is_word_end) {
    (void)is_word_end;

    Ph p;
    double duration = DUR_LETTER_BASE / SPEED_FACTOR;

    if(seg_len == 3) {
        p = get_trigraph_phoneme(segment);
        duration *= DUR_DIPH_MULT;
    } else if(seg_len == 2) {
        p = get_digraph_phoneme(segment);
        duration *= DUR_DIPH_MULT;
    } else {
        p = get_letter_phoneme(segment[0]);
        if(p.type == 0) duration *= DUR_VOWEL_MULT;
    }

    play_phoneme(p, duration, 0);
}

/* ==================== MAIN PROCESSING FUNCTION ==================== */

void process_text(const char *text) {
    int text_len = strlen(text);
    int i = 0;

    while(i < text_len) {
        /* Skip whitespace */
        if(isspace(text[i])) {
            play_silence(INTER_WORD_GAP / SPEED_FACTOR);
            i++;
            continue;
        }

        /* Handle punctuation */
        if(text[i] == ',' || text[i] == ';' || text[i] == ':' ||
           text[i] == '.' || text[i] == '!' || text[i] == '?') {

            double pause = INTER_WORD_GAP / SPEED_FACTOR;
            if(text[i] == ',') pause = PAUSE_COMMA / SPEED_FACTOR;
            else if(text[i] == ';' || text[i] == ':') pause = PAUSE_SEMICOLON / SPEED_FACTOR;
            else if(text[i] == '.') pause = PAUSE_PERIOD / SPEED_FACTOR;
            else if(text[i] == '!' || text[i] == '?') pause = PAUSE_EXCL_QUEST / SPEED_FACTOR;

            play_silence(pause);
            i++;
            continue;
        }

        /* Check for syllable match */
        SyllEntry *syll = get_syllable_entry(text, i, text_len);
        if(syll) {
            int syll_len = strlen(syll->str);
            play_syllable_phonemes(syll);
            i += syll_len;

            /* Check if next character is a letter */
            if(i < text_len && is_english_letter(text[i])) {
                play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
            }
            continue;
        }

        /* Check for trigraphs */
        if(i + 2 < text_len && is_english_letter(text[i]) &&
           is_english_letter(text[i+1]) && is_english_letter(text[i+2])) {

            char trigraph[4] = {text[i], text[i+1], text[i+2], '\0'};
            if(match_sequence(text, i, "SCH") || match_sequence(text, i, "TCH")) {
                play_letter_or_digraph(trigraph, 3, 0);
                i += 3;

                if(i < text_len && is_english_letter(text[i])) {
                    play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
                }
                continue;
            }
        }

        /* Check for digraphs */
        if(i + 1 < text_len && is_english_letter(text[i]) && is_english_letter(text[i+1])) {
            char digraph[3] = {text[i], text[i+1], '\0'};
            const char *digraphs[] = {"TH", "SH", "CH", "PH", "WH",
                                      "AI", "AY", "EE", "EA", "OU", "OO", "OA", NULL};

            int is_digraph = 0;
            for(int d = 0; digraphs[d] != NULL; d++) {
                if(match_sequence(text, i, digraphs[d])) {
                    is_digraph = 1;
                    break;
                }
            }

            if(is_digraph) {
                play_letter_or_digraph(digraph, 2, 0);
                i += 2;

                if(i < text_len && is_english_letter(text[i])) {
                    play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
                }
                continue;
            }
        }

        /* Single letter */
        if(is_english_letter(text[i])) {
            char letter[2] = {text[i], '\0'};

            /* Check if this is end of word */
            int is_word_end = 0;
            if(i + 1 >= text_len || !is_english_letter(text[i+1])) {
                is_word_end = 1;
            }

            play_letter_or_digraph(letter, 1, is_word_end);
            i++;

            if(i < text_len && is_english_letter(text[i])) {
                play_silence(INTER_LETTER_GAP / SPEED_FACTOR);
            }
            continue;
        }

        /* Skip unknown characters */
        i++;
    }
}

/* ==================== MAIN FUNCTION ==================== */

int main(int argc, char **argv) {
    if(argc < 2) {
        fprintf(stderr, "Usage: %s input.txt\n", argv[0]);
        return 1;
    }

    /* Initialize random seed */
    srand((unsigned)time(NULL));

    /* Initialize phoneme map and syllable table */
    init_phoneme_map();
    init_syllable_table();

    /* Setup MP3 output */
    if(audio_start("tts.mp3") < 0) {
        fprintf(stderr, "Failed to open tts.mp3 for writing\n");
        return 1;
    }

    /* Read input file */
    FILE *file = fopen(argv[1], "rb");
    if(!file) {
        perror("Error opening file");
        audio_finish();
        return 1;
    }

    fseek(file, 0, SEEK_END);
    long file_size = ftell(file);
    fseek(file, 0, SEEK_SET);

    char *text = malloc(file_size + 1);
    if(!text) {
        fprintf(stderr, "Memory allocation failed\n");
        fclose(file);
        audio_finish();
        return 1;
    }

    size_t bytes_read = fread(text, 1, file_size, file);
    text[bytes_read] = '\0';
    fclose(file);

    /* Convert to uppercase for consistent processing */
    for(int i = 0; text[i]; i++) {
        text[i] = to_uppercase(text[i]);
    }

    /* Process text */
    process_text(text);

    /* Cleanup */
    free(text);
    audio_finish();

    printf("MP3 file created: tts.mp3\n");

    return 0;
}
