// spy.c
// Capture from /dev/video0 (V4L2 YUYV) and write MPEG frames using jo_write_mpeg.
// Cleanly handles Ctrl+C (SIGINT) and SIGTERM.
// Compile: gcc -o spy spy.c -lm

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
#include <getopt.h>

/* ------------------ jo_mpeg implementation (integrated) ------------------ */

// Huffman tables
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

/* Global compression controls (default values) */
static float g_jo_comp = 1.0f; /* DEFAULT changed to 0.1: smaller => stronger quantization */
static int g_jo_chroma_constant = 0; /* 0 = normal chroma; 1 = force chroma to 128 */
static int g_jo_grayscale = 0; /* 0 = color; 1 = grayscale (chroma constant + Y only) */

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
                /* compute Y, CBx, CRx normally; if grayscale requested, chroma will be ignored later */
                Y[i] = (0.59f*r + 0.30f*g + 0.11f*b) * (219.f/255) + 16;
                CBx[i] = (-0.17f*r - 0.33f*g + 0.50f*b) * (224.f/255) + 128;
                CRx[i] = (0.50f*r - 0.42f*g - 0.08f*b) * (224.f/255) + 128;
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

static inline void yuyv_to_rgb24(const unsigned char *yuyv, unsigned char *rgb, int width, int height)
{
    int in = 0, out = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; x += 2) {
            int Y0 = yuyv[in++];
            int U  = yuyv[in++];
            int Y1 = yuyv[in++];
            int V  = yuyv[in++];

            int C = Y0 - 16;
            int D = U - 128;
            int E = V - 128;
            int R = (298 * C + 409 * E + 128) >> 8;
            int G = (298 * C - 100 * D - 208 * E + 128) >> 8;
            int B = (298 * C + 516 * D + 128) >> 8;
            if (R < 0) R = 0; if (R > 255) R = 255;
            if (G < 0) G = 0; if (G > 255) G = 255;
            if (B < 0) B = 0; if (B > 255) B = 255;
            rgb[out++] = (unsigned char)R;
            rgb[out++] = (unsigned char)G;
            rgb[out++] = (unsigned char)B;

            C = Y1 - 16;
            R = (298 * C + 409 * E + 128) >> 8;
            G = (298 * C - 100 * D - 208 * E + 128) >> 8;
            B = (298 * C + 516 * D + 128) >> 8;
            if (R < 0) R = 0; if (R > 255) R = 255;
            if (G < 0) G = 0; if (G > 255) G = 255;
            if (B < 0) B = 0; if (B > 255) B = 255;
            rgb[out++] = (unsigned char)R;
            rgb[out++] = (unsigned char)G;
            rgb[out++] = (unsigned char)B;
        }
    }
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "Options:\n"
        "  -d, --device PATH       Video device (default: /dev/video0)\n"
        "  -o, --output FILE       Output MPEG file (default: spy.mpg)\n"
        "  -w, --width N           Width (default: 640)\n"
        "  -h, --height N          Height (default: 480)\n"
        "  -f, --fps N             Frames per second (default: 30)\n"
        "  -c, --comp FLOAT        Compression multiplier 0.1..10.0 (default: 0.1)\n"
        "  --chroma-const          Force chroma to constant 128 (reduces size)\n"
        "  --grayscale             Force grayscale output (chroma constant)\n"
        "  --help                  Show this help\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *devname = "/dev/video0";
    const char *outname = "spy.mpg";
    int width = 640;
    int height = 480;
    int fps = 30;
    int fd = -1;
    struct buffer *buffers = NULL;
    unsigned int n_buffers = 0;
    FILE *outfp = NULL;
    unsigned long frames = 0;
    unsigned long bytes_written = 0;

    /* parse command line options with defaults so program runs without args */
    static struct option long_options[] = {
        {"device", required_argument, 0, 'd'},
        {"output", required_argument, 0, 'o'},
        {"width", required_argument, 0, 'w'},
        {"height", required_argument, 0, 'h'},
        {"fps", required_argument, 0, 'f'},
        {"comp", required_argument, 0, 'c'},
        {"chroma-const", no_argument, 0, 1001},
        {"grayscale", no_argument, 0, 1002},
        {"help", no_argument, 0, 1003},
        {0,0,0,0}
    };
    int opt;
    int option_index = 0;
    while ((opt = getopt_long(argc, argv, "d:o:w:h:f:c:", long_options, &option_index)) != -1) {
        switch (opt) {
            case 'd': devname = optarg; break;
            case 'o': outname = optarg; break;
            case 'w': width = atoi(optarg); if (width <= 0) width = 640; break;
            case 'h': height = atoi(optarg); if (height <= 0) height = 480; break;
            case 'f': fps = atoi(optarg); if (fps <= 0) fps = 30; break;
            case 'c': {
                float v = atof(optarg);
                if (v > 0.0f && v <= 10.0f) g_jo_comp = v;
                break;
            }
            case 1001: g_jo_chroma_constant = 1; break;
            case 1002: g_jo_grayscale = 1; g_jo_chroma_constant = 1; break;
            case 1003:
            default:
                print_usage(argv[0]);
                return 0;
        }
    }

    /* clamp comp to reasonable range */
    if (g_jo_comp <= 0.0f) g_jo_comp = 0.1f;
    if (g_jo_comp > 10.0f) g_jo_comp = 10.0f;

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

    printf("Capturing %dx%d at %dfps from %s -> %s\n", width, height, fps, devname, outname);
    printf("Compression multiplier (default 0.1): %.3f  Chroma-const: %d  Grayscale: %d\n", g_jo_comp, g_jo_chroma_constant, g_jo_grayscale);
    fflush(stdout);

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
            yuyv_to_rgb24((unsigned char*)buffers[buf.index].start, rgbbuf, width, height);
            long before = ftell(outfp);
            jo_write_mpeg(outfp, rgbbuf, width, height, fps);
            long after = ftell(outfp);
            if (before >= 0 && after >= 0) bytes_written += (unsigned long)(after - before);
            frames++;
        }

        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF requeue");
            break;
        }
    }

    printf("\nShutting down capture...\n");
    fflush(stdout);

    free(rgbbuf);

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
