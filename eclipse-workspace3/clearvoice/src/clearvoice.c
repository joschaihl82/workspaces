/*
 * audiorecorder_stop_on_sigint.c
 *
 * Simple PulseAudio -> WAV recorder (stereo, 16-bit PCM).
 * Stops on Ctrl+C (SIGINT) and finalizes WAV header.
 *
 * Compile:
 *   gcc -std=c99 -O2 -o audiorecorder_stop_on_sigint audiorecorder_stop_on_sigint.c -lpulse-simple -lpulse -lm
 *
 * Usage:
 *   ./audiorecorder_stop_on_sigint [output.wav] [sample_rate]
 *
 * If no filename is given, "recording.wav" is used.
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>

#include <pulse/simple.h>
#include <pulse/error.h>

/* Configuration */
#define CHANNELS 2
#define SAMPLE_RATE_DEFAULT 16000
#define FORMAT PA_SAMPLE_S16NE

/* volatile flag set by signal handler */
static volatile sig_atomic_t global_done = 0;

/* Use sigaction without SA_RESTART so blocking reads are interrupted by SIGINT */
static void handle_sigint(int sig) {
    (void)sig;
    global_done = 1;
}

/* WAV header (44 bytes for PCM) */
typedef struct {
    char riff[4];        /* "RIFF" */
    uint32_t overall_size;
    char wave[4];        /* "WAVE" */
    char fmt_chunk_marker[4]; /* "fmt " */
    uint32_t length_of_fmt;   /* 16 for PCM */
    uint16_t format_type;     /* 1 for PCM */
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t byterate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char data_chunk_header[4]; /* "data" */
    uint32_t data_size;
} wav_header_t;

static void write_wav_header(FILE *f, int channels, int sample_rate, int bits_per_sample) {
    wav_header_t h;
    memcpy(h.riff, "RIFF", 4);
    h.overall_size = 0; /* to be filled later */
    memcpy(h.wave, "WAVE", 4);
    memcpy(h.fmt_chunk_marker, "fmt ", 4);
    h.length_of_fmt = 16;
    h.format_type = 1; /* PCM */
    h.channels = (uint16_t)channels;
    h.sample_rate = (uint32_t)sample_rate;
    h.bits_per_sample = (uint16_t)bits_per_sample;
    h.byterate = h.sample_rate * h.channels * (h.bits_per_sample / 8);
    h.block_align = h.channels * (h.bits_per_sample / 8);
    memcpy(h.data_chunk_header, "data", 4);
    h.data_size = 0; /* to be filled later */

    /* write 44-byte header */
    fwrite(&h, sizeof(h), 1, f);
}

/* Update WAV header sizes (seek back and write) */
static int finalize_wav_header(FILE *f) {
    long file_size = ftell(f);
    if (file_size < 0) return -1;
    /* data_size = total file size - header size (44) */
    uint32_t data_size = (uint32_t)(file_size - sizeof(wav_header_t));
    uint32_t overall_size = (uint32_t)(file_size - 8);

    /* overall_size at offset 4, data_size at offset 40 */
    if (fseek(f, 4, SEEK_SET) != 0) return -1;
    if (fwrite(&overall_size, sizeof(overall_size), 1, f) != 1) return -1;
    if (fseek(f, 40, SEEK_SET) != 0) return -1;
    if (fwrite(&data_size, sizeof(data_size), 1, f) != 1) return -1;
    fflush(f);
    return 0;
}

int main(int argc, char **argv) {
    /* install SIGINT handler without SA_RESTART */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    /* do not set SA_RESTART so blocking syscalls are interrupted */
    sigaction(SIGINT, &sa, NULL);

    const char *out_filename = "recording.wav";
    int sample_rate = SAMPLE_RATE_DEFAULT;
    if (argc >= 2) out_filename = argv[1];
    if (argc >= 3) {
        int r = atoi(argv[2]);
        if (r > 0) sample_rate = r;
    }

    /* Prepare PulseAudio simple API */
    pa_sample_spec ss;
    ss.format = FORMAT;
    ss.channels = CHANNELS;
    ss.rate = sample_rate;

    int err;
    pa_simple *pa = pa_simple_new(NULL, "audiorecorder", PA_STREAM_RECORD, NULL, "record", &ss, NULL, NULL, &err);
    if (!pa) {
        fprintf(stderr, "pa_simple_new failed: %s\n", pa_strerror(err));
        return 1;
    }

    /* Open output WAV file and write placeholder header */
    FILE *out = fopen(out_filename, "wb+");
    if (!out) {
        fprintf(stderr, "Failed to open output file '%s': %s\n", out_filename, strerror(errno));
        pa_simple_free(pa);
        return 1;
    }
    write_wav_header(out, CHANNELS, sample_rate, 16);

    /* Buffer: read in chunks of 1024 frames (frame = sample per channel) */
    const size_t FRAMES_PER_READ = 1024;
    const size_t SAMPLES_PER_READ = FRAMES_PER_READ * CHANNELS;
    int16_t *buffer = (int16_t*)malloc(sizeof(int16_t) * SAMPLES_PER_READ);
    if (!buffer) {
        fprintf(stderr, "Out of memory\n");
        fclose(out);
        pa_simple_free(pa);
        return 1;
    }

    fprintf(stderr, "Recording to '%s' at %d Hz, %d channels. Press Ctrl+C to stop.\n", out_filename, sample_rate, CHANNELS);

    /* Main loop */
    while (!global_done) {
        ssize_t bytes_to_read = (ssize_t)(sizeof(int16_t) * SAMPLES_PER_READ);
        if (pa_simple_read(pa, buffer, (size_t)bytes_to_read, &err) < 0) {
            /* If interrupted by signal, pa_simple_read may fail; check flag */
            if (global_done) break;
            fprintf(stderr, "pa_simple_read error: %s\n", pa_strerror(err));
            break;
        }
        size_t written = fwrite(buffer, sizeof(int16_t), SAMPLES_PER_READ, out);
        if (written != SAMPLES_PER_READ) {
            fprintf(stderr, "Write error: wrote %zu samples (expected %zu)\n", written, SAMPLES_PER_READ);
            break;
        }
    }

    /* Clean up and finalize WAV header */
    fflush(out);
    if (finalize_wav_header(out) != 0) {
        fprintf(stderr, "Failed to finalize WAV header\n");
    } else {
        fprintf(stderr, "WAV file finalized successfully\n");
    }

    free(buffer);
    fclose(out);
    if (pa) pa_simple_free(pa);

    fprintf(stderr, "Stopped recording.\n");
    return 0;
}
