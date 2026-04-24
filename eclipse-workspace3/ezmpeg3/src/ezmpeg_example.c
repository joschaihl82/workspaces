/*
 * ezmpeg_example_sigint.c
 *
 * Amalgamated ezMPEG encoder + V4L2 capture example with SIGINT handling.
 * Captures from /dev/video0 (YUYV) at requested 640x480@30, converts to RGB24,
 * resizes if necessary to encoder dimensions, and writes ezmpeg_capture.mpeg.
 *
 * High compression: q_scale = 20, gop_size = 60.
 *
 * Compile:
 *   gcc -o ezmpeg_example_sigint ezmpeg_example_sigint.c -lm
 *
 * Run:
 *   ./ezmpeg_example_sigint
 *
 * Press Ctrl+C to stop capture; the program will finalize and write the rest of the file.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>
#include <time.h>
#include <math.h>
#include <signal.h>

/* ---------------------------
   ezMPEG public header (amalgamated)
   --------------------------- */

typedef struct ezMPEGStream {
    char *outfile;
    FILE *out;
    int hsize;
    int vsize;
    int picture_rate;
    int gop_size;
    int dc_prev[3];
    double q_scale;

    int picture_count;
    int buffersize;
    int buffercount;
    char *buffer;
    int buf;
    int pos;

    short error_code;
    char error_msg[256];
} ezMPEGStream;

typedef struct Block {
    float a[64];
} Block;

typedef struct Macroblock {
    Block lum[4];
    Block chrom[2];
} Macroblock;

/* Prototypes (defined below) */
int ezMPEG_Init(ezMPEGStream *ms, const char *outfile, int hsize, int vsize, int picture_rate, int gop_size, int q_scale);
int ezMPEG_Start(ezMPEGStream *ms);
int ezMPEG_Add(ezMPEGStream *ms, unsigned char *picture);
int ezMPEG_Finalize(ezMPEGStream *ms);
void ezMPEG_Resize(ezMPEGStream *ms, unsigned char *outbild, unsigned char *inbild, int x, int y, int u, int v);
char *ezMPEG_GetLastError(ezMPEGStream *ms);

/* ---------------------------
   ezMPEG implementation (from provided source)
   --------------------------- */

#ifndef M_PI
#define M_PI    3.14159265358979323846
#endif

#define c(i) (((i) == 0) ? 0.3535534 : 0.5)

#define LUMINANCE 1
#define CHROMINANCE 2

int zigzag[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};
float intraquant[64] = {8.0,16.0,19.0,22.0,26.0,27.0,29.0,34.0,16.0,16.0,22.0,24.0,27.0,29.0,34.0,37.0,19.0,22.0,26.0,27.0,29.0,34.0,34.0,38.0,22.0,22.0,26.0,27.0,29.0,34.0,37.0,40.0,22.0,26.0,27.0,29.0,32.0,35.0,40.0,48.0,26.0,27.0,29.0,32.0,35.0,40.0,48.0,58.0,26.0,27.0,29.0,34.0,38.0,46.0,56.0,69.0,27.0,29.0,35.0,38.0,46.0,56.0,69.0,83.0};
float fcostable[32];

int macroblock_address_increment_code[36] = {0x0,0x1,0x3,0x2,0x3,0x2,0x3,0x2,0x7,0x6,0xB,0xA,0x9,0x8,0x7,0x6,0x17,0x16,0x15,0x14,0x13,0x12,0x23,0x22,0x21,0x20,0x1F,0x1E,0x1D,0x1C,0x1B,0x1A,0x19,0x18,0xF,0x8};
int macroblock_address_increment_length[36] = {0,1,3,3,4,4,5,5,7,7,8,8,8,8,8,8,10,10,10,10,10,10,11,11,11,11,11,11,11,11,11,11,11,11,11,11};

#define MACROBLOCK_STUFFING 34
#define MACROBLOCK_ESCAPE 35

int diff_dc_size_codes_lum[9] = {0x4,0x0,0x1,0x5,0x6,0xE,0x1E,0x3E,0x7E};
int diff_dc_size_length_lum[9] = {3,2,2,3,3,4,5,6,7};
int diff_dc_size_codes_chrom[9] = {0x0,0x1,0x2,0x6,0xE,0x1E,0x3E,0x7E,0xFE};
int diff_dc_size_length_chrom[9] = {2,2,2,3,4,5,6,7,8};

int diff_dc_add_codes_pos[9] = {0x0,0x1,0x2,0x4,0x8,0x10,0x20,0x40,0x80};
int diff_dc_add_codes_neg[9] = {0x0,0x0,0x1,0x3,0x7,0xF,0x1F,0x3F,0x7F};
int diff_dc_add_length[9] = {0,1,2,3,4,5,6,7,8};

int ac_codes_intra0[41] = {40,3,4,5,6,38,33,10,29,24,19,16,26,25,24,23,31,30,29,28,27,26,25,24,23,22,21,20,19,18,17,16,24,23,22,21,20,19,18,17,16};
int ac_length_intra0[41] = {0,2,4,5,7,8,8,10,12,12,12,12,13,13,13,13,14,14,14,14,14,14,14,14,14,14,14,14,14,14,14,14,15,15,15,15,15,15,15,15,15};

int ac_codes_intra1[19] = {18,3,6,37,12,27,22,21,31,30,29,28,27,26,25,19,18,17,16};
int ac_length_intra1[19] = {0,3,6,8,10,12,13,13,15,15,15,15,15,15,15,16,16,16,16};

int ac_codes_intra2[6] = {5,5,4,11,20,20};
int ac_length_intra2[6] = {0,4,7,10,12,13};

int ac_codes_intra3[5] = {4,7,36,28,19};
int ac_length_intra3[5] = {0,5,8,12,13};

int ac_codes_intra4[4] = {3,6,15,18};
int ac_length_intra4[4] = {0,5,10,12};

int ac_codes_intra5[4] = {3,7,9,18};
int ac_length_intra5[4] = {0,6,10,13};

int ac_codes_intra6[4] = {3,5,30,20};
int ac_length_intra6[4] = {0,6,12,16};

int ac_codes_intra7[3] = {2,4,21};
int ac_length_intra7[3] = {0,6,12};

int ac_codes_intra8[3] = {2,7,17};
int ac_length_intra8[3] = {0,7,12};

int ac_codes_intra9[3] = {2,5,17};
int ac_length_intra9[3] = {0,7,13};

int ac_codes_intra10[3] = {2,39,16};
int ac_length_intra10[3] = {0,8,13};

int ac_codes_intra11[3] = {2,35,26};
int ac_length_intra11[3] = {0,8,16};

int ac_codes_intra12[3] = {2,34,25};
int ac_length_intra12[3] = {0,8,16};

int ac_codes_intra13[3] = {2,32,24};
int ac_length_intra13[3] = {0,8,16};

int ac_codes_intra14[3] = {2,14,23};
int ac_length_intra14[3] = {0,10,16};

int ac_codes_intra15[3] = {2,13,22};
int ac_length_intra15[3] = {0,10,16};

int ac_codes_intra16[3] = {2,8,21};
int ac_length_intra16[3] = {0,10,16};

int ac_codes_intra17[2] = {1,31};
int ac_length_intra17[2] = {0,12};

int ac_codes_intra18[2] = {1,26};
int ac_length_intra18[2] = {0,12};

int ac_codes_intra19[2] = {1,25};
int ac_length_intra19[2] = {0,12};

int ac_codes_intra20[2] = {1,23};
int ac_length_intra20[2] = {0,12};

int ac_codes_intra21[2] = {1,22};
int ac_length_intra21[2] = {0,12};

int ac_codes_intra22[2] = {1,31};
int ac_length_intra22[2] = {0,13};

int ac_codes_intra23[2] = {1,30};
int ac_length_intra23[2] = {0,13};

int ac_codes_intra24[2] = {1,29};
int ac_length_intra24[2] = {0,13};

int ac_codes_intra25[2] = {1,28};
int ac_length_intra25[2] = {0,13};

int ac_codes_intra26[2] = {1,27};
int ac_length_intra26[2] = {0,13};

int ac_codes_intra27[2] = {1,31};
int ac_length_intra27[2] = {0,16};

int ac_codes_intra28[2] = {1,30};
int ac_length_intra28[2] = {0,16};

int ac_codes_intra29[2] = {1,29};
int ac_length_intra29[2] = {0,16};

int ac_codes_intra30[2] = {1,28};
int ac_length_intra30[2] = {0,16};

int ac_codes_intra31[2] = {1,27};
int ac_length_intra31[2] = {0,16};

int *ac_codes_intra[] = {
ac_codes_intra0,ac_codes_intra1,ac_codes_intra2,ac_codes_intra3,
ac_codes_intra4,ac_codes_intra5,ac_codes_intra6,ac_codes_intra7,
ac_codes_intra8,ac_codes_intra9,ac_codes_intra10,ac_codes_intra11,
ac_codes_intra12,ac_codes_intra13,ac_codes_intra14,ac_codes_intra15,
ac_codes_intra16,ac_codes_intra17,ac_codes_intra18,ac_codes_intra19,
ac_codes_intra20,ac_codes_intra21,ac_codes_intra22,ac_codes_intra23,
ac_codes_intra24,ac_codes_intra25,ac_codes_intra26,ac_codes_intra27,
ac_codes_intra28,ac_codes_intra29,ac_codes_intra30,ac_codes_intra31};

int *ac_length_intra[] = {
ac_length_intra0,ac_length_intra1,ac_length_intra2,ac_length_intra3,
ac_length_intra4,ac_length_intra5,ac_length_intra6,ac_length_intra7,
ac_length_intra8,ac_length_intra9,ac_length_intra10,ac_length_intra11,
ac_length_intra12,ac_length_intra13,ac_length_intra14,ac_length_intra15,
ac_length_intra16,ac_length_intra17,ac_length_intra18,ac_length_intra19,
ac_length_intra20,ac_length_intra21,ac_length_intra22,ac_length_intra23,
ac_length_intra24,ac_length_intra25,ac_length_intra26,ac_length_intra27,
ac_length_intra28,ac_length_intra29,ac_length_intra30,ac_length_intra31};

int ac_codes_special[2] = {2,1};
int ac_length_special[2] = {2,6};

#define BLOCK_EOB 0
#define BLOCK_ESCAPE 1

/* Forward declarations for internal functions used by encoder */
void ezMPEG_InitBitBuffer(ezMPEGStream *ms);
void ezMPEG_ByteAlign(ezMPEGStream *ms);
int ezMPEG_WriteBits(ezMPEGStream *ms, unsigned int value, int length);
void ezMPEG_WriteSequenceHeader(ezMPEGStream *ms);
void ezMPEG_WriteGOPHeader(ezMPEGStream *ms);
void ezMPEG_WritePictureHeader(ezMPEGStream *ms);
Macroblock ezMPEG_GetMacroblock(ezMPEGStream *ms, unsigned char *picture, int number);
Macroblock ezMPEG_QuantizeMacroblock(ezMPEGStream *ms, Macroblock mb);
void ezMPEG_WriteMacroblock(ezMPEGStream *ms, Macroblock mb);
float ezMPEG_1DFDCT(float *v, int i);
void ezMPEG_EncodeDC(ezMPEGStream *ms, int dc_diff, int type);
void ezMPEG_EncodeAC(ezMPEGStream *ms, int runlength, int level);
void ezMPEG_FlushBuffer(ezMPEGStream *ms);
void ezMPEG_SetError(ezMPEGStream *ms, const char *error_msg);

/* Implementation (copied from provided source) */

int ezMPEG_Init(ezMPEGStream *ms, const char *outfile, int hsize, int vsize, int picture_rate, int gop_size, int q_scale)
{
    int i, j;

    if(ms == NULL)
        return 0;

    if(outfile == NULL) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Please specify an output filename");
        return 0;
    }

    if(hsize < 16 || hsize > 768) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Horizontal size should be between 16 and 768");
        return 0;
    }

    if(vsize < 16 || vsize > 576) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Vertical size should be between 16 and 576");
        return 0;
    }

    if(picture_rate != 25) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Picture rate should be 25 (for now)");
        return 0;
    }

    if(gop_size == 0) {
        ezMPEG_SetError(ms, "ezMPEG_Init: GOP size should be 1 or greater");
        return 0;
    }

    if(q_scale < 1 || q_scale > 31) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Quantizer scale should be between 1 and 31");
        return 0;
    }

    ms->outfile = (char *)malloc((strlen(outfile) + 1) * sizeof(char));
    if(!ms->outfile) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Couldn't allocate enough memory");
        return 0;
    }
    strcpy(ms->outfile, outfile);
    ms->hsize = hsize / 16;
    ms->vsize = vsize / 16;
    ms->picture_rate = picture_rate;
    ms->gop_size = gop_size;
    ms->dc_prev[0] = 128;
    ms->dc_prev[1] = 128;
    ms->dc_prev[2] = 128;
    ms->q_scale = (float)q_scale;

    ms->picture_count = 0;
    ms->buffersize = 8192;
    ms->buffercount = 0;
    ms->buffer = (char *)malloc(ms->buffersize * sizeof(char));
    if(!ms->buffer) {
        ezMPEG_SetError(ms, "ezMPEG_Init: Couldn't allocate enough memory");
        return 0;
    }

    ms->error_code = 0;
    strcpy(ms->error_msg, "");

    for(i = 0; i < 8; i++) {
        for(j = 0; j < 4; j++) {
            if((i % 2))
                fcostable[i * 4 + j] = cos((M_PI * (2.0 * (float)j + 1.0) / 16.0) + (M_PI * (float)((i - 1) / 2) * (2.0 * (float)j + 1.0) / 8.0));
            else
                fcostable[i * 4 + j] = cos(M_PI * (float)(i / 2) * (2.0 * (float)j + 1.0) / 8.0);
        }
    }

    return 1;
}

int ezMPEG_Start(ezMPEGStream *ms)
{
    if(ms == NULL)
        return 0;

    ms->out = fopen(ms->outfile, "wb");
    if(ms->out == NULL) {
        ezMPEG_SetError(ms, "ezMPEG_Start: Couldn't open output file");
        return 0;
    }

    ezMPEG_InitBitBuffer(ms);
    ezMPEG_WriteSequenceHeader(ms);

    if(ms->error_code)
        return 0;

    return 1;
}

void ezMPEG_WriteSequenceHeader(ezMPEGStream *ms)
{
    ezMPEG_ByteAlign(ms);

    ezMPEG_WriteBits(ms, 0x1B3, 32);
    ezMPEG_WriteBits(ms, ms->hsize & 0xFF, 8);
    ezMPEG_WriteBits(ms, (ms->hsize >> 8) & 0xF, 4);
    ezMPEG_WriteBits(ms, ms->vsize & 0xFF, 8);
    ezMPEG_WriteBits(ms, (ms->vsize >> 8) & 0xF, 4);
    ezMPEG_WriteBits(ms, 1, 4);
    ezMPEG_WriteBits(ms, 3, 4);

    ezMPEG_WriteBits(ms, 0xFFFF, 16);
    ezMPEG_WriteBits(ms, 0x3, 2);

    ezMPEG_WriteBits(ms, 1, 1);
    ezMPEG_WriteBits(ms, 20, 10);
    ezMPEG_WriteBits(ms, 1, 1);
    ezMPEG_WriteBits(ms, 0, 1);
    ezMPEG_WriteBits(ms, 0, 1);

    if(ms->error_code)
        strcpy(ms->error_msg, "ezMPEG_WriteSequenceHeader: Couldn't write sequence header");

    return;
}

void ezMPEG_InitBitBuffer(ezMPEGStream *ms)
{
    ezMPEG_WriteBits(ms, 0, -1);
    return;
}

void ezMPEG_ByteAlign(ezMPEGStream *ms)
{
    ezMPEG_WriteBits(ms, 0, -2);
    return;
}

int ezMPEG_WriteBits(ezMPEGStream *ms, unsigned int value, int length)
{
    int temp;

    if(length == -1) {
        ms->buf = 0;
        ms->pos = 0;
        return 1;
    }
    if(length == -2) {
        if(ms->pos == 0)
            return 1;
        length = 8 - ms->pos;
        value = 0;
    }

    do {
        if(length >= 8) {
            temp = value >> ((length - 8) + ms->pos);
            ms->buf += temp;
            ms->buffer[ms->buffercount++] = ms->buf;
            length -= (8 - ms->pos);
            ms->pos = 0;
            ms->buf = 0;
        }
        else {
            if(length + ms->pos < 8) {
                temp = value << (8 - length);
                temp = temp & 0xFF;
                temp = temp >> ms->pos;
                ms->buf += temp;
                ms->pos += length;
                length = 0;
            }
            else {
                temp = value << (8 - length);
                temp = temp & 0xFF;
                temp = temp >> ms->pos;
                ms->buf += temp;
                ms->buffer[ms->buffercount++] = ms->buf;
                length -= (8 - ms->pos);
                ms->buf = 0;
                ms->pos = 0;
            }
        }

        if(ms->buffercount >= ms->buffersize) {
            if(fwrite(ms->buffer, ms->buffercount, 1, ms->out) < 1) {
                ezMPEG_SetError(ms, "ezMPEG_WriteBits: Couldn't write buffer to file");
                return 0;
            }
            ms->buffercount = 0;
        }
    }while(length != 0);

    return 1;
}

int ezMPEG_Add(ezMPEGStream *ms, unsigned char *picture)
{
    int m;
    Macroblock mb;

    if(ms->picture_count % ms->gop_size == 0)
        ezMPEG_WriteGOPHeader(ms);

    ezMPEG_WritePictureHeader(ms);

    for(m = 0; m < ms->hsize * ms->vsize; m++) {
        mb = ezMPEG_GetMacroblock(ms, picture, m);
        mb = ezMPEG_QuantizeMacroblock(ms, mb);
        ezMPEG_WriteMacroblock(ms, mb);
    }

    ms->picture_count++;

    if(ms->error_code)
        return 0;

    return 1;
}

void ezMPEG_WriteMacroblock(ezMPEGStream *ms, Macroblock mb)
{
    int j, k, run, level, dc_diff;

    ezMPEG_WriteBits(ms, macroblock_address_increment_code[1], macroblock_address_increment_length[1]);

    if(ms->q_scale != 1.0) {
        ezMPEG_WriteBits(ms, 1, 2);
        ezMPEG_WriteBits(ms, (int)ms->q_scale, 5);
    }
    else
        ezMPEG_WriteBits(ms, 1, 1);

    for(j = 0; j < 4; j++) {
        mb.lum[j].a[0] += (mb.lum[j].a[0] > 0.0) ? 0.5 : -0.5;
        dc_diff = (int)mb.lum[j].a[0] - ms->dc_prev[0];

        ezMPEG_EncodeDC(ms, dc_diff, LUMINANCE);
        ms->dc_prev[0] += dc_diff;

        run = 0;
        level = 0;

        for(k = 1; k < 64; k++) {
            mb.lum[j].a[zigzag[k]] += (mb.lum[j].a[zigzag[k]] > 0.0) ? 0.5 : -0.5;
            level = (int)mb.lum[j].a[zigzag[k]];
            if(level != 0) {
                ezMPEG_EncodeAC(ms, run, level);
                run = 0;
            }
            else
                run++;
        }
        ezMPEG_WriteBits(ms, ac_codes_special[BLOCK_EOB], ac_length_special[BLOCK_EOB]);
    }

    mb.chrom[0].a[0] += (mb.chrom[0].a[0] > 0.0) ? 0.5 : -0.5;
    dc_diff = (int)mb.chrom[0].a[0] - ms->dc_prev[1];

    ezMPEG_EncodeDC(ms, dc_diff, CHROMINANCE);
    ms->dc_prev[1] += dc_diff;

    run = 0;
    level = 0;
    for(k = 1; k < 64; k++) {
        mb.chrom[0].a[zigzag[k]] += (mb.chrom[0].a[zigzag[k]] > 0.0) ? 0.5 : -0.5;
        level = (int)mb.chrom[0].a[zigzag[k]];
        if(level != 0) {
            ezMPEG_EncodeAC(ms, run, level);
            run = 0;
        }
        else
            run++;
    }
    ezMPEG_WriteBits(ms, ac_codes_special[BLOCK_EOB], ac_length_special[BLOCK_EOB]);

    mb.chrom[1].a[0] += (mb.chrom[1].a[0] > 0.0) ? 0.5 : -0.5;
    dc_diff = (int)mb.chrom[1].a[0] - ms->dc_prev[2];

    ezMPEG_EncodeDC(ms, dc_diff, CHROMINANCE);
    ms->dc_prev[2] += dc_diff;

    run = 0;
    level = 0;
    for(k = 1; k < 64; k++) {
        mb.chrom[1].a[zigzag[k]] += (mb.chrom[1].a[zigzag[k]] > 0.0) ? 0.5 : -0.5;
        level = (int)mb.chrom[1].a[zigzag[k]];
        if(level != 0) {
            ezMPEG_EncodeAC(ms, run, level);
            run = 0;
        }
        else
            run++;
    }
    ezMPEG_WriteBits(ms, ac_codes_special[BLOCK_EOB], ac_length_special[BLOCK_EOB]);

    return;
}

void ezMPEG_WriteGOPHeader(ezMPEGStream *ms)
{
    ezMPEG_ByteAlign(ms);

    ezMPEG_WriteBits(ms, 0x1B8, 32);
    ezMPEG_WriteBits(ms, 0, 1);
    ezMPEG_WriteBits(ms, ((ms->picture_count / ms->picture_rate) / 60) / 24, 5);
    ezMPEG_WriteBits(ms, ((ms->picture_count / ms->picture_rate) / 60) % 24, 6);
    ezMPEG_WriteBits(ms, 1, 1);
    ezMPEG_WriteBits(ms, (ms->picture_count / ms->picture_rate) % 60, 6);
    ezMPEG_WriteBits(ms, ms->picture_count % ms->picture_rate, 6);
    ezMPEG_WriteBits(ms, 1, 1);
    ezMPEG_WriteBits(ms, 0, 1);

    if(ms->error_code)
        ezMPEG_SetError(ms, "ezMPEG_WriteGOPHeader: Couldn't write GOP header");

    return;
}

void ezMPEG_WritePictureHeader(ezMPEGStream *ms)
{
    ezMPEG_ByteAlign(ms);
    ezMPEG_WriteBits(ms, 0x100, 32);

    ezMPEG_WriteBits(ms, ms->picture_count % ms->gop_size, 10);

    ezMPEG_WriteBits(ms, 1, 3);
    ezMPEG_WriteBits(ms, 0, 16);

    ezMPEG_WriteBits(ms, 0, 1);

    ezMPEG_ByteAlign(ms);
    ezMPEG_WriteBits(ms, 0x101, 32);

    ezMPEG_WriteBits(ms, (int)ms->q_scale, 5);

    ezMPEG_WriteBits(ms, 0, 1);

    ms->dc_prev[0] = 128;
    ms->dc_prev[1] = 128;
    ms->dc_prev[2] = 128;

    if(ms->error_code)
        ezMPEG_SetError(ms, "ezMPEG_WritePictureHeader: Couldn't write picture header");

    return;
}

Macroblock ezMPEG_GetMacroblock(ezMPEGStream *ms, unsigned char *picture, int number)
{
    int i, j, k, l, m;
    int mb_r[64], mb_g[64], mb_b[64];
    int offset;
    Macroblock mb;

    i = number / ms->hsize;
    j = number % ms->hsize;
    offset = 3 * ms->hsize * 16;

    m = 0;
    for(k = i * 16; k < i * 16 + 8; k++) {
        for(l = j * 16 * 3; l < j * 16 * 3 + 24; l += 3) {
            mb.lum[0].a[m] = 0.299 * (float)picture[k * offset + l] + 0.587 * (float)picture[k * offset + l + 1] + 0.114 * (float)picture[k * offset + l + 2];

            mb_r[m] = picture[k * offset + l];
            mb_g[m] = picture[k * offset + l + 1];
            mb_b[m] = picture[k * offset + l + 2];

            m++;
        }
    }

    m = 0;
    for(k = i * 16; k < i * 16 + 8; k++) {
        for(l = j * 16 * 3 + 24; l < j * 16 * 3 + 48; l += 3) {
            mb.lum[1].a[m] = 0.299 * (float)picture[k * offset + l] + 0.587 * (float)picture[k * offset + l + 1] + 0.114 * (float)picture[k * offset + l + 2];

            mb_r[m] += picture[k * offset + l];
            mb_g[m] += picture[k * offset + l + 1];
            mb_b[m] += picture[k * offset + l + 2];

            m++;
        }
    }

    m = 0;
    for(k = i * 16 + 8; k < (i + 1) * 16; k++) {
        for(l = j * 16 * 3; l < j * 16 * 3 + 24; l += 3) {
            mb.lum[2].a[m] = 0.299 * (float)picture[k * offset + l] + 0.587 * (float)picture[k * offset + l + 1] + 0.114 * (float)picture[k * offset + l + 2];

            mb_r[m] += picture[k * offset + l];
            mb_g[m] += picture[k * offset + l + 1];
            mb_b[m] += picture[k * offset + l + 2];

            m++;
        }
    }

    m = 0;
    for(k = i * 16 + 8; k < (i + 1) * 16; k++) {
        for(l = j * 16 * 3 + 24; l < j * 16 * 3 + 48; l += 3) {
            mb.lum[3].a[m] = 0.299 * (float)picture[k * offset + l] + 0.587 * (float)picture[k * offset + l + 1] + 0.114 * (float)picture[k * offset + l + 2];

            mb_r[m] += picture[k * offset + l];
            mb_g[m] += picture[k * offset + l + 1];
            mb_b[m] += picture[k * offset + l + 2];

            m++;
        }
    }

    for(m = 0; m < 64; m++) {
        mb.chrom[0].a[m] = -0.1687 * (float)mb_r[m] * 0.25 - 0.3313 * (float)mb_g[m] * 0.25 + 0.5 * (float)mb_b[m] * 0.25 + 128.0;
        mb.chrom[1].a[m] = 0.5 * (float)mb_r[m] * 0.25 - 0.4187 * (float)mb_g[m] * 0.25 - 0.0813 * (float)mb_b[m] * 0.25 + 128.0;
    }

    return mb;
}

Macroblock ezMPEG_QuantizeMacroblock(ezMPEGStream *ms, Macroblock mb)
{
    int i, j, l, p;
    float w[8];
    Macroblock tempmb;

    for(l = 0; l < 4; l++) {
        for(i = 0; i < 8; i++) {
            for(j = 0; j < 8; j++) {

                for(p = 0; p < 8; p++) {
                        w[p] = ezMPEG_1DFDCT(&mb.lum[l].a[p * 8], j);
                }

                tempmb.lum[l].a[i * 8 + j] = ezMPEG_1DFDCT(w, i) * c(i) * c(j);

                if(i == 0 && j == 0)
                    tempmb.lum[l].a[i * 8 + j] /= 8.0;
                else
                    tempmb.lum[l].a[i * 8 + j] *= 8.0 / (ms->q_scale * intraquant[i * 8 + j]);
            }
        }
    }

    for(l = 0; l < 2; l++) {
        for(i = 0; i < 8; i++) {
            for(j = 0; j < 8; j++) {

                for(p = 0; p < 8; p++) {
                    w[p] = ezMPEG_1DFDCT(&mb.chrom[l].a[p * 8], j);
                }

                tempmb.chrom[l].a[i * 8 + j] = ezMPEG_1DFDCT(w, i) * c(i) * c(j);

                if(i == 0 && j == 0)
                    tempmb.chrom[l].a[i * 8 + j] /= 8.0;
                else
                    tempmb.chrom[l].a[i * 8 + j] *= 8.0 / (ms->q_scale * intraquant[i * 8 + j]);
            }
        }
    }

    return tempmb;
}

float ezMPEG_1DFDCT(float *v, int i)
{
    int n;
    float temp;

    temp = 0.0;
    if((i % 2)) {
        for(n = 0; n < 4; n++)
            temp += (v[n] - v[7 - n]) * fcostable[i * 4 + n];
    }
    else {
        for(n = 0; n < 4; n++)
            temp += (v[n] + v[7 - n]) * fcostable[i * 4 + n];
    }

    return temp;
}

void ezMPEG_EncodeAC(ezMPEGStream *ms, int runlength, int level)
{
    int level_abs;

    level_abs = level < 0 ? -level : level;

    if((level_abs > ac_codes_intra[runlength][0]) || runlength > 31) {

        ezMPEG_WriteBits(ms, ac_codes_special[BLOCK_ESCAPE], ac_length_special[BLOCK_ESCAPE]);

        ezMPEG_WriteBits(ms, runlength, 6);

        if(level > 0) {
            if(level >= 1 && level < 128)
                ezMPEG_WriteBits(ms, level, 8);
            else
                ezMPEG_WriteBits(ms, level, 16);
        }
        else {
            if(level <= -1 && level > -128) {
                ezMPEG_WriteBits(ms, 256 + level, 8);
            }
            else {
                ezMPEG_WriteBits(ms, 32896 + (level + 128), 16);
            }
        }
     }
     else {
        ezMPEG_WriteBits(ms, ac_codes_intra[runlength][level_abs], ac_length_intra[runlength][level_abs]);

        if(level < 0.0) {
            ezMPEG_WriteBits(ms, 1, 1);
        }
        else {
            ezMPEG_WriteBits(ms, 0, 1);
        }
    }

    if(ms->error_code)
        ezMPEG_SetError(ms, "ezMPEG_EncodeAC: Couldn't write ac codes");

    return;
}

void ezMPEG_EncodeDC(ezMPEGStream *ms, int dc_diff, int type)
{
    int dc_diff_abs;
    int code = 0, length = 0;

    dc_diff_abs = dc_diff < 0 ? -dc_diff : dc_diff;

    if(type == LUMINANCE) {
        if(dc_diff_abs == 0) {
            code   = diff_dc_size_codes_lum[0];
            length = diff_dc_size_length_lum[0];
        }
        else if(dc_diff_abs == 1) {
            code   = diff_dc_size_codes_lum[1];
            length = diff_dc_size_length_lum[1];
        }
        else if(dc_diff_abs >= 2 && dc_diff_abs <= 3) {
            code   = diff_dc_size_codes_lum[2];
            length = diff_dc_size_length_lum[2];
        }
        else if(dc_diff_abs >= 4 && dc_diff_abs <= 7) {
            code   = diff_dc_size_codes_lum[3];
            length = diff_dc_size_length_lum[3];
        }
        else if(dc_diff_abs >= 8 && dc_diff_abs <= 15) {
            code   = diff_dc_size_codes_lum[4];
            length = diff_dc_size_length_lum[4];
        }
        else if(dc_diff_abs >= 16 && dc_diff_abs <= 31) {
            code   = diff_dc_size_codes_lum[5];
            length = diff_dc_size_length_lum[5];
        }
        else if(dc_diff_abs >= 32 && dc_diff_abs <= 63) {
            code   = diff_dc_size_codes_lum[6];
            length = diff_dc_size_length_lum[6];
        }
        else if(dc_diff_abs >= 64 && dc_diff_abs <= 127) {
            code   = diff_dc_size_codes_lum[7];
            length = diff_dc_size_length_lum[7];
        }
        else if(dc_diff_abs >= 128 && dc_diff_abs <= 255) {
            code   = diff_dc_size_codes_lum[8];
            length = diff_dc_size_length_lum[8];
        }
        else {
            ezMPEG_SetError(ms, "ezMPEG_EncodeDC: FATAL! absolute dc difference > 255 (Luminance)");
        }
    }
    else if(type == CHROMINANCE) {
        if(dc_diff_abs == 0) {
            code   = diff_dc_size_codes_chrom[0];
            length = diff_dc_size_length_chrom[0];
        }
        else if(dc_diff_abs == 1) {
            code   = diff_dc_size_codes_chrom[1];
            length = diff_dc_size_length_chrom[1];
        }
        else if(dc_diff_abs >= 2 && dc_diff_abs <= 3) {
            code   = diff_dc_size_codes_chrom[2];
            length = diff_dc_size_length_chrom[2];
        }
        else if(dc_diff_abs >= 4 && dc_diff_abs <= 7) {
            code   = diff_dc_size_codes_chrom[3];
            length = diff_dc_size_length_chrom[3];
        }
        else if(dc_diff_abs >= 8 && dc_diff_abs <= 15) {
            code   = diff_dc_size_codes_chrom[4];
            length = diff_dc_size_length_chrom[4];
        }
        else if(dc_diff_abs >= 16 && dc_diff_abs <= 31) {
            code   = diff_dc_size_codes_chrom[5];
            length = diff_dc_size_length_chrom[5];
        }
        else if(dc_diff_abs >= 32 && dc_diff_abs <= 63) {
            code   = diff_dc_size_codes_chrom[6];
            length = diff_dc_size_length_chrom[6];
        }
        else if(dc_diff_abs >= 64 && dc_diff_abs <= 127) {
            code   = diff_dc_size_codes_chrom[7];
            length = diff_dc_size_length_chrom[7];
        }
        else if(dc_diff_abs >= 128 && dc_diff_abs <= 255) {
            code   = diff_dc_size_codes_chrom[8];
            length = diff_dc_size_length_chrom[8];
        }
        else {
            ezMPEG_SetError(ms, "ezMPEG_EncodeDC: FATAL! absolute dc difference > 255 (Chrominance)");
        }
    }
    else {
        ezMPEG_SetError(ms, "ezMPEG_EncodeDC: FATAL! Unknown coefficient type");
    }

    ezMPEG_WriteBits(ms, code, length);

    if(dc_diff == 0) {
        return;
    }

    if(dc_diff < 0)
        ezMPEG_WriteBits(ms, 0, 1);
    else
        ezMPEG_WriteBits(ms, 1, 1);

    if(dc_diff_abs == 1)
        return;

    if(dc_diff > 0) {
        if(dc_diff_abs >= 2 && dc_diff_abs <= 3) {
            code = dc_diff_abs - 2;
            length = diff_dc_add_length[2] - 1;
        }
        else if(dc_diff_abs >= 4 && dc_diff_abs <= 7) {
            code = dc_diff_abs - 4;
            length = diff_dc_add_length[3] - 1;
        }
        else if(dc_diff_abs >= 8 && dc_diff_abs <= 15) {
            code = dc_diff_abs - 8;
            length = diff_dc_add_length[4] - 1;
        }
        else if(dc_diff_abs >= 16 && dc_diff_abs <= 31) {
            code = dc_diff_abs - 16;
            length = diff_dc_add_length[5] - 1;
        }
        else if(dc_diff_abs >= 32 && dc_diff_abs <= 63) {
            code = dc_diff_abs - 32;
            length = diff_dc_add_length[6] -1;
        }
        else if(dc_diff_abs >= 64 && dc_diff_abs <= 127) {
            code = dc_diff_abs - 64;
            length = diff_dc_add_length[7] - 1;
        }
        else if(dc_diff_abs >= 128 && dc_diff_abs <= 255) {
            code = dc_diff_abs - 128;
            length = diff_dc_add_length[8] - 1;
        }
        else {
            ezMPEG_SetError(ms, "ezMPEG_EncodeDC: FATAL! dc difference > 255");
        }
    }
    else {
        if(dc_diff_abs >= 2 && dc_diff_abs <= 3) {
            code = 3 - dc_diff_abs;
            length = diff_dc_add_length[2] - 1;
        }
        else if(dc_diff_abs >= 4 && dc_diff_abs <= 7) {
            code = 7 - dc_diff_abs;
            length = diff_dc_add_length[3] - 1;
        }
        else if(dc_diff_abs >= 8 && dc_diff_abs <= 15) {
            code = 15 - dc_diff_abs;
            length = diff_dc_add_length[4] - 1;
        }
        else if(dc_diff_abs >= 16 && dc_diff_abs <= 31) {
            code = 31 - dc_diff_abs;
            length = diff_dc_add_length[5] - 1;
        }
        else if(dc_diff_abs >= 32 && dc_diff_abs <= 63) {
            code = 63 - dc_diff_abs;
            length = diff_dc_add_length[6] -1;
        }
        else if(dc_diff_abs >= 64 && dc_diff_abs <= 127) {
            code = 127 - dc_diff_abs;
            length = diff_dc_add_length[7] - 1;
        }
        else if(dc_diff_abs >= 128 && dc_diff_abs <= 255) {
            code = 255 - dc_diff_abs;
            length = diff_dc_add_length[8] - 1;
        }
        else {
            ezMPEG_SetError(ms, "ezMPEG_EncodeDC: FATAL! dc difference < -255");
        }
    }

    ezMPEG_WriteBits(ms, code, length);

    return;
}

int ezMPEG_Finalize(ezMPEGStream *ms)
{
    ezMPEG_ByteAlign(ms);
    ezMPEG_WriteBits(ms, 0x01B7, 32);

    ezMPEG_FlushBuffer(ms);

    fclose(ms->out);

    free(ms->outfile);
    free(ms->buffer);

    if(ms->error_code)
        return 0;

    return 1;
}

void ezMPEG_FlushBuffer(ezMPEGStream *ms)
{
    if(fwrite(ms->buffer, ms->buffercount, 1, ms->out) < 1)
        ezMPEG_SetError(ms, "ezMPEG_FlushBuffer: Couldn't write buffer to file");

    ms->buffercount = 0;

    return;
}

void ezMPEG_SetError(ezMPEGStream *ms, const char *error_msg)
{
    if(ms != NULL && error_msg != NULL) {
        ms->error_code = 1;
        strcpy(ms->error_msg, error_msg);
    }

    return;
}

char *ezMPEG_GetLastError(ezMPEGStream *ms)
{
    ms->error_code = 0;
    return ms->error_msg;
}

void ezMPEG_Resize(ezMPEGStream *ms, unsigned char *outbild, unsigned char *inbild, int x, int y, int u, int v)
{
    float hor, ver;
    int a, b, c, d, e, f, g, h;

    if(outbild == NULL || inbild == NULL)
        ezMPEG_SetError(ms, "ezMPEG_Resize: Nullpointer");

    if(x <= 0 || y <= 0 || u <= 0 || v <= 0)
        ezMPEG_SetError(ms, "ezMPEG_Resize: Dimensions must be greater than 0");

    if(ms->error_code)
        return;

    hor = (float)u / (float)x;
    ver = (float)v / (float)y;

    c = y;
    d = x;

    if(ver > 1.0) {
        c = v;
    }
    if(hor > 1.0) {
        d = u;
    }

    for(a = 0; a < c; a++) {
        for(b = 0; b < d; b++) {
            if(ver > 1.0) {
                e = a * u;
                g = (int)((float)a / ver) * x;
            }
            else {
                e = (int)((float)a * ver) * u;
                g = a * x;
            }

            if(hor > 1.0) {
                f = b;
                h = (int)((float)b / hor);
            }
            else {
                f = (int)((float)b * hor);
                h = b;
            }

            outbild[e * 3 + f * 3] = inbild[g * 3 + h * 3];
            outbild[e * 3 + f * 3 + 1] = inbild[g * 3 + h * 3 + 1];
            outbild[e * 3 + f * 3 + 2] = inbild[g * 3 + h * 3 + 2];
        }
    }

    return;
}

/* ---------------------------
   V4L2 capture + glue code with SIGINT handling
   --------------------------- */

#define DEVICE        "/dev/video0"
#define REQ_WIDTH     640
#define REQ_HEIGHT    480
#define REQ_FPS_NUM   30
#define REQ_FPS_DEN   1
#define FRAME_COUNT   0   /* 0 means run until Ctrl+C */
#define CLEAR(x) memset(&(x), 0, sizeof(x))

struct buffer {
    void *start;
    size_t length;
};

static volatile sig_atomic_t stop_requested = 0;

static void handle_sigint(int sig)
{
    (void)sig;
    stop_requested = 1;
}

/* Safe ioctl wrapper */
static int xioctl(int fd, int request, void *arg)
{
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

/* Convert YUYV (YUY2) to RGB24 for given width/height */
static void yuyv_to_rgb24(unsigned char *yuyv, unsigned char *rgb, int width, int height)
{
    int i, j;
    unsigned char *p = yuyv;
    unsigned char *q = rgb;

    for (i = 0; i < height; i++) {
        for (j = 0; j < width; j += 2) {
            int y0 = p[0];
            int u  = p[1];
            int y1 = p[2];
            int v  = p[3];
            int r, g, b;

            r = (int)(y0 + 1.402 * (v - 128));
            g = (int)(y0 - 0.344136 * (u - 128) - 0.714136 * (v - 128));
            b = (int)(y0 + 1.772 * (u - 128));
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            q[0] = (unsigned char)r;
            q[1] = (unsigned char)g;
            q[2] = (unsigned char)b;

            r = (int)(y1 + 1.402 * (v - 128));
            g = (int)(y1 - 0.344136 * (u - 128) - 0.714136 * (v - 128));
            b = (int)(y1 + 1.772 * (u - 128));
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            q[3] = (unsigned char)r;
            q[4] = (unsigned char)g;
            q[5] = (unsigned char)b;

            p += 4;
            q += 6;
        }
    }
}

int main(int argc, char *argv[])
{
    int fd = -1;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    enum v4l2_buf_type type;
    struct buffer *buffers = NULL;
    unsigned int n_buffers;
    fd_set fds;
    struct timeval tv;
    int r, i;
    ezMPEGStream ms;
    unsigned char *rgb_frame_final = NULL;
    unsigned char *rgb_frame_cam = NULL;
    const char *outfile = "ezmpeg_capture.mpeg";
    int requested_qscale = 20; /* high compression */
    int requested_gop = 60;    /* larger GOP for more compression */

    /* Install SIGINT handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    /* Open device */
    fd = open(DEVICE, O_RDWR | O_NONBLOCK, 0);
    if (fd == -1) {
        perror("Opening video device");
        return 1;
    }

    /* Set format */
    CLEAR(fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = REQ_WIDTH;
    fmt.fmt.pix.height = REQ_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_INTERLACED;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) == -1) {
        perror("Setting Pixel Format");
        close(fd);
        return 1;
    }

    /* Query actual camera width/height */
    int cam_w = fmt.fmt.pix.width;
    int cam_h = fmt.fmt.pix.height;

    /* Set frame rate */
    struct v4l2_streamparm streamparm;
    CLEAR(streamparm);
    streamparm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_G_PARM, &streamparm) == -1) {
        perror("VIDIOC_G_PARM");
    } else {
        streamparm.parm.capture.timeperframe.numerator = REQ_FPS_DEN;
        streamparm.parm.capture.timeperframe.denominator = REQ_FPS_NUM;
        if (xioctl(fd, VIDIOC_S_PARM, &streamparm) == -1) {
            perror("VIDIOC_S_PARM");
        }
    }

    /* Request buffers (MMAP) */
    CLEAR(req);
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) == -1) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        return 1;
    }

    buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) {
        fprintf(stderr, "Out of memory\n");
        close(fd);
        return 1;
    }

    for (n_buffers = 0; n_buffers < req.count; ++n_buffers) {
        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = n_buffers;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) == -1) {
            perror("VIDIOC_QUERYBUF");
            close(fd);
            return 1;
        }

        buffers[n_buffers].length = buf.length;
        buffers[n_buffers].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[n_buffers].start == MAP_FAILED) {
            perror("mmap");
            close(fd);
            return 1;
        }
    }

    /* Queue the buffers */
    for (i = 0; i < (int)n_buffers; ++i) {
        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) {
            perror("VIDIOC_QBUF");
            close(fd);
            return 1;
        }
    }

    /* Start streaming */
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) == -1) {
        perror("VIDIOC_STREAMON");
        close(fd);
        return 1;
    }

    /* Quick check: can we create the output file? (permission check) */
    {
        FILE *test = fopen(outfile, "wb");
        if (!test) {
            fprintf(stderr, "Cannot create output file '%s': %s\n", outfile, strerror(errno));
            xioctl(fd, VIDIOC_STREAMOFF, &type);
            for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
            free(buffers);
            close(fd);
            return 1;
        }
        fclose(test);
        unlink(outfile);
    }

    /* Initialize ezMPEG: picture_rate must be 25 (library limitation) */
    if (!ezMPEG_Init(&ms, outfile, REQ_WIDTH, REQ_HEIGHT, 25, requested_gop, requested_qscale)) {
        fprintf(stderr, "ezMPEG_Init error: %s\n", ezMPEG_GetLastError(&ms));
        xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    /* Determine encoder pixel dims from ms (ms.hsize/ms.vsize are macroblock counts) */
    int enc_w = ms.hsize * 16;
    int enc_h = ms.vsize * 16;

    if (enc_w <= 0 || enc_h <= 0) {
        fprintf(stderr, "Invalid encoder pixel dimensions: %d x %d\n", enc_w, enc_h);
        ezMPEG_Finalize(&ms);
        xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    /* Allocate camera-conversion buffer (RGB at camera resolution) */
    size_t cam_rgb_size = (size_t)cam_w * (size_t)cam_h * 3;
    rgb_frame_cam = malloc(cam_rgb_size);
    if (!rgb_frame_cam) {
        fprintf(stderr, "Failed to allocate camera RGB buffer\n");
        ezMPEG_Finalize(&ms);
        xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    /* Allocate final RGB buffer at encoder resolution */
    size_t final_rgb_size = (size_t)enc_w * (size_t)enc_h * 3;
    rgb_frame_final = malloc(final_rgb_size);
    if (!rgb_frame_final) {
        fprintf(stderr, "Failed to allocate final RGB buffer\n");
        free(rgb_frame_cam);
        ezMPEG_Finalize(&ms);
        xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    if (!ezMPEG_Start(&ms)) {
        fprintf(stderr, "ezMPEG_Start error: %s\n", ezMPEG_GetLastError(&ms));
        free(rgb_frame_final);
        free(rgb_frame_cam);
        ezMPEG_Finalize(&ms);
        xioctl(fd, VIDIOC_STREAMOFF, &type);
        for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    fprintf(stderr, "Capturing. Press Ctrl+C to stop and finalize the file.\n");

    /* Capture loop: FRAME_COUNT==0 means run until Ctrl+C */
    int frame_index = 0;
    while (!stop_requested && (FRAME_COUNT == 0 || frame_index < FRAME_COUNT)) {
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec = 2;
        tv.tv_usec = 0;

        r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1) {
            if (EINTR == errno) {
                if (stop_requested) break;
                continue;
            }
            perror("select");
            break;
        }
        if (r == 0) {
            fprintf(stderr, "select timeout\n");
            continue;
        }

        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) == -1) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        /* Convert camera YUYV -> RGB24 at camera resolution */
        yuyv_to_rgb24((unsigned char *)buffers[buf.index].start, rgb_frame_cam, cam_w, cam_h);

        /* If encoder expects different size, resize; else copy */
        if (enc_w != cam_w || enc_h != cam_h) {
            ezMPEG_Resize(&ms, rgb_frame_final, rgb_frame_cam, cam_w, cam_h, enc_w, enc_h);
            if (ms.error_code) {
                fprintf(stderr, "ezMPEG_Resize error: %s\n", ezMPEG_GetLastError(&ms));
                if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) perror("VIDIOC_QBUF");
                break;
            }
        } else {
            memcpy(rgb_frame_final, rgb_frame_cam, final_rgb_size);
        }

        if (!ezMPEG_Add(&ms, rgb_frame_final)) {
            fprintf(stderr, "ezMPEG_Add error at frame %d: %s\n", frame_index, ezMPEG_GetLastError(&ms));
            if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) perror("VIDIOC_QBUF");
            break;
        }

        if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) {
            perror("VIDIOC_QBUF");
            break;
        }

        frame_index++;
    }

    /* If stop requested, inform user and finalize */
    if (stop_requested) {
        fprintf(stderr, "\nCtrl+C received — finalizing file (this may take a moment)...\n");
    } else {
        fprintf(stderr, "Capture loop ended — finalizing file...\n");
    }

    /* Stop streaming */
    if (xioctl(fd, VIDIOC_STREAMOFF, &type) == -1)
        perror("VIDIOC_STREAMOFF");

    /* Finalize ezMPEG (writes remaining data) */
    if (!ezMPEG_Finalize(&ms))
        fprintf(stderr, "ezMPEG_Finalize error: %s\n", ezMPEG_GetLastError(&ms));
    else
        fprintf(stderr, "File finalized: %s (frames written: %d)\n", outfile, ms.picture_count);

    /* Cleanup */
    for (i = 0; i < (int)n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
    free(buffers);
    free(rgb_frame_cam);
    free(rgb_frame_final);
    close(fd);

    return 0;
}
