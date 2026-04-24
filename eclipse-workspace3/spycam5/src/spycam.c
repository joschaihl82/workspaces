// spycam.c
// Capture from /dev/video0 (V4L2 YUYV) and write MPEG frames using jo_write_mpeg.
// Cleanly handles Ctrl+C (SIGINT) and SIGTERM.
// Compile: gcc -O0 -g3 -Wall -lm -o spycam spycam.c

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <linux/videodev2.h>
#include <signal.h>
#include <stdint.h>
#include <sys/select.h>
#include <time.h>
#include <math.h>
#include <memory.h>

/* ------------------ Globals (declared before encoder functions) ------------------ */

/* Compression control globals (declared early so encoder functions can reference them) */
static float g_jo_comp = 0.16f; /* smaller => stronger quantization; aggressive default */
static int g_jo_chroma_constant = 1; /* force chroma to 128 */
static int g_jo_grayscale = 0; /* 0 = color; 1 = grayscale (chroma constant + Y only) */

/* Aggressive pipeline defaults (no CLI required) */
static int g_downscale = 2;  /* integer downscale factor (1 = no downscale) */
static int g_spatial_blur = 1; /* 0 = off, 1 = 3x3 box blur */
static int g_temporal_denoise = 1; /* 0 = off, 1 = average with previous frame */
static unsigned char *g_prev_frame = NULL;
static int g_aggressive = 1; /* aggressive mode on by default */
static int g_deblock = 2; /* 0..3 */
static float g_grain = 2.0f; /* subtle grain amplitude */
static int g_adaptive = 1; /* per-frame adaptive quant */
static int g_target_kbps = 600; /* target average kbps; frame dropping used if needed */
static int g_fps = 15; /* reduced frame rate for bitrate savings */

/* ------------------ jo_mpeg implementation (integrated) ------------------ */

/* Huffman tables and quantization tables (unchanged) */
static const unsigned char s_jo_HTDC_Y[9][2] = {{4,3}, {0,2}, {1,2}, {5,3}, {6,3}, {14,4}, {30,5}, {62,6}, {126,7}};
static const unsigned char s_jo_HTDC_C[9][2] = {{0,2}, {1,2}, {2,2}, {6,3}, {14,4}, {30,5}, {62,6}, {126,7}, {254,8}};
static const unsigned char s_jo_HTAC[32][40][2] = {
    {{6,3},{8,5},{10,6},{12,8},{76,9},{66,9},{20,11},{58,13},{48,13},{38,13},{32,13},{52,14},{50,14},{48,14},{46,14},{62,15},{62,15},{58,15},{56,15},{54,15},{52,15},{50,15},{48,15},{46,15},{44,15},{42,15},{40,15},{38,15},{36,15},{34,15},{32,15},{48,16},{46,16},{44,16},{42,16},{40,16},{38,16},{36,16},{34,16},{32,16},},
    {{6,4},{12,7},{74,9},{24,11},{54,13},{44,14},{42,14},{62,16},{60,16},{58,16},{56,16},{54,16},{52,16},{50,16},{38,17},{36,17},{34,17},{32,17}},
    {{10,5},{8,8},{22,11},{40,13},{40,14}},
    {{14,6},{72,9},{56,13},{38,14}},
    {{12,6},{30,11},{36,13}},  {{14,7},{18,11},{36,14}},  {{10,7},{60,13},{40,17}},
    {{8,7},{42,13}},  {{14,8},{34,13}},  {{10,8},{34,14}},  {{78,9},{32,14}},  {{70,9},{52,17}},  {{68,9},{50,17}},  {{64,9},{48,17}},  {{28,11},{46,17}},  {{26,11},{44,17}},  {{16,11},{42,17}},
    {{62,13}}, {{52,13}}, {{50,13}}, {{46,13}}, {{44,13}}, {{62,14}}, {{60,14}}, {{58,14}}, {{56,14}}, {{54,14}}, {{62,17}}, {{60,17}}, {{58,17}}, {{56,17}}, {{54,17}},
};
static const float s_jo_quantTbl[64] = {
    0.015625f,0.005632f,0.005035f,0.004832f,0.004808f,0.005892f,0.007964f,0.013325f,
    0.005632f,0.004061f,0.003135f,0.003193f,0.003338f,0.003955f,0.004898f,0.008828f,
    0.005035f,0.003135f,0.002816f,0.003013f,0.003299f,0.003581f,0.005199f,0.009125f,
    0.004832f,0.003484f,0.003129f,0.003348f,0.003666f,0.003979f,0.005309f,0.009632f,
    0.005682f,0.003466f,0.003543f,0.003666f,0.003906f,0.004546f,0.005774f,0.009439f,
    0.006119f,0.004248f,0.004199f,0.004228f,0.004546f,0.005062f,0.006124f,0.009942f,
    0.008883f,0.006167f,0.006096f,0.005777f,0.006078f,0.006391f,0.007621f,0.012133f,
    0.016780f,0.011263f,0.009907f,0.010139f,0.009849f,0.010297f,0.012133f,0.019785f,
};
static const unsigned char s_jo_ZigZag[] = { 0,1,5,6,14,15,27,28,2,4,7,13,16,26,29,42,3,8,12,17,25,30,41,43,9,11,18,24,31,40,44,53,10,19,23,32,39,45,52,54,20,22,33,38,46,51,55,60,21,34,37,47,50,56,59,61,35,36,48,49,57,58,62,63 };

typedef struct {
    unsigned char **p;
    int buf, cnt;
} jo_bits_t;

static inline void put1b(unsigned char c, unsigned char **p)
{
    **p = c;
    (*p)++;
}
static inline void put4b(const char *c, unsigned char **p)
{
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
}
static inline void put8b(const char *c, unsigned char **p)
{
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
    **p = *c++;
    (*p)++;
}

static void jo_writeBits(jo_bits_t *b, int value, int count)
{
    b->cnt += count;
    b->buf |= value << (24 - b->cnt);
    while (b->cnt >= 8) {
        unsigned char c = (b->buf >> 16) & 255;
        put1b(c, b->p);
        b->buf <<= 8;
        b->cnt -= 8;
    }
}

static void jo_DCT(float *d0, float *d1, float *d2, float *d3, float *d4, float *d5, float *d6, float *d7)
{
    float tmp0 = *d0 + *d7;
    float tmp7 = *d0 - *d7;
    float tmp1 = *d1 + *d6;
    float tmp6 = *d1 - *d6;
    float tmp2 = *d2 + *d5;
    float tmp5 = *d2 - *d5;
    float tmp3 = *d3 + *d4;
    float tmp4 = *d3 - *d4;

    float tmp10 = tmp0 + tmp3;
    float tmp13 = tmp0 - tmp3;
    float tmp11 = tmp1 + tmp2;
    float tmp12 = tmp1 - tmp2;

    *d0 = tmp10 + tmp11;
    *d4 = tmp10 - tmp11;

    float z1 = (tmp12 + tmp13) * 0.707106781f;
    *d2 = tmp13 + z1;
    *d6 = tmp13 - z1;

    tmp10 = tmp4 + tmp5;
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;

    float z5 = (tmp10 - tmp12) * 0.382683433f;
    float z2 = tmp10 * 0.541196100f + z5;
    float z4 = tmp12 * 1.306562965f + z5;
    float z3 = tmp11 * 0.707106781f;

    float z11 = tmp7 + z3;
    float z13 = tmp7 - z3;

    *d5 = z13 + z2;
    *d3 = z13 - z2;
    *d1 = z11 + z4;
    *d7 = z11 - z4;
}

static int jo_processDU(jo_bits_t *bits, float A[64], const unsigned char htdc[9][2], int DC)
{
    for (int dataOff=0; dataOff<64; dataOff+=8) {
        jo_DCT(&A[dataOff], &A[dataOff+1], &A[dataOff+2], &A[dataOff+3], &A[dataOff+4], &A[dataOff+5], &A[dataOff+6], &A[dataOff+7]);
    }
    for (int dataOff=0; dataOff<8; ++dataOff) {
        jo_DCT(&A[dataOff], &A[dataOff+8], &A[dataOff+16], &A[dataOff+24], &A[dataOff+32], &A[dataOff+40], &A[dataOff+48], &A[dataOff+56]);
    }
    int Q[64];
    for (int i=0; i<64; ++i) {
        /* apply global compression multiplier to quantization */
        float v = A[i] * s_jo_quantTbl[i] * g_jo_comp;
        Q[s_jo_ZigZag[i]] = (int)(v < 0 ? ceilf(v - 0.5f) : floorf(v + 0.5f));
    }

    DC = Q[0] - DC;
    int aDC = DC < 0 ? -DC : DC;
    int size = 0;
    int tempval = aDC;
    while (tempval) {
        size++;
        tempval >>= 1;
    }
    jo_writeBits(bits, htdc[size][0], htdc[size][1]);
    if (DC < 0) {
        aDC ^= (1 << size) - 1;
    }
    jo_writeBits(bits, aDC, size);

    int endpos = 63;
    for (; (endpos>0)&&(Q[endpos]==0); --endpos) {
    }
    for (int i = 1; i <= endpos;) {
        int run = 0;
        while (Q[i]==0 && i<endpos) {
            ++run;
            ++i;
        }
        int AC = Q[i++];
        int aAC = AC < 0 ? -AC : AC;
        int code = 0, size = 0;
        if (run<32 && aAC<=41) {
            code = s_jo_HTAC[run][aAC-1][0];
            size = s_jo_HTAC[run][aAC-1][1];
            if (AC < 0) {
                code += 1;
            }
        }
        if (!size) {
            jo_writeBits(bits, 1, 6);
            jo_writeBits(bits, run, 6);
            if (AC < -127) {
                jo_writeBits(bits, 128, 8);
            } else if (AC > 127) {
                jo_writeBits(bits, 0, 8);
            }
            code = AC&255;
            size = 8;
        }
        jo_writeBits(bits, code, size);
    }
    jo_writeBits(bits, 2, 2);

    return Q[0];
}

/* Updated encode_mpeg to accept compression flags via globals */
int encode_mpeg(unsigned char *mem, const unsigned char *rgbx, int width, int height, int fps)
{
    unsigned char *smem = mem;
    int lastDCY = 128, lastDCCR = 128, lastDCCB = 128;
    jo_bits_t bits = {&mem};

    put4b("\x00\x00\x01\xB3", &mem);
    put1b((width>>4)&0xFF, &mem);
    put1b(((width&0xF)<<4) | ((height>>8) & 0xF), &mem);
    put1b(height & 0xFF, &mem);
    if (fps <= 24) {
        put1b(0x12, &mem);
    } else if (fps <= 25) {
        put1b(0x13, &mem);
    } else if (fps <= 30) {
        put1b(0x15, &mem);
    } else if (fps <= 50) {
        put1b(0x16, &mem);
    } else {
        put1b(0x18, &mem);
    }
    put4b("\xFF\xFF\xE0\xA0", &mem);

    put8b("\x00\x00\x01\xB8\x80\x08\x00\x40", &mem);
    put8b("\x00\x00\x01\x00\x00\x0C\x00\x00", &mem);
    put4b("\x00\x00\x01\x01", &mem);
    jo_writeBits(&bits, 0x10, 6);

    for (int vblock=0; vblock<(height+15)/16; vblock++) {
        for (int hblock=0; hblock<(width+15)/16; hblock++) {
            jo_writeBits(&bits, 3, 2);

            float Y[256], CBx[256], CRx[256];
            for (int i=0; i<256; ++i) {
                int y = vblock*16+(i/16);
                int x = hblock*16+(i&15);
                x = x >= width ? width-1 : x;
                y = y >= height ? height-1 : y;
                const unsigned char *c = rgbx + y*width*3+x*3;
                float r = c[0], g = c[1], b = c[2];
                /* correct BT.601 RGB -> YCbCr (limited range mapping) */
                Y[i]   = (0.299f * r + 0.587f * g + 0.114f * b) * (219.f/255.f) + 16.f;
                CBx[i] = (-0.168736f * r - 0.331264f * g + 0.5f * b) * (224.f/255.f) + 128.f;
                CRx[i] = (0.5f * r - 0.418688f * g - 0.081312f * b) * (224.f/255.f) + 128.f;
            }

            float CB[64], CR[64];
            if (g_jo_chroma_constant || g_jo_grayscale) {
                /* force chroma to constant 128 for all blocks */
                for (int i=0;i<64;++i) { CB[i] = 128.0f; CR[i] = 128.0f; }
            } else {
                for (int i=0; i<64; ++i) {
                    int j =(i&7)*2 + (i&56)*4;
                    CB[i] = (CBx[j] + CBx[j+1] + CBx[j+16] + CBx[j+17]) * 0.25f;
                    CR[i] = (CRx[j] + CRx[j+1] + CRx[j+16] + CRx[j+17]) * 0.25f;
                }
            }

            for (int k1=0; k1<2; ++k1) {
                for (int k2=0; k2<2; ++k2) {
                    float block[64];
                    for (int i=0; i<64; i+=8) {
                        int j = (i&7)+(i&56)*2 + k1*8*16 + k2*8;
                        memcpy(block+i, Y+j, 8*sizeof(Y[0]));
                    }
                    lastDCY = jo_processDU(&bits, block, s_jo_HTDC_Y, lastDCY);
                }
            }
            /* always write chroma DUs (MPEG requires them) but they may be constant */
            lastDCCB = jo_processDU(&bits, CB, s_jo_HTDC_C, lastDCCB);
            lastDCCR = jo_processDU(&bits, CR, s_jo_HTDC_C, lastDCCR);
        }
    }
    jo_writeBits(&bits, 0, 7);
    put4b("\x00\x00\x01\xb7", &mem);
    return (int)(mem-smem);
}

/* jo_write_mpeg now uses globals for compression options */
void jo_write_mpeg(FILE *fp, const unsigned char *rgbx, int width, int height, int fps)
{
    unsigned char *mem = (unsigned char *)malloc(width*height*3);
    if (!mem) return;
    int s = encode_mpeg(mem, rgbx, width, height, fps);
    if (s > 0) fwrite(mem, s, 1, fp);
    free(mem);
}

/* ------------------ V4L2 capture + main program ------------------ */

static volatile sig_atomic_t keep_running = 1;
static void handle_signal(int sig) { (void)sig; keep_running = 0; }

struct buffer {
    void *start;
    size_t length;
};

/* Simple 3x3 box blur on RGB buffer in-place into dst (dst may equal src) */
static void spatial_blur_rgb(const unsigned char *src, unsigned char *dst, int width, int height)
{
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int rsum = 0, gsum = 0, bsum = 0, count = 0;
            for (int oy = -1; oy <= 1; ++oy) {
                int yy = y + oy;
                if (yy < 0) yy = 0;
                if (yy >= height) yy = height - 1;
                for (int ox = -1; ox <= 1; ++ox) {
                    int xx = x + ox;
                    if (xx < 0) xx = 0;
                    if (xx >= width) xx = width - 1;
                    const unsigned char *p = src + (yy*width + xx)*3;
                    rsum += p[0];
                    gsum += p[1];
                    bsum += p[2];
                    ++count;
                }
            }
            unsigned char *d = dst + (y*width + x)*3;
            d[0] = (unsigned char)(rsum / count);
            d[1] = (unsigned char)(gsum / count);
            d[2] = (unsigned char)(bsum / count);
        }
    }
}

/* Simple downscale by integer factor using box averaging */
static void downscale_rgb(const unsigned char *src, unsigned char *dst, int width, int height, int factor)
{
    int nw = width / factor;
    int nh = height / factor;
    for (int y = 0; y < nh; ++y) {
        for (int x = 0; x < nw; ++x) {
            int rsum = 0, gsum = 0, bsum = 0, count = 0;
            for (int yy = 0; yy < factor; ++yy) {
                for (int xx = 0; xx < factor; ++xx) {
                    int sx = x*factor + xx;
                    int sy = y*factor + yy;
                    if (sx >= width) sx = width - 1;
                    if (sy >= height) sy = height - 1;
                    const unsigned char *p = src + (sy*width + sx)*3;
                    rsum += p[0];
                    gsum += p[1];
                    bsum += p[2];
                    ++count;
                }
            }
            unsigned char *d = dst + (y*nw + x)*3;
            d[0] = (unsigned char)(rsum / count);
            d[1] = (unsigned char)(gsum / count);
            d[2] = (unsigned char)(bsum / count);
        }
    }
}

/* Temporal denoise: average current frame with previous frame into dst */
static void temporal_denoise(const unsigned char *cur, const unsigned char *prev, unsigned char *dst, int size)
{
    for (int i = 0; i < size; ++i) {
        dst[i] = (unsigned char)(((int)cur[i] + (int)prev[i]) >> 1);
    }
}

/* Add subtle grain to RGB buffer in-place */
static void add_grain(unsigned char *buf, int size, float amplitude)
{
    if (amplitude <= 0.0f) return;
    for (int i = 0; i < size; ++i) {
        int n = (rand() % 65536) - 32768;
        int delta = (int)((n / 32768.0f) * amplitude);
        int v = buf[i] + delta;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        buf[i] = (unsigned char)v;
    }
}

/* Simple edge-aware deblocking: apply 3x3 blur only where local luminance variance is moderate */
static void deblock_rgb(const unsigned char *src, unsigned char *dst, int width, int height, int strength)
{
    int radius = 1;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int sumY = 0, sumY2 = 0, count = 0;
            for (int oy = -radius; oy <= radius; ++oy) {
                int yy = y + oy;
                if (yy < 0) yy = 0;
                if (yy >= height) yy = height - 1;
                for (int ox = -radius; ox <= radius; ++ox) {
                    int xx = x + ox;
                    if (xx < 0) xx = 0;
                    if (xx >= width) xx = width - 1;
                    const unsigned char *p = src + (yy*width + xx)*3;
                    /* correct luminance weights */
                    int Y = (int)(0.299f*p[0] + 0.587f*p[1] + 0.114f*p[2]);
                    sumY += Y;
                    sumY2 += Y*Y;
                    ++count;
                }
            }
            float mean = (float)sumY / count;
            float var = (float)sumY2 / count - mean*mean;
            float blend = 0.0f;
            if (var < 100.0f) blend = 0.8f * (strength/3.0f);
            else if (var < 1000.0f) blend = 0.4f * (strength/3.0f);
            else blend = 0.1f * (strength/3.0f);
            int rsum=0, gsum=0, bsum=0;
            for (int oy = -radius; oy <= radius; ++oy) {
                int yy = y + oy;
                if (yy < 0) yy = 0;
                if (yy >= height) yy = height - 1;
                for (int ox = -radius; ox <= radius; ++ox) {
                    int xx = x + ox;
                    if (xx < 0) xx = 0;
                    if (xx >= width) xx = width - 1;
                    const unsigned char *p = src + (yy*width + xx)*3;
                    rsum += p[0];
                    gsum += p[1];
                    bsum += p[2];
                }
            }
            int count2 = (2*radius+1)*(2*radius+1);
            unsigned char rblur = (unsigned char)(rsum / count2);
            unsigned char gblur = (unsigned char)(gsum / count2);
            unsigned char bblur = (unsigned char)(bsum / count2);
            const unsigned char *pc = src + (y*width + x)*3;
            unsigned char *pd = dst + (y*width + x)*3;
            pd[0] = (unsigned char)(pc[0] * (1.0f - blend) + rblur * blend);
            pd[1] = (unsigned char)(pc[1] * (1.0f - blend) + gblur * blend);
            pd[2] = (unsigned char)(pc[2] * (1.0f - blend) + bblur * blend);
        }
    }
}

/* Corrected YUYV -> RGB conversion using BT.601 full-range -> limited-range handling.
   This version uses floating point math and explicit channel ordering (R,G,B). */
static inline void yuyv_to_rgb24(const unsigned char *yuyv, unsigned char *rgb, int width, int height)
{
    int in = 0, out = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; x += 2) {
            int Y0 = yuyv[in++];
            int U  = yuyv[in++];
            int Y1 = yuyv[in++];
            int V  = yuyv[in++];

            /* Convert using BT.601 integer approximation but keep it explicit and safe.
               Use float intermediate to avoid truncation artifacts and ensure correct color balance. */
            float yf0 = (float)Y0;
            float yf1 = (float)Y1;
            float uf = (float)U - 128.0f;
            float vf = (float)V - 128.0f;

            /* coefficients for YUV->RGB (BT.601, full-range Y scaled appropriately).
               Using the common formula:
                 R = 1.164*(Y-16) + 1.596*V
                 G = 1.164*(Y-16) - 0.39176*U - 0.81296*V
                 B = 1.164*(Y-16) + 2.017*U
            */
            float c0 = yf0 - 16.0f;
            float c1 = yf1 - 16.0f;
            float r0 = 1.164383f * c0 + 1.596027f * vf;
            float g0 = 1.164383f * c0 - 0.391762f * uf - 0.812968f * vf;
            float b0 = 1.164383f * c0 + 2.017232f * uf;

            float r1 = 1.164383f * c1 + 1.596027f * vf;
            float g1 = 1.164383f * c1 - 0.391762f * uf - 0.812968f * vf;
            float b1 = 1.164383f * c1 + 2.017232f * uf;

            int Ri = (int)(r0 + 0.5f);
            int Gi = (int)(g0 + 0.5f);
            int Bi = (int)(b0 + 0.5f);
            if (Ri < 0) Ri = 0; if (Ri > 255) Ri = 255;
            if (Gi < 0) Gi = 0; if (Gi > 255) Gi = 255;
            if (Bi < 0) Bi = 0; if (Bi > 255) Bi = 255;
            rgb[out++] = (unsigned char)Ri;
            rgb[out++] = (unsigned char)Gi;
            rgb[out++] = (unsigned char)Bi;

            Ri = (int)(r1 + 0.5f);
            Gi = (int)(g1 + 0.5f);
            Bi = (int)(b1 + 0.5f);
            if (Ri < 0) Ri = 0; if (Ri > 255) Ri = 255;
            if (Gi < 0) Gi = 0; if (Gi > 255) Gi = 255;
            if (Bi < 0) Bi = 0; if (Bi > 255) Bi = 255;
            rgb[out++] = (unsigned char)Ri;
            rgb[out++] = (unsigned char)Gi;
            rgb[out++] = (unsigned char)Bi;
        }
    }
}

static void print_startup_info(const char *devname, const char *outname, int width, int height, int fps)
{
    printf("Capturing %dx%d at %dfps from %s -> %s\n", width, height, fps, devname, outname);
    printf("Aggressive compression defaults:\n");
    printf("  downscale=%d  fps=%d  comp=%.3f  chroma-const=%d  deblock=%d  grain=%.2f  adaptive=%d  target-kbps=%d\n",
           g_downscale, g_fps, g_jo_comp, g_jo_chroma_constant, g_deblock, g_grain, g_adaptive, g_target_kbps);
    fflush(stdout);
}

static void print_usage_and_exit(const char *prog)
{
    printf("This build uses aggressive defaults and does not require command-line arguments.\n");
    printf("Run the program without arguments: %s\n", prog);
    exit(0);
}

int main(int argc, char **argv)
{
    const char *devname = "/dev/video0";
    const char *outname = "spy.mpg";
    int width = 640;
    int height = 480;
    int fps = g_fps;
    int fd = -1;
    struct buffer *buffers = NULL;
    unsigned int n_buffers = 0;
    FILE *outfp = NULL;
    unsigned long frames = 0;
    unsigned long bytes_written = 0;

    /* If user passes --help or -h, show short message; otherwise ignore all args and use defaults */
    if (argc > 1) {
        if ((argc == 2) && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
            print_usage_and_exit(argv[0]);
        }
        /* ignore other arguments to enforce defaults */
    }

    /* Seed RNG for grain */
    srand((unsigned int)time(NULL));

    /* Setup signal handlers */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    fd = open(devname, O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) {
        perror("open video device");
        return 1;
    }

    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        close(fd);
        return 1;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_INTERLACED;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        return 1;
    }
    width = fmt.fmt.pix.width;
    height = fmt.fmt.pix.height;

    /* set capture fps (reduced) */
    struct v4l2_streamparm sparm;
    memset(&sparm, 0, sizeof(sparm));
    sparm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_PARM, &sparm) == 0) {
        if (sparm.parm.capture.capability & V4L2_CAP_TIMEPERFRAME) {
            sparm.parm.capture.timeperframe.numerator = 1;
            sparm.parm.capture.timeperframe.denominator = fps;
            ioctl(fd, VIDIOC_S_PARM, &sparm);
        }
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        return 1;
    }
    if (req.count < 2) {
        fprintf(stderr, "Insufficient buffer memory\n");
        close(fd);
        return 1;
    }

    buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) {
        perror("calloc buffers");
        close(fd);
        return 1;
    }

    for (n_buffers = 0; n_buffers < req.count; ++n_buffers) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = n_buffers;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF");
            for (unsigned int i = 0; i < n_buffers; ++i) if (buffers[i].start) munmap(buffers[i].start, buffers[i].length);
            free(buffers);
            close(fd);
            return 1;
        }
        buffers[n_buffers].length = buf.length;
        buffers[n_buffers].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[n_buffers].start == MAP_FAILED) {
            perror("mmap");
            for (unsigned int i = 0; i < n_buffers; ++i) if (buffers[i].start && buffers[i].start != MAP_FAILED) munmap(buffers[i].start, buffers[i].length);
            free(buffers);
            close(fd);
            return 1;
        }
    }

    for (unsigned int i = 0; i < n_buffers; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        for (unsigned int i = 0; i < n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    outfp = fopen(outname, "ab");
    if (!outfp) {
        perror("fopen output");
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    /* allocate working buffers */
    unsigned char *rgbbuf = malloc(width * height * 3);
    if (!rgbbuf) {
        perror("malloc rgbbuf");
        fclose(outfp);
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    int scaled_w = width / g_downscale;
    int scaled_h = height / g_downscale;
    if (scaled_w < 16) scaled_w = 16;
    if (scaled_h < 16) scaled_h = 16;

    unsigned char *workbuf = malloc(width * height * 3); /* for blur/temporal/deblock */
    unsigned char *scaledbuf = malloc(scaled_w * scaled_h * 3);
    if (!workbuf || !scaledbuf) {
        perror("malloc work/scaled");
        free(rgbbuf);
        if (workbuf) free(workbuf);
        if (scaledbuf) free(scaledbuf);
        fclose(outfp);
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < n_buffers; ++i) munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    if (g_temporal_denoise) {
        g_prev_frame = malloc(width * height * 3);
        if (!g_prev_frame) {
            perror("malloc prev_frame");
            g_temporal_denoise = 0;
        } else {
            memset(g_prev_frame, 0, width * height * 3);
        }
    }

    print_startup_info(devname, outname, width, height, fps);

    /* timing for target bitrate */
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (keep_running) {
        fd_set fds;
        struct timeval tv;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        int r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1) {
            if (errno == EINTR) {
                if (!keep_running) break;
                continue;
            }
            perror("select");
            break;
        } else if (r == 0) {
            continue;
        }

        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        if (buf.index < n_buffers) {
            /* convert YUYV -> RGB */
            yuyv_to_rgb24((unsigned char*)buffers[buf.index].start, rgbbuf, width, height);

            /* temporal denoise: average with previous frame */
            if (g_temporal_denoise && g_prev_frame) {
                temporal_denoise(rgbbuf, g_prev_frame, workbuf, width*height*3);
                memcpy(g_prev_frame, rgbbuf, width*height*3); /* store current as prev for next frame */
                memcpy(rgbbuf, workbuf, width*height*3);
            }

            /* spatial blur */
            if (g_spatial_blur) {
                spatial_blur_rgb(rgbbuf, workbuf, width, height);
                memcpy(rgbbuf, workbuf, width*height*3);
            }

            /* deblocking */
            if (g_deblock) {
                deblock_rgb(rgbbuf, workbuf, width, height, g_deblock);
                memcpy(rgbbuf, workbuf, width*height*3);
            }

            /* add grain */
            if (g_grain > 0.0f) {
                add_grain(rgbbuf, width*height*3, g_grain);
            }

            /* adaptive per-frame quant: compute luminance variance and adjust g_jo_comp temporarily */
            float saved_comp = g_jo_comp;
            if (g_adaptive) {
                double sum = 0.0, sum2 = 0.0;
                int np = width * height;
                for (int i = 0; i < np; ++i) {
                    unsigned char *p = rgbbuf + i*3;
                    /* correct luminance weights */
                    double Y = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
                    sum += Y;
                    sum2 += Y*Y;
                }
                double mean = sum / np;
                double var = sum2 / np - mean*mean;
                if (var < 1.0) var = 1.0;
                double factor = 1.0;
                if (var > 2000.0) factor = 0.7;
                else if (var > 800.0) factor = 0.85;
                else if (var > 300.0) factor = 1.0;
                else factor = 1.25;
                g_jo_comp = (float)(saved_comp * factor);
                if (g_jo_comp < 0.05f) g_jo_comp = 0.05f;
                if (g_jo_comp > 10.0f) g_jo_comp = 10.0f;
            }

            /* downscale if requested */
            unsigned char *encode_buf = rgbbuf;
            int encode_w = width;
            int encode_h = height;
            if (g_downscale > 1) {
                downscale_rgb(rgbbuf, scaledbuf, width, height, g_downscale);
                encode_buf = scaledbuf;
                encode_w = scaled_w;
                encode_h = scaled_h;
            }

            /* target-kbps: compute current average bitrate and decide whether to drop this frame */
            int drop_frame = 0;
            if (g_target_kbps > 0 && frames > 0) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                double elapsed = (now.tv_sec - t_start.tv_sec) + (now.tv_nsec - t_start.tv_nsec) * 1e-9;
                if (elapsed < 0.001) elapsed = 0.001;
                double kbps_now = (bytes_written * 8.0) / (elapsed * 1000.0);
                if (kbps_now > g_target_kbps * 1.10) {
                    drop_frame = 1;
                }
            }

            long before = ftell(outfp);
            if (!drop_frame) {
                jo_write_mpeg(outfp, encode_buf, encode_w, encode_h, fps);
                long after = ftell(outfp);
                if (before >= 0 && after >= 0) bytes_written += (unsigned long)(after - before);
            } else {
                /* skipped encoding this frame to reduce bitrate */
            }
            frames++;

            /* restore global comp */
            if (g_adaptive) g_jo_comp = saved_comp;
        }

        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF requeue");
            break;
        }
    }

    printf("\nShutting down capture...\n");
    fflush(stdout);

    free(rgbbuf);
    free(workbuf);
    free(scaledbuf);
    if (g_prev_frame) free(g_prev_frame);

    if (outfp) {
        fflush(outfp);
        fclose(outfp);
        outfp = NULL;
    }

    ioctl(fd, VIDIOC_STREAMOFF, &type);

    for (unsigned int i = 0; i < n_buffers; ++i) {
        if (buffers[i].start && buffers[i].start != MAP_FAILED) {
            munmap(buffers[i].start, buffers[i].length);
        }
    }
    free(buffers);
    buffers = NULL;

    if (fd >= 0) close(fd);

    printf("Stopped. Frames captured: %lu, Bytes appended: %lu, Output: %s\n", frames, bytes_written, outname);
    return 0;
}
