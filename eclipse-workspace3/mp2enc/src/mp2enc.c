/*
 * mp2_encoder_minimal_auto_trim.c
 *
 * Minimal educational MPEG-1 Audio Layer II encoder (plain C, no external libs).
 * Patch:
 *  - Correct frame_length computation.
 *  - Diagnostic prints per frame (frame_length, payload_bytes, padding_bytes).
 *  - Automatic trimming: encode into a temporary buffer/file, measure size,
 *    and reduce nbits_per_sample if payload exceeds frame_length.
 *
 * Usage:
 *   ./mp2_encoder_minimal_auto_trim input.pcm samplerate channels bitrate_kbps output.mp2
 *
 * Notes:
 *  - This keeps the original simplified encoding logic but makes the output
 *    frame sizes compatible with the header and avoids huge over-padding.
 *  - Still not a full Layer II compliant encoder; this is a pragmatic patch.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

/* MPEG Layer II constants */
#define SAMPLES_PER_FRAME 1152
#define SUBBANDS 32
#define GRANULES 3   /* Layer II groups: 3 subframes per frame conceptually */
#define SAMPLES_PER_SUBBAND (SAMPLES_PER_FRAME / SUBBANDS) /* 36 */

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
    /* write nbits (<=32) MSB-first */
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

/* Tables: bitrate index and sampling frequency index for MPEG-1 */
static const int bitrate_table_mpeg1_layer2[16] = {
    0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0
};
/* sampling frequency table for MPEG-1 */
static const int sampling_table_mpeg1[4] = {44100, 48000, 32000, 0};

/* Helper: find bitrate index for given kbps (closest) */
static int find_bitrate_index(int kbps) {
    for (int i = 1; i < 15; ++i) {
        if (bitrate_table_mpeg1_layer2[i] == kbps) return i;
    }
    /* fallback: choose nearest */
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

/* Simple 32-point DCT (type II) for subband analysis approximation.
 * Input: 32 samples (double), output: 32 subband coefficients (double).
 * We will call this 36 times per frame to produce SUBBANDS x 36 matrix.
 */
static void dct32(const double *in, double *out) {
    const int N = 32;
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
        int16_t s;
        if (channels == 1) {
            if (fread(&s, 2, 1, f) != 1) {
                return 0;
            }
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
static int32_t quantize_sample(double sample, int nbits) {
    if (nbits <= 0) return 0;
    int32_t maxval = (1 << (nbits - 1)) - 1;
    int32_t minval = - (1 << (nbits - 1));
    int32_t q = (int32_t)round(sample * maxval);
    if (q > maxval) q = maxval;
    if (q < minval) q = minval;
    return q & ((1 << nbits) - 1); /* return nbits as unsigned for packing */
}

/* Encode frame into provided BitWriter using a fixed nbits_per_sample.
 * This variant does NOT compute nbits internally; caller decides nbits_per_sample.
 * Returns 0 on success.
 */
static int encode_frame_with_nbits(BitWriter *bw,
                                  double *left, double *right,
                                  int channels, int nbits_per_sample)
{
    /* 36 blocks of 32 samples: for block b, input samples are left[b*32 .. b*32+31] */
    double subbandL[SUBBANDS][SAMPLES_PER_SUBBAND];
    double subbandR[SUBBANDS][SAMPLES_PER_SUBBAND];

    double inbuf[SUBBANDS];
    double outbuf[SUBBANDS];

    /* For each block (36), compute DCT32 and store coefficients as subband samples */
    for (int b = 0; b < SAMPLES_PER_SUBBAND; ++b) {
        /* prepare 32-sample window for DCT: sample index base = b*32 */
        int base = b * SUBBANDS;
        for (int n = 0; n < SUBBANDS; ++n) {
            inbuf[n] = left[base + n];
        }
        dct32(inbuf, outbuf);
        for (int k = 0; k < SUBBANDS; ++k) subbandL[k][b] = outbuf[k];

        for (int n = 0; n < SUBBANDS; ++n) {
            inbuf[n] = right[base + n];
        }
        dct32(inbuf, outbuf);
        for (int k = 0; k < SUBBANDS; ++k) subbandR[k][b] = outbuf[k];
    }

    /* compute scalefactors (max abs per subband) */
    double sfL[SUBBANDS], sfR[SUBBANDS];
    for (int sb = 0; sb < SUBBANDS; ++sb) {
        double maxL = 1e-12, maxR = 1e-12;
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
            uint32_t alloc = (uint32_t)nbits_per_sample & 0x0F; /* 4 bits */
            bw_putbits(bw, alloc, 4);
        }
    }

    /* Write scalefactors: 8 bits per subband per channel (simple quantized exponent) */
    for (int ch = 0; ch < channels; ++ch) {
        for (int sb = 0; sb < SUBBANDS; ++sb) {
            double sf = (ch == 0) ? sfL[sb] : sfR[sb];
            /* map sf (0..max) to 0..255: use log scale */
            int sc = 0;
            if (sf > 1e-12) {
                double v = log10(sf + 1e-12);
                sc = (int)round((v + 3.0) / 6.0 * 255.0); /* map roughly */
                if (sc < 0) sc = 0;
                if (sc > 255) sc = 255;
            }
            bw_putbits(bw, (uint32_t)sc, 8);
        }
    }

    /* Now write quantized samples: for each subband, for each of 36 samples, quantize and write nbits_per_sample */
    for (int b = 0; b < SAMPLES_PER_SUBBAND; ++b) {
        for (int sb = 0; sb < SUBBANDS; ++sb) {
            /* left channel */
            double normL = (sfL[sb] > 1e-12) ? (subbandL[sb][b] / sfL[sb]) : 0.0;
            int32_t qL = quantize_sample(normL, nbits_per_sample);
            bw_putbits(bw, (uint32_t)qL, nbits_per_sample);
            if (channels == 2) {
                double normR = (sfR[sb] > 1e-12) ? (subbandR[sb][b] / sfR[sb]) : 0.0;
                int32_t qR = quantize_sample(normR, nbits_per_sample);
                bw_putbits(bw, (uint32_t)qR, nbits_per_sample);
            }
        }
    }

    return 0;
}

/* Wrapper that encodes a frame into a temporary file and returns payload byte count.
 * The temporary file is left open and positioned at end; caller should rewind/read as needed.
 * Returns payload bytes on success, -1 on error.
 */
static long encode_frame_to_temp(double *left, double *right, int channels, int nbits_per_sample) {
    FILE *tmp = tmpfile();
    if (!tmp) return -1;
    BitWriter tbw;
    bw_init(&tbw, tmp);

    if (encode_frame_with_nbits(&tbw, left, right, channels, nbits_per_sample) != 0) {
        bw_flush(&tbw);
        fclose(tmp);
        return -1;
    }
    bw_flush(&tbw);
    long pos = ftell(tmp);
    if (pos < 0) { fclose(tmp); return -1; }
    /* leave tmp open; caller will read from it by rewinding */
    /* Rewind to beginning so caller can copy payload */
    rewind(tmp);
    /* We return the file pointer as a long by encoding it into a platform-independent way:
     * Instead of returning the FILE*, we will return the payload size and keep the tmp FILE*
     * in a static global map is messy. Simpler: caller will call this function and immediately
     * use the tmp file by reading from it. To keep API simple, we instead return the payload size
     * and also return the FILE* via a pointer parameter. But to avoid changing many signatures,
     * we'll instead provide a second function below that does both encode and copy to output.
     */
    /* For now, we close tmp and reopen a new tmpfile to avoid leaking; but we need the payload.
     * Simpler approach: we will not use this function in main; instead main will create tmpfile,
     * call encode_frame_with_nbits directly on that tmp file. So this helper is unused.
     */
    fclose(tmp);
    return pos;
}

/* Write MPEG-1 Layer II header (4 bytes) to file stream f.
 * We compute bitrate_index and sampling_index and padding bit.
 */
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
    hdr |= (0 & 0x1) << 8; /* private bit */
    hdr |= (channel_mode & 0x3) << 6;
    hdr |= (0 & 0x3) << 4; /* mode extension */
    hdr |= (0 & 0x1) << 3; /* copyright */
    hdr |= (0 & 0x1) << 2; /* original */
    hdr |= (0 & 0x3);      /* emphasis */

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

    /* buffers for PCM */
    double *left = (double*)malloc(sizeof(double) * SAMPLES_PER_FRAME);
    double *right = (double*)malloc(sizeof(double) * SAMPLES_PER_FRAME);
    if (!left || !right) { fprintf(stderr, "alloc fail\n"); fclose(fin); fclose(fout); return 1; }

    /* read frames and encode */
    int frame_idx = 0;
    while (1) {
        int ok = read_frame_pcm(fin, channels, left, right);
        if (!ok) break;

        frame_idx++;

        /* compute padding bit (0 or 1) if needed; keep 0 for simplicity */
        int padding = 0;

        /* compute expected frame length in bytes from header fields */
        int frame_length = compute_frame_length(bitrate_kbps, samplerate, padding);
        if (frame_length <= 4) frame_length = 4; /* safety */

        /* Determine initial nbits_per_sample using previous simple heuristic */
        double frame_duration = (double)SAMPLES_PER_FRAME / samplerate;
        int frame_bits = (int)round((bitrate_kbps * 1000.0) * frame_duration);
        int reserved_bits = 128 * 8;
        int available_bits = frame_bits - reserved_bits;
        if (available_bits < 0) available_bits = frame_bits / 2;
        int bits_per_subband_total = available_bits / (SUBBANDS * channels);
        if (bits_per_subband_total < 1) bits_per_subband_total = 1;
        int nbits_per_sample = bits_per_subband_total / SAMPLES_PER_SUBBAND;
        if (nbits_per_sample < 1) nbits_per_sample = 1;
        if (nbits_per_sample > 16) nbits_per_sample = 16;

        /* We'll encode into a temporary file and measure payload size.
         * If payload (excluding 4-byte header) exceeds frame_length - 4,
         * reduce nbits_per_sample and retry until it fits or reaches 1.
         */
        long payload_bytes = 0;
        FILE *tmp = NULL;
        int final_nbits = nbits_per_sample;
        int success = 0;

        for (int trial = 0; trial < 16; ++trial) {
            /* create a fresh temporary file for each trial */
            if (tmp) { fclose(tmp); tmp = NULL; }
            tmp = tmpfile();
            if (!tmp) { fprintf(stderr, "tmpfile failed\n"); break; }
            BitWriter tbw;
            bw_init(&tbw, tmp);

            /* encode into tmp using current final_nbits */
            if (encode_frame_with_nbits(&tbw, left, right, channels, final_nbits) != 0) {
                bw_flush(&tbw);
                fclose(tmp);
                tmp = NULL;
                break;
            }
            bw_flush(&tbw);

            /* measure payload size */
            long pos = ftell(tmp);
            if (pos < 0) { fclose(tmp); tmp = NULL; break; }
            payload_bytes = pos; /* bytes of sideinfo+main data */
            long allowed_payload = frame_length - 4; /* header is 4 bytes */
            /* Diagnostic: print trial info */
            fprintf(stderr, "Frame %d trial %d: nbits=%d payload=%ld allowed=%ld\n",
                    frame_idx, trial, final_nbits, payload_bytes, allowed_payload);

            if (payload_bytes <= allowed_payload) {
                success = 1;
                break;
            }

            /* payload too large: reduce bits and retry */
            /* Heuristic: reduce nbits by 1 (more aggressive reduction possible) */
            if (final_nbits > 1) final_nbits--;
            else break;
        }

        if (!tmp) {
            fprintf(stderr, "Failed to create temporary payload for frame %d\n", frame_idx);
            break;
        }

        if (!success) {
            /* Even at nbits=1 we couldn't fit; we will still write header and payload but warn */
            fprintf(stderr, "Warning: frame %d payload (%ld) exceeds allowed (%d). Writing anyway.\n",
                    frame_idx, payload_bytes, frame_length - 4);
        }

        /* Write header to output */
        write_mp2_header(fout, bitrate_kbps, samplerate, channels, padding);

        /* Copy payload from tmp to output */
        rewind(tmp);
        size_t to_copy = payload_bytes;
        static uint8_t copy_buf[4096];
        while (to_copy > 0) {
            size_t chunk = (to_copy > sizeof(copy_buf)) ? sizeof(copy_buf) : to_copy;
            size_t r = fread(copy_buf, 1, chunk, tmp);
            if (r == 0) break;
            fwrite(copy_buf, 1, r, fout);
            to_copy -= r;
        }

        /* Close and remove tmp */
        fclose(tmp);
        tmp = NULL;

        /* After writing header+payload, pad to frame_length if needed */
        long bytes_written_for_frame = 4 + payload_bytes;
        if (bytes_written_for_frame < frame_length) {
            long pad_bytes = frame_length - bytes_written_for_frame;
            static uint8_t zero_buf[1024];
            memset(zero_buf, 0, sizeof(zero_buf));
            while (pad_bytes > 0) {
                size_t w = (pad_bytes > (long)sizeof(zero_buf)) ? sizeof(zero_buf) : (size_t)pad_bytes;
                fwrite(zero_buf, 1, w, fout);
                pad_bytes -= w;
            }
        }

        /* Diagnostic summary per frame */
        long final_payload = payload_bytes;
        long padding_bytes = (frame_length - (4 + final_payload) > 0) ? (frame_length - (4 + final_payload)) : 0;
        fprintf(stderr, "Frame %d written: frame_length=%d payload=%ld padding=%ld final_nbits=%d\n",
                frame_idx, frame_length, final_payload, padding_bytes, final_nbits);
    }

    /* cleanup */
    free(left); free(right);
    fclose(fin);
    fclose(fout);
    printf("Done. Output: %s (note: minimal encoder, see limitations)\n", outfile);
    return 0;
}
