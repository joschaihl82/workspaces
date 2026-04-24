/*
 * mp2enc.c
 *
 * Minimal educational MPEG-1 Audio Layer II encoder (plain C, no external libs).
 * Combined patches:
 *  - Correct frame length computation
 *  - Per-frame diagnostics
 *  - Auto-trim payload to fit frame_length by reducing nbits_per_sample
 *  - Smooth nbits changes across frames (limit +/-1 bit per frame)
 *  - Apply Hann window to 32-sample blocks before DCT to reduce boundary artifacts
 *  - Ensure padding bytes are appended only after header+payload
 *
 * Usage:
 *   gcc -O2 -lm -o mp2enc mp2enc.c
 *   ./mp2enc input.pcm samplerate channels bitrate_kbps output.mp2
 *
 * Notes:
 *  - Still simplified: DCT-based subband analysis (not exact polyphase).
 *  - Sideinfo and packing are simplified; for full compatibility implement Layer II tables.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

/* MPEG Layer II constants */
#define SAMPLES_PER_FRAME 1152
#define SUBBANDS 32
#define SAMPLES_PER_SUBBAND (SAMPLES_PER_FRAME / SUBBANDS) /* 36 */
#define EPS 1e-12
#define MAX_QUANT_BITS 16

/* Bitstream writer */
typedef struct {
    FILE *f;
    uint8_t buf;
    int bits; /* number of bits currently in buf (0..7) */
} BitWriter;

static void bw_init(BitWriter *bw, FILE *f) { bw->f = f; bw->buf = 0; bw->bits = 0; }
static void bw_flush(BitWriter *bw) {
    if (bw->bits) {
        bw->buf <<= (8 - bw->bits);
        fwrite(&bw->buf, 1, 1, bw->f);
        bw->buf = 0; bw->bits = 0;
    }
}
static void bw_putbits(BitWriter *bw, uint32_t value, int nbits) {
    if (nbits <= 0) return;
    for (int i = nbits - 1; i >= 0; --i) {
        int bit = (value >> i) & 1;
        bw->buf = (bw->buf << 1) | bit;
        bw->bits++;
        if (bw->bits == 8) {
            fwrite(&bw->buf, 1, 1, bw->f);
            bw->buf = 0; bw->bits = 0;
        }
    }
}

/* Tables: bitrate index and sampling frequency table for MPEG-1 */
static const int bitrate_table_mpeg1_layer2[16] = {
    0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0
};
static const int sampling_table_mpeg1[4] = {44100, 48000, 32000, 0};

static int find_bitrate_index(int kbps) {
    for (int i = 1; i < 15; ++i) {
        if (bitrate_table_mpeg1_layer2[i] == kbps) return i;
    }
    int best = 1; int bestdiff = abs(bitrate_table_mpeg1_layer2[1] - kbps);
    for (int i = 2; i < 15; ++i) {
        int d = abs(bitrate_table_mpeg1_layer2[i] - kbps);
        if (d < bestdiff) { bestdiff = d; best = i; }
    }
    return best;
}

/* Correct frame length formula for MPEG-1 Layer II:
 * frame_length = floor(144000 * bitrate_kbps / samplerate) + padding
 * where bitrate_kbps is in kilobits per second (e.g., 128, 192).
 */
static int compute_frame_length(int bitrate_kbps, int samplerate, int padding) {
    long long num = 144000LL * (long long)bitrate_kbps;
    int res = (int)(num / samplerate) + padding;
    return res;
}

/* Build Hann window for 32 samples */
static void build_hann_window(double window[SUBBANDS]) {
    const int N = SUBBANDS;
    for (int n = 0; n < N; ++n) {
        window[n] = 0.5 * (1.0 - cos(2.0 * M_PI * n / (N - 1)));
    }
}

/* Simple 32-point DCT-II (naive) */
static void dct32(const double *in, double *out) {
    const int N = SUBBANDS;
    for (int k = 0; k < N; ++k) {
        double sum = 0.0;
        for (int n = 0; n < N; ++n) {
            sum += in[n] * cos(M_PI / N * (n + 0.5) * k);
        }
        out[k] = sum;
    }
}

/* Read PCM samples (16-bit signed little-endian) into double buffer normalized to [-1,1] */
static int read_frame_pcm(FILE *f, int channels, double *buf_left, double *buf_right) {
    int samples = SAMPLES_PER_FRAME;
    for (int i = 0; i < samples; ++i) {
        if (channels == 1) {
            int16_t s;
            if (fread(&s, 2, 1, f) != 1) return 0;
            buf_left[i] = s / 32768.0;
            buf_right[i] = buf_left[i];
        } else {
            int16_t sL, sR;
            if (fread(&sL, 2, 1, f) != 1) return 0;
            if (fread(&sR, 2, 1, f) != 1) return 0;
            buf_left[i] = sL / 32768.0;
            buf_right[i] = sR / 32768.0;
        }
    }
    return 1;
}

/* Simple quantizer: map floating sample to integer with nbits (signed) */
static uint32_t quantize_sample(double sample, int nbits) {
    if (nbits <= 0) return 0;
    if (nbits >= 32) return (uint32_t)sample;
    int32_t maxval = (1 << (nbits - 1)) - 1;
    int32_t minval = - (1 << (nbits - 1));
    int32_t q = (int32_t)round(sample * maxval);
    if (q > maxval) q = maxval;
    if (q < minval) q = minval;
    return (uint32_t)(q & ((1 << nbits) - 1));
}

/* Encode frame into provided BitWriter using a fixed nbits_per_sample.
 * Applies Hann window to each 32-sample block before DCT to reduce leakage.
 * Returns 0 on success.
 */
static int encode_frame_with_nbits(BitWriter *bw,
                                  double *left, double *right,
                                  int channels, int nbits_per_sample,
                                  const double window[SUBBANDS])
{
    double subbandL[SUBBANDS][SAMPLES_PER_SUBBAND];
    double subbandR[SUBBANDS][SAMPLES_PER_SUBBAND];
    double inbuf[SUBBANDS];
    double outbuf[SUBBANDS];

    /* For each of the 36 blocks */
    for (int b = 0; b < SAMPLES_PER_SUBBAND; ++b) {
        int base = b * SUBBANDS;
        for (int n = 0; n < SUBBANDS; ++n) inbuf[n] = left[base + n] * window[n];
        dct32(inbuf, outbuf);
        for (int k = 0; k < SUBBANDS; ++k) subbandL[k][b] = outbuf[k];

        for (int n = 0; n < SUBBANDS; ++n) inbuf[n] = right[base + n] * window[n];
        dct32(inbuf, outbuf);
        for (int k = 0; k < SUBBANDS; ++k) subbandR[k][b] = outbuf[k];
    }

    /* compute scalefactors (max abs per subband) */
    double sfL[SUBBANDS], sfR[SUBBANDS];
    for (int sb = 0; sb < SUBBANDS; ++sb) {
        double maxL = EPS, maxR = EPS;
        for (int b = 0; b < SAMPLES_PER_SUBBAND; ++b) {
            double vL = fabs(subbandL[sb][b]);
            double vR = fabs(subbandR[sb][b]);
            if (vL > maxL) maxL = vL;
            if (vR > maxR) maxR = vR;
        }
        sfL[sb] = maxL;
        sfR[sb] = maxR;
    }

    /* Write simplified side info: allocation (4 bits per subband per channel) */
    for (int ch = 0; ch < channels; ++ch) {
        for (int sb = 0; sb < SUBBANDS; ++sb) {
            uint32_t alloc = (uint32_t)(nbits_per_sample & 0x0F);
            bw_putbits(bw, alloc, 4);
        }
    }

    /* Write scalefactors: 8 bits per subband per channel (simple quantized exponent) */
    for (int ch = 0; ch < channels; ++ch) {
        for (int sb = 0; sb < SUBBANDS; ++sb) {
            double sf = (ch == 0) ? sfL[sb] : sfR[sb];
            int sc = 0;
            if (sf > EPS) {
                double v = log10(sf + EPS);
                sc = (int)round((v + 3.0) / 6.0 * 255.0);
                if (sc < 0) sc = 0;
                if (sc > 255) sc = 255;
            }
            bw_putbits(bw, (uint32_t)sc, 8);
        }
    }

    /* Write quantized samples */
    for (int b = 0; b < SAMPLES_PER_SUBBAND; ++b) {
        for (int sb = 0; sb < SUBBANDS; ++sb) {
            double normL = (sfL[sb] > EPS) ? (subbandL[sb][b] / sfL[sb]) : 0.0;
            uint32_t qL = quantize_sample(normL, nbits_per_sample);
            bw_putbits(bw, qL, nbits_per_sample);
            if (channels == 2) {
                double normR = (sfR[sb] > EPS) ? (subbandR[sb][b] / sfR[sb]) : 0.0;
                uint32_t qR = quantize_sample(normR, nbits_per_sample);
                bw_putbits(bw, qR, nbits_per_sample);
            }
        }
    }

    return 0;
}

/* Write MPEG-1 Layer II header (4 bytes) */
static void write_mp2_header(FILE *f, int bitrate_kbps, int samplerate, int channels, int padding) {
    uint8_t header[4];
    int bitrate_index = find_bitrate_index(bitrate_kbps);
    int sampling_index = 0;
    for (int i = 0; i < 3; ++i) if (sampling_table_mpeg1[i] == samplerate) sampling_index = i;
    int channel_mode = (channels == 1) ? 3 : 0;
    uint32_t hdr = 0;
    hdr |= 0x7FF << 21;
    hdr |= (3 & 0x3) << 19;
    hdr |= (2 & 0x3) << 17;
    hdr |= (1 & 0x1) << 16;
    hdr |= (bitrate_index & 0xF) << 12;
    hdr |= (sampling_index & 0x3) << 10;
    hdr |= (padding & 0x1) << 9;
    hdr |= (0 & 0x1) << 8;
    hdr |= (channel_mode & 0x3) << 6;
    hdr |= (0 & 0x3) << 4;
    hdr |= (0 & 0x1) << 3;
    hdr |= (0 & 0x1) << 2;
    hdr |= (0 & 0x3);
    header[0] = (hdr >> 24) & 0xFF;
    header[1] = (hdr >> 16) & 0xFF;
    header[2] = (hdr >> 8) & 0xFF;
    header[3] = (hdr) & 0xFF;
    fwrite(header, 1, 4, f);
}

/* Main program */
int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "Usage: %s input.pcm samplerate channels bitrate_kbps output.mp2\n", argv[0]);
        fprintf(stderr, "Example: %s in.pcm 44100 2 192 out.mp2\n", argv[0]);
        return 1;
    }
    const char *infile = argv[1];
    int samplerate = atoi(argv[2]);
    int channels = atoi(argv[3]);
    int bitrate_kbps = atoi(argv[4]);
    const char *outfile = argv[5];

    FILE *fin = fopen(infile, "rb");
    if (!fin) { perror("fopen input"); return 1; }
    FILE *fout = fopen(outfile, "wb");
    if (!fout) { perror("fopen output"); fclose(fin); return 1; }

    double *left = (double*)malloc(sizeof(double) * SAMPLES_PER_FRAME);
    double *right = (double*)malloc(sizeof(double) * SAMPLES_PER_FRAME);
    if (!left || !right) { fprintf(stderr, "alloc fail\n"); fclose(fin); fclose(fout); return 1; }

    /* prepare Hann window */
    double window[SUBBANDS];
    build_hann_window(window);

    int frame_idx = 0;
    int prev_nbits = -1; /* unknown initially */

    while (1) {
        int ok = read_frame_pcm(fin, channels, left, right);
        if (!ok) break;
        frame_idx++;

        int padding = 0;
        int frame_length = compute_frame_length(bitrate_kbps, samplerate, padding);
        if (frame_length <= 4) frame_length = 4;

        /* initial heuristic for nbits_per_sample */
        double frame_duration = (double)SAMPLES_PER_FRAME / samplerate;
        int frame_bits = (int)round((bitrate_kbps * 1000.0) * frame_duration);
        int reserved_bits = 128 * 8;
        int available_bits = frame_bits - reserved_bits;
        if (available_bits < 0) available_bits = frame_bits / 2;
        int bits_per_subband_total = available_bits / (SUBBANDS * channels);
        if (bits_per_subband_total < 1) bits_per_subband_total = 1;
        int nbits_per_sample = bits_per_subband_total / SAMPLES_PER_SUBBAND;
        if (nbits_per_sample < 1) nbits_per_sample = 1;
        if (nbits_per_sample > MAX_QUANT_BITS) nbits_per_sample = MAX_QUANT_BITS;

        /* If we have a previous nbits, smooth changes to avoid abrupt jumps */
        if (prev_nbits > 0) {
            if (nbits_per_sample > prev_nbits + 1) nbits_per_sample = prev_nbits + 1;
            if (nbits_per_sample < prev_nbits - 1) nbits_per_sample = prev_nbits - 1;
        }

        /* Auto-trim loop: encode into tmp file and reduce nbits until payload fits */
        long payload_bytes = 0;
        FILE *tmp = NULL;
        int final_nbits = nbits_per_sample;
        int success = 0;
        for (int trial = 0; trial < 16; ++trial) {
            if (tmp) { fclose(tmp); tmp = NULL; }
            tmp = tmpfile();
            if (!tmp) { fprintf(stderr, "tmpfile failed\n"); break; }
            BitWriter tbw;
            bw_init(&tbw, tmp);

            if (encode_frame_with_nbits(&tbw, left, right, channels, final_nbits, window) != 0) {
                bw_flush(&tbw);
                fclose(tmp);
                tmp = NULL;
                break;
            }
            bw_flush(&tbw);
            long pos = ftell(tmp);
            if (pos < 0) { fclose(tmp); tmp = NULL; break; }
            payload_bytes = pos;
            long allowed_payload = frame_length - 4;

            fprintf(stderr, "Frame %d trial %d: nbits=%d payload=%ld allowed=%ld\n",
                    frame_idx, trial, final_nbits, payload_bytes, allowed_payload);

            if (payload_bytes <= allowed_payload) {
                success = 1;
                break;
            }

            /* reduce final_nbits conservatively */
            if (final_nbits > 1) final_nbits--;
            else break;
        }

        if (!tmp) {
            fprintf(stderr, "Failed to create temporary payload for frame %d\n", frame_idx);
            break;
        }

        if (!success) {
            fprintf(stderr, "Warning: frame %d payload (%ld) exceeds allowed (%d). Writing anyway.\n",
                    frame_idx, payload_bytes, frame_length - 4);
        }

        /* Write header then copy payload, then pad to frame_length */
        write_mp2_header(fout, bitrate_kbps, samplerate, channels, padding);

        rewind(tmp);
        size_t to_copy = (size_t)payload_bytes;
        static uint8_t copy_buf[4096];
        while (to_copy > 0) {
            size_t chunk = (to_copy > sizeof(copy_buf)) ? sizeof(copy_buf) : to_copy;
            size_t r = fread(copy_buf, 1, chunk, tmp);
            if (r == 0) break;
            fwrite(copy_buf, 1, r, fout);
            to_copy -= r;
        }
        fclose(tmp);
        tmp = NULL;

        long bytes_written_for_frame = 4 + payload_bytes;
        long padding_bytes = 0;
        if (bytes_written_for_frame < frame_length) {
            padding_bytes = frame_length - bytes_written_for_frame;
            static uint8_t zero_buf[1024];
            memset(zero_buf, 0, sizeof(zero_buf));
            while (padding_bytes > 0) {
                size_t w = (padding_bytes > (long)sizeof(zero_buf)) ? sizeof(zero_buf) : (size_t)padding_bytes;
                fwrite(zero_buf, 1, w, fout);
                padding_bytes -= w;
            }
            padding_bytes = frame_length - bytes_written_for_frame; /* original padding count */
        } else {
            padding_bytes = 0;
        }

        /* update prev_nbits with smoothing: allow only +/-1 change per frame */
        if (prev_nbits <= 0) prev_nbits = final_nbits;
        else {
            if (final_nbits > prev_nbits + 1) prev_nbits = prev_nbits + 1;
            else if (final_nbits < prev_nbits - 1) prev_nbits = prev_nbits - 1;
            else prev_nbits = final_nbits;
        }

        fprintf(stderr, "Frame %d written: frame_length=%d payload=%ld padding=%ld final_nbits=%d smoothed_nbits=%d\n",
                frame_idx, frame_length, payload_bytes, (long)(frame_length - (4 + payload_bytes) > 0 ? frame_length - (4 + payload_bytes) : 0),
                final_nbits, prev_nbits);
    }

    free(left); free(right);
    fclose(fin);
    fclose(fout);
    printf("Done. Output: %s (note: minimal encoder, see limitations)\n", outfile);
    return 0;
}
