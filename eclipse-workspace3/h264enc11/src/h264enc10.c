// h264e_v4l2_mp4.c
// Integrated H.264 encoder (v4l2 capture) + minimal MP4 muxer (no FFmpeg).
// Graceful SIGINT handling: on Ctrl+C the program finalizes MP4 (patch mdat + write moov).
// This version extracts SPS/PPS and parses SPS to set correct width/height and avcC fields.
// Usage: ./h264e_v4l2_mp4 /dev/video0 out.mp4

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <linux/videodev2.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <signal.h>

#define MINIH264_IMPLEMENTATION
//#define MINIH264_ONLY_SIMD
#include "minih264e.h"

#define DEFAULT_GOP 20
#define DEFAULT_QP 33
#define DEFAULT_DENOISE 0

#define ENABLE_TEMPORAL_SCALABILITY 0
#define MAX_LONG_TERM_FRAMES        8

#define DEFAULT_MAX_FRAMES  99999

H264E_create_param_t create_param;
H264E_run_param_t run_param;
H264E_io_yuv_t yuv;
uint8_t *buf_in, *buf_save;
uint8_t *coded_data;
FILE *fin, *fout;
int sizeof_coded_data, frame_size, g_w, g_h, _qp;

#ifdef _WIN32
#define ALIGNED_ALLOC(n, size) malloc(size)
#else
#define ALIGNED_ALLOC(n, size) aligned_alloc(n, (size + n - 1)/n*n)
#endif

#if H264E_MAX_THREADS
#include "system.h"
typedef struct
{
    void *event_start;
    void *event_done;
    void (*callback)(void*);
    void *job;
    void *thread;
    int terminated;
} h264e_thread_t;

static THREAD_RET THRAPI minih264_thread_func(void *arg)
{
    h264e_thread_t *t = (h264e_thread_t *)arg;
    thread_name("h264");
    for (;;)
    {
        event_wait(t->event_start, INFINITE);
        if (t->terminated)
            break;
        t->callback(t->job);
        event_set(t->event_done);
    }
    return 0;
}

void *h264e_thread_pool_init(int max_threads)
{
    int i;
    h264e_thread_t *threads = (h264e_thread_t *)calloc(sizeof(h264e_thread_t), max_threads);
    if (!threads)
        return 0;
    for (i = 0; i < max_threads; i++)
    {
        h264e_thread_t *t = threads + i;
        t->event_start = event_create(0, 0);
        t->event_done  = event_create(0, 0);
        t->thread = thread_create(minih264_thread_func, t);
    }
    return threads;
}

void h264e_thread_pool_close(void *pool, int max_threads)
{
    int i;
    h264e_thread_t *threads = (h264e_thread_t *)pool;
    for (i = 0; i < max_threads; i++)
    {
        h264e_thread_t *t = threads + i;
        t->terminated = 1;
        event_set(t->event_start);
        thread_wait(t->thread);
        thread_close(t->thread);
        event_destroy(t->event_start);
        event_destroy(t->event_done);
    }
    free(pool);
}

void h264e_thread_pool_run(void *pool, void (*callback)(void*), void *callback_job[], int njobs)
{
    h264e_thread_t *threads = (h264e_thread_t*)pool;
    int i;
    for (i = 0; i < njobs; i++)
    {
        h264e_thread_t *t = threads + i;
        t->callback = (void (*)(void *))callback;
        t->job = callback_job[i];
        event_set(t->event_start);
    }
    for (i = 0; i < njobs; i++)
    {
        h264e_thread_t *t = threads + i;
        event_wait(t->event_done, INFINITE);
    }
}
#endif

struct
{
    const char *input_file;
    const char *output_file;
    int gen, gop, qp, kbps, max_frames, threads, speed, denoise, stats, psnr;
} cmdline[1];

typedef struct
{
    const char *size_name;
    int g_w;
    int h;
} frame_size_descriptor_t;

static const frame_size_descriptor_t g_frame_size_descriptor[] =
{
    {"sqcif",  128,   96},
    { "qvga",  320,  240},
    { "svga",  800,  600},
    { "4vga", 1280,  960},
    { "sxga", 1280, 1024},
    {  "xga", 1024,  768},
    {  "vga",  640,  480},
    { "qcif",  176,  144},
    { "4cif",  704,  576},
    { "4sif",  704,  480},
    {  "cif",  352,  288},
    {  "sif",  352,  240},
    {  "pal",  720,  576},
    { "ntsc",  720,  480},
    {   "d1",  720,  480},
    {"16cif", 1408, 1152},
    {"16sif", 1408,  960},
    { "720p", 1280,  720},
    {"4SVGA", 1600, 1200},
    { "4XGA", 2048, 1536},
    {"16VGA", 2560, 1920},
    {"16VGA", 2560, 1920},
    {NULL, 0, 0},
};

static int guess_format_from_name(const char *file_name, int *w, int *h)
{
    int i = (int)strlen(file_name);
    int found = 0;
    while(--i >= 0)
    {
        const frame_size_descriptor_t *fmt = g_frame_size_descriptor;
        const char *p = file_name + i;
        int prev_found = found;
        found = 0;
        if (*p >= '0' && *p <= '9')
        {
            char * end;
            int width = strtoul(p, &end, 10);
            if (width && (*end == 'x' || *end == 'X') && (end[1] >= '1' && end[1] <= '9'))
            {
                int height = strtoul(end + 1, &end, 10);
                if (height)
                {
                    *w = width;
                    *h = height;
                    found = 1;
                }
            }
        }
        do
        {
            if (!strncmp(file_name + i, fmt->size_name, strlen(fmt->size_name)))
            {
                *w = fmt->g_w;
                *h = fmt->h;
                found = 1;
            }
        } while((++fmt)->size_name);

        if (!found && prev_found)
        {
            return prev_found;
        }
    }
    return found;
}

static int str_equal(const char *pattern, char **p)
{
    if (!strncmp(pattern, *p, strlen(pattern)))
    {
        *p += strlen(pattern);
        return 1;
    } else
    {
        return 0;
    }
}

static int read_cmdline_options(int argc, char *argv[])
{
    int i;
    memset(cmdline, 0, sizeof(*cmdline));
    cmdline->gop = DEFAULT_GOP;
    cmdline->qp = DEFAULT_QP;
    cmdline->max_frames = DEFAULT_MAX_FRAMES;
    cmdline->kbps = 0;
    cmdline->denoise = DEFAULT_DENOISE;
    for (i = 1; i < argc; i++)
    {
        char *p = argv[i];
        if (*p == '-')
        {
            p++;
            if (str_equal(("gen"), &p))
            {
                cmdline->gen = 1;
            } else if (str_equal(("gop"), &p))
            {
                cmdline->gop = atoi(p);
            } else if (str_equal(("qp"), &p))
            {
                cmdline->qp = atoi(p);
            } else if (str_equal(("kbps"), &p))
            {
                cmdline->kbps = atoi(p);
            } else if (str_equal(("maxframes"), &p))
            {
                cmdline->max_frames = atoi(p);
            } else if (str_equal(("threads"), &p))
            {
                cmdline->threads = atoi(p);
            } else if (str_equal(("speed"), &p))
            {
                cmdline->speed = atoi(p);
            } else if (str_equal(("denoise"), &p))
            {
                cmdline->denoise = 1;
            } else if (str_equal(("stats"), &p))
            {
                cmdline->stats = 1;
            } else if (str_equal(("psnr"), &p))
            {
                cmdline->psnr = 1;
            } else
            {
                printf("ERROR: Unknown option %s\n", p - 1);
                return 0;
            }
        } else if (!cmdline->input_file && !cmdline->gen)
        {
            cmdline->input_file = p;
        } else if (!cmdline->output_file)
        {
            cmdline->output_file = p;
        } else
        {
            printf("ERROR: Unknown option %s\n", p);
            return 0;
        }
    }
    if (!cmdline->input_file && !cmdline->gen)
    {
        printf("Usage:\n"
               "    h264e_test [options] <input[frame_size].yuv or /dev/video0> <output.mp4>\n"
               "Options:\n"
               "    -gen            - generate input instead of passing <input.yuv>\n"
               "    -gop<n>         - key frame period >= 0\n"
               "    -qp<n>          - set QP [10..51]\n"
               "    -kbps<n>        - set bitrate (fps=30 assumed)\n"
               "    -maxframes<n>   - encode no more than given number of frames\n"
               "    -threads<n>     - use <n> threads for encode\n"
               "    -speed<n>       - speed [0..10], 0 means best quality\n"
               "    -denoise        - use temporal noise supression\n"
               "    -stats          - print frame statistics\n"
               "    -psnr           - print psnr statistics\n");
        return 0;
    }
    return 1;
}

typedef struct
{
    double psnr[4];
    double kpbs_30fps;
    double psnr_to_logkbps_ratio;
    double psnr_to_kbps_ratio;
} rd_t;

static struct
{
    double noise[4];
    double count[4];
    double bytes;
    int frames;
} g_psnr;

static void psnr_init()
{
    memset(&g_psnr, 0, sizeof(g_psnr));
}

static void psnr_add(unsigned char *p0, unsigned char *p1, int w, int h, int bytes)
{
    int i, k;
    for (k = 0; k < 3; k++)
    {
        double s = 0;
        for (i = 0; i < w*h; i++)
        {
            int d = *p0++ - *p1++;
            s += d*d;
        }
        g_psnr.count[k] += w*h;
        g_psnr.noise[k] += s;
        if (!k) w >>= 1, h >>= 1;
    }
    g_psnr.count[3] = g_psnr.count[0] + g_psnr.count[1] + g_psnr.count[2];
    g_psnr.noise[3] = g_psnr.noise[0] + g_psnr.noise[1] + g_psnr.noise[2];
    g_psnr.frames++;
    g_psnr.bytes += bytes;
}

static rd_t psnr_get()
{
    int i;
    rd_t rd;
    double fps = 30;
    double realkbps = g_psnr.bytes*8./((double)g_psnr.frames/(fps))/1000;
    double db = 10*log10(255.*255/(g_psnr.noise[0]/g_psnr.count[0]));
    for (i = 0; i < 4; i++)
    {
        rd.psnr[i] = 10*log10(255.*255/(g_psnr.noise[i]/g_psnr.count[i]));
    }
    rd.psnr_to_kbps_ratio = 10*log10((double)g_psnr.count[0]*g_psnr.count[0]*3/2 * 255*255/(g_psnr.noise[0] * g_psnr.bytes));
    rd.psnr_to_logkbps_ratio = db / log10(realkbps);
    rd.kpbs_30fps = realkbps;
    return rd;
}

static void psnr_print(rd_t rd)
{
    int i;
    printf("%5.0f kbps@30fps  ", rd.kpbs_30fps);
    for (i = 0; i < 3; i++)
    {
        printf(" %s=%.2f db ", i ? (i == 1 ? "UPSNR" : "VPSNR") : "YPSNR", rd.psnr[i]);
    }
    printf("  %6.2f db/rate ", rd.psnr_to_kbps_ratio);
    printf("  %6.3f db/lgrate ", rd.psnr_to_logkbps_ratio);
    printf("  \n");
}

/* V4L2 capture helpers */
struct v4l2_buffer_info {
    void *start;
    size_t length;
};

static int v4l2_fd = -1;
static struct v4l2_buffer_info *v4l2_buffers = NULL;
static unsigned int v4l2_nbuffers = 0;

static volatile sig_atomic_t stop_flag = 0;
static void sigint_handler(int signum) { (void)signum; stop_flag = 1; }

static int v4l2_init(const char *devname, int width, int height)
{
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    int i;

    v4l2_fd = open(devname, O_RDWR | O_NONBLOCK, 0);
    if (v4l2_fd < 0) {
        perror("Opening video device");
        return -1;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;

    if (ioctl(v4l2_fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("Setting Pixel Format");
        close(v4l2_fd);
        v4l2_fd = -1;
        return -1;
    }

    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(v4l2_fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("Requesting Buffer");
        close(v4l2_fd);
        v4l2_fd = -1;
        return -1;
    }

    v4l2_nbuffers = req.count;
    v4l2_buffers = calloc(req.count, sizeof(*v4l2_buffers));
    for (i = 0; i < (int)req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(v4l2_fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("Querying Buffer");
            return -1;
        }
        v4l2_buffers[i].length = buf.length;
        v4l2_buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, v4l2_fd, buf.m.offset);
        if (v4l2_buffers[i].start == MAP_FAILED) {
            perror("mmap");
            return -1;
        }
    }

    for (i = 0; i < (int)req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(v4l2_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            return -1;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(v4l2_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        return -1;
    }

    return 0;
}

static void v4l2_close_device()
{
    if (v4l2_fd >= 0) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(v4l2_fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < v4l2_nbuffers; ++i) {
            if (v4l2_buffers[i].start)
                munmap(v4l2_buffers[i].start, v4l2_buffers[i].length);
        }
        free(v4l2_buffers);
        close(v4l2_fd);
        v4l2_fd = -1;
    }
}

/* Convert YUYV422 (packed) to YUV420p (planar) */
static void yuyv_to_yuv420p(const uint8_t *yuyv, uint8_t *yuv420, int width, int height)
{
    int frame_size = width * height;
    uint8_t *y_plane = yuv420;
    uint8_t *u_plane = yuv420 + frame_size;
    uint8_t *v_plane = u_plane + frame_size / 4;

    const uint8_t *p = yuyv;
    int row, col;
    // Fill Y plane
    for (row = 0; row < height; ++row) {
        for (col = 0; col < width; col += 2) {
            uint8_t y0 = *p++;
            uint8_t u  = *p++;
            uint8_t y1 = *p++;
            uint8_t v  = *p++;
            y_plane[row * width + col] = y0;
            y_plane[row * width + col + 1] = y1;
            (void)u; (void)v;
        }
    }
    // Fill U and V (4:2:0) by averaging 2x2 blocks
    for (row = 0; row < height; row += 2) {
        for (col = 0; col < width; col += 2) {
            int r;
            int sum_u = 0, sum_v = 0, cnt = 0;
            for (r = 0; r < 2; ++r) {
                const uint8_t *pp = yuyv + ((row + r) * width + col) * 2;
                uint8_t u0 = pp[1];
                uint8_t v0 = pp[3];
                uint8_t u1 = pp[5];
                uint8_t v1 = pp[7];
                sum_u += u0 + u1;
                sum_v += v0 + v1;
                cnt += 2;
            }
            int u_avg = (sum_u + cnt/2) / cnt;
            int v_avg = (sum_v + cnt/2) / cnt;
            int uv_index = (row/2) * (width/2) + (col/2);
            u_plane[uv_index] = (uint8_t)u_avg;
            v_plane[uv_index] = (uint8_t)v_avg;
        }
    }
}

/* Read one frame from V4L2 into buf_in (YUV420p) */
static int v4l2_read_frame_to_yuv420(uint8_t *dst_yuv420, int width, int height)
{
    struct v4l2_buffer buf;
    fd_set fds;
    struct timeval tv;
    int r;

    FD_ZERO(&fds);
    FD_SET(v4l2_fd, &fds);
    tv.tv_sec = 2;
    tv.tv_usec = 0;

    for (;;)
    {
        r = select(v4l2_fd + 1, &fds, NULL, NULL, &tv);
        if (r < 0)
        {
            if (errno == EINTR)
            {
                if (stop_flag) return -1;
                continue;
            }
            return -1;
        }
        break;
    }
    if (r == 0) return -1;

    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    if (ioctl(v4l2_fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN) return 0;
        perror("VIDIOC_DQBUF");
        return -1;
    }

    // Convert packed YUYV to planar YUV420
    yuyv_to_yuv420p((uint8_t*)v4l2_buffers[buf.index].start, dst_yuv420, width, height);

    if (ioctl(v4l2_fd, VIDIOC_QBUF, &buf) < 0) {
        perror("VIDIOC_QBUF");
        return -1;
    }
    return 1;
}

static int pixel_of_chessboard(double x, double y)
{
    int mid = (fabs(x ) < 4 && fabs(y) < 4);
    int i = (int)(x);
    int j = (int)(y);
    int black = (mid) ? 128 : i/16;
    int white = (mid) ? 128 : 255 - j/16;
    int c00 = (((i >> 4) + (j >> 4)) & 1) ? white : black;
    int c01 = ((((i + 1)>> 4) + (j >> 4)) & 1) ? white : black;
    int c10 = (((i >> 4) + ((j + 1) >> 4)) & 1) ? white : black;
    int c11 = ((((i + 1) >> 4) + ((j + 1) >> 4)) & 1) ? white : black;
    int s    = (int)((c00 * (1 - (x - i)) + c01*(x - i))*(1 - (y - j)) +
                     (c10 * (1 - (x - i)) + c11*(x - i))*((y - j)) + 0.5);
    return s < 0 ? 0 : s > 255 ? 255 : s;
}

static void gen_chessboard_rot(unsigned char *p, int w, int h, int frm)
{
    int r, c;
    double x, y;
    double co = cos(.01*frm);
    double si = sin(.01*frm);
    int hw = w >> 1;
    int hh = h >> 1;
    for (r = 0; r < h; r++)
    {
        for (c = 0; c < w; c++)
        {
            x =  co*(c - hw) + si*(r - hh);
            y = -si*(c - hw) + co*(r - hh);
            p[r*w + c] = pixel_of_chessboard(x, y);
        }
    }
}

/* ---------------- Minimal MP4 muxer helpers ---------------- */

typedef struct {
    uint32_t size;
    int is_key;
    uint64_t offset;
} sample_t;

typedef struct {
    sample_t *samples;
    size_t count;
    size_t capacity;
} sample_list_t;

static void samples_init(sample_list_t *sl) { sl->samples = NULL; sl->count = 0; sl->capacity = 0; }
static void samples_push(sample_list_t *sl, sample_t s) {
    if (sl->count + 1 > sl->capacity) {
        sl->capacity = sl->capacity ? sl->capacity * 2 : 256;
        sl->samples = (sample_t*)realloc(sl->samples, sl->capacity * sizeof(sample_t));
    }
    sl->samples[sl->count++] = s;
}
static void samples_free(sample_list_t *sl) { free(sl->samples); sl->samples = NULL; sl->count = sl->capacity = 0; }

static void write_u32(FILE *f, uint32_t v) {
    uint8_t b[4] = { (v>>24)&0xFF, (v>>16)&0xFF, (v>>8)&0xFF, v&0xFF };
    fwrite(b,1,4,f);
}
static void write_u64(FILE *f, uint64_t v) {
    uint8_t b[8] = {
        (v>>56)&0xFF,(v>>48)&0xFF,(v>>40)&0xFF,(v>>32)&0xFF,
        (v>>24)&0xFF,(v>>16)&0xFF,(v>>8)&0xFF,v&0xFF
    };
    fwrite(b,1,8,f);
}
static void write_u16(FILE *f, uint16_t v) {
    uint8_t b[2] = { (v>>8)&0xFF, v&0xFF };
    fwrite(b,1,2,f);
}
static void write_bytes(FILE *f, const void *p, size_t n) { fwrite(p,1,n,f); }

static long write_box_header(FILE *f, const char *type) {
    long pos = ftell(f);
    write_u32(f, 0);
    write_bytes(f, type, 4);
    return pos;
}
static void patch_box_size(FILE *f, long size_pos) {
    long cur = ftell(f);
    uint32_t size = (uint32_t)(cur - size_pos);
    fseek(f, size_pos, SEEK_SET);
    write_u32(f, size);
    fseek(f, cur, SEEK_SET);
}

static void write_ftyp(FILE *f) {
    long p = write_box_header(f, "ftyp");
    write_bytes(f, "isom", 4);
    write_u32(f, 0x200);
    write_bytes(f, "isom", 4);
    write_bytes(f, "iso2", 4);
    write_bytes(f, "avc1", 4);
    write_bytes(f, "mp41", 4);
    patch_box_size(f, p);
}

/* find Annex-B start code in buffer */
static uint8_t *find_start_code_in_buf(uint8_t *buf, uint8_t *end) {
    uint8_t *p = buf;
    while (p + 3 <= end) {
        if (p[0]==0x00 && p[1]==0x00 && p[2]==0x01) return p;
        if (p + 4 <= end && p[0]==0x00 && p[1]==0x00 && p[2]==0x00 && p[3]==0x01) return p;
        p++;
    }
    return NULL;
}

/* build avcC from SPS/PPS payloads (no start codes, no NAL header) */
static int build_avcc_from_rbsp(uint8_t *sps_rbsp, int sps_size, uint8_t *pps_rbsp, int pps_size, uint8_t **out, int *out_size) {
    if (!sps_rbsp || !pps_rbsp) return -1;
    int size = 7 + 2 + sps_size + 1 + 2 + pps_size;
    uint8_t *buf = (uint8_t*)malloc(size);
    if (!buf) return -1;
    uint8_t *p = buf;
    *p++ = 0x01; // configurationVersion
    // profile/compat/level from SPS rbsp bytes 1..3 (they are profile_idc, constraint_set_flags, level_idc)
    if (sps_size >= 4) {
        *p++ = sps_rbsp[1];
        *p++ = sps_rbsp[2];
        *p++ = sps_rbsp[3];
    } else {
        *p++ = 0x42; *p++ = 0x00; *p++ = 0x1f;
    }
    *p++ = 0xFF; // lengthSizeMinusOne (4 bytes)
    *p++ = 0xE1; // numOfSPS (1)
    *p++ = (sps_size >> 8) & 0xFF; *p++ = sps_size & 0xFF;
    memcpy(p, sps_rbsp, sps_size); p += sps_size;
    *p++ = 0x01; // numOfPPS
    *p++ = (pps_size >> 8) & 0xFF; *p++ = pps_size & 0xFF;
    memcpy(p, pps_rbsp, pps_size); p += pps_size;
    *out = buf; *out_size = (int)(p - buf);
    return 0;
}

/* write NALs from coded_data into mdat as length-prefixed NALs.
 * Extract first SPS/PPS and detect IDR (nal type 5).
 * When extracting SPS/PPS we store the full NAL (including header) in *sps_nal / *pps_nal.
 */
static size_t write_nals_to_mdat(FILE *out, uint8_t *buf, int buf_size, int *is_key,
                                 uint8_t **sps_nal, int *sps_nal_size,
                                 uint8_t **pps_nal, int *pps_nal_size)
{
    uint8_t *p = buf;
    uint8_t *end = buf + buf_size;
    size_t written = 0;
    *is_key = 0;

    uint8_t *sc = find_start_code_in_buf(p, end);
    if (!sc) {
        /* assume already length-prefixed (4-byte lengths). Write as-is and scan */
        fwrite(buf, 1, buf_size, out);
        written = buf_size;
        uint8_t *q = buf;
        while (q + 4 <= end) {
            uint32_t nal_len = (q[0]<<24)|(q[1]<<16)|(q[2]<<8)|q[3];
            q += 4;
            if (q + nal_len > end) break;
            int nal_type = q[0] & 0x1F;
            if (nal_type == 5) *is_key = 1;
            if (nal_type == 7 && sps_nal && !*sps_nal) {
                *sps_nal = (uint8_t*)malloc(nal_len + 1);
                (*sps_nal)[0] = q[-1]; // previous byte is NAL header? in length-prefixed case header is q[0]
                memcpy(*sps_nal, q, nal_len);
                *sps_nal_size = nal_len;
            }
            if (nal_type == 8 && pps_nal && !*pps_nal) {
                *pps_nal = (uint8_t*)malloc(nal_len + 1);
                memcpy(*pps_nal, q, nal_len);
                *pps_nal_size = nal_len;
            }
            q += nal_len;
        }
        return written;
    }

    while (1) {
        uint8_t *start = find_start_code_in_buf(p, end);
        if (!start) break;
        int sc_len = 3;
        if (start + 3 < end && start[0]==0x00 && start[1]==0x00 && start[2]==0x00 && start[3]==0x01) sc_len = 4;
        uint8_t *nal_start = start + sc_len;
        uint8_t *next = find_start_code_in_buf(nal_start, end);
        uint8_t *nal_end = next ? next : end;
        int nal_size = (int)(nal_end - nal_start);
        if (nal_size <= 0) { p = nal_end; if (!next) break; else continue; }
        int nal_type = nal_start[0] & 0x1F;
        write_u32(out, (uint32_t)nal_size);
        write_bytes(out, nal_start, nal_size);
        written += 4 + nal_size;
        if (nal_type == 5) *is_key = 1;
        if (nal_type == 7 && sps_nal && !*sps_nal) {
            *sps_nal = (uint8_t*)malloc(nal_size + 1);
            memcpy(*sps_nal, nal_start, nal_size);
            *sps_nal_size = nal_size;
        }
        if (nal_type == 8 && pps_nal && !*pps_nal) {
            *pps_nal = (uint8_t*)malloc(nal_size + 1);
            memcpy(*pps_nal, nal_start, nal_size);
            *pps_nal_size = nal_size;
        }
        p = nal_end;
        if (!next) break;
    }
    return written;
}

/* If SPS/PPS were not captured during encoding, scan the written mdat region to extract them.
 * mdat_start and mdat_end are file offsets (bytes) of the mdat payload region.
 */
static int extract_sps_pps_from_mdat(FILE *f, long mdat_start, long mdat_end,
                                     uint8_t **sps_nal, int *sps_nal_size,
                                     uint8_t **pps_nal, int *pps_nal_size)
{
    if (!f) return -1;
    if (mdat_end <= mdat_start) return -1;
    if (fseek(f, mdat_start, SEEK_SET) != 0) return -1;
    long pos = mdat_start;
    while (pos + 4 <= mdat_end) {
        uint8_t lenb[4];
        if (fread(lenb, 1, 4, f) != 4) break;
        pos += 4;
        uint32_t nal_len = (lenb[0]<<24)|(lenb[1]<<16)|(lenb[2]<<8)|lenb[3];
        if (nal_len == 0 || pos + nal_len > mdat_end) break;
        uint8_t *nal = (uint8_t*)malloc(nal_len);
        if (!nal) return -1;
        if (fread(nal, 1, nal_len, f) != nal_len) { free(nal); break; }
        int nal_type = nal[0] & 0x1F;
        if (nal_type == 7 && sps_nal && !*sps_nal) {
            *sps_nal = nal;
            *sps_nal_size = nal_len;
            nal = NULL;
        } else if (nal_type == 8 && pps_nal && !*pps_nal) {
            *pps_nal = nal;
            *pps_nal_size = nal_len;
            nal = NULL;
        }
        if (nal) free(nal);
        pos += nal_len;
        if (*sps_nal && *pps_nal) return 0;
    }
    return (*sps_nal && *pps_nal) ? 0 : -1;
}

/* Remove emulation_prevention_three_byte (0x03) from RBSP */
static uint8_t *rbsp_from_ebsp(const uint8_t *ebsp, int ebsp_size, int *rbsp_size_out)
{
    uint8_t *rbsp = (uint8_t*)malloc(ebsp_size);
    if (!rbsp) return NULL;
    int w = 0;
    for (int i = 0; i < ebsp_size; ++i) {
        if (i+2 < ebsp_size && ebsp[i]==0x00 && ebsp[i+1]==0x00 && ebsp[i+2]==0x03) {
            rbsp[w++] = ebsp[i++];
            rbsp[w++] = ebsp[i++];
            i++; // skip 0x03
            continue;
        }
        rbsp[w++] = ebsp[i];
    }
    *rbsp_size_out = w;
    return rbsp;
}

/* Bitstream reader for RBSP to parse Exp-Golomb codes */
typedef struct {
    uint8_t *data;
    int size;
    int byte_pos;
    int bit_pos; // 0..7
} bs_t;

static void bs_init(bs_t *b, uint8_t *data, int size) { b->data = data; b->size = size; b->byte_pos = 0; b->bit_pos = 0; }
static int bs_read_bit(bs_t *b) {
    if (b->byte_pos >= b->size) return 0;
    int bit = (b->data[b->byte_pos] >> (7 - b->bit_pos)) & 1;
    b->bit_pos++;
    if (b->bit_pos == 8) { b->bit_pos = 0; b->byte_pos++; }
    return bit;
}
static uint32_t bs_read_bits(bs_t *b, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 1) | bs_read_bit(b);
    return v;
}
static uint32_t bs_read_ue(bs_t *b) {
    int zeros = 0;
    while (!bs_read_bit(b)) zeros++;
    uint32_t v = 1;
    for (int i = 0; i < zeros; ++i) v = (v << 1) | bs_read_bit(b);
    return v - 1;
}
static int32_t bs_read_se(bs_t *b) {
    uint32_t ue = bs_read_ue(b);
    int32_t val = (ue & 1) ? (int32_t)((ue + 1) / 2) : -(int32_t)(ue / 2);
    return val;
}

/* Parse SPS RBSP (without NAL header) to extract width/height and profile/level bytes.
 * Returns 0 on success and fills width/height and profile/compat/level (profile_idc, constraint_flags, level_idc).
 */
static int parse_sps_rbsp(uint8_t *rbsp, int rbsp_size, int *width, int *height, uint8_t *profile_idc, uint8_t *constraint_flags, uint8_t *level_idc)
{
    if (rbsp_size < 4) return -1;
    *profile_idc = rbsp[0];
    *constraint_flags = rbsp[1];
    *level_idc = rbsp[2];
    bs_t b; bs_init(&b, rbsp + 3, rbsp_size - 3); // start after profile/constraint/level? We'll follow spec carefully below.

    // For robust parsing, use a simple approach: parse as in H.264 SPS structure.
    // We'll reinitialize bit reader to start at rbsp[0] to read full fields properly.
    bs_init(&b, rbsp, rbsp_size);

    // profile_idc (8), constraint_set_flags (8), level_idc (8)
    uint32_t profile = bs_read_bits(&b, 8);
    uint32_t constraint = bs_read_bits(&b, 8);
    uint32_t level = bs_read_bits(&b, 8);
    (void)profile; (void)constraint; (void)level;

    uint32_t seq_parameter_set_id = bs_read_ue(&b);

    uint32_t chroma_format_idc = 1; // default 4:2:0
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44  || profile == 83  || profile == 86  || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        chroma_format_idc = bs_read_ue(&b);
        if (chroma_format_idc == 3) {
            (void)bs_read_bit(&b); // separate_colour_plane_flag
        }
        (void)bs_read_ue(&b); // bit_depth_luma_minus8
        (void)bs_read_ue(&b); // bit_depth_chroma_minus8
        (void)bs_read_bit(&b); // qpprime_y_zero_transform_bypass_flag
        uint32_t seq_scaling_matrix_present_flag = bs_read_bit(&b);
        if (seq_scaling_matrix_present_flag) {
            int loops = (chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < loops; ++i) {
                int seq_scaling_list_present_flag = bs_read_bit(&b);
                if (seq_scaling_list_present_flag) {
                    // skip scaling list (complex). We'll ignore content.
                    // For safety, we won't attempt to parse scaling list here.
                }
            }
        }
    }

    (void)bs_read_ue(&b); // log2_max_frame_num_minus4
    uint32_t pic_order_cnt_type = bs_read_ue(&b);
    if (pic_order_cnt_type == 0) {
        (void)bs_read_ue(&b); // log2_max_pic_order_cnt_lsb_minus4
    } else if (pic_order_cnt_type == 1) {
        (void)bs_read_bit(&b); // delta_pic_order_always_zero_flag
        (void)bs_read_se(&b); // offset_for_non_ref_pic
        (void)bs_read_se(&b); // offset_for_top_to_bottom_field
        uint32_t num_ref_frames_in_pic_order_cnt_cycle = bs_read_ue(&b);
        for (uint32_t i = 0; i < num_ref_frames_in_pic_order_cnt_cycle; ++i) (void)bs_read_se(&b);
    }
    (void)bs_read_ue(&b); // max_num_ref_frames
    (void)bs_read_bit(&b); // gaps_in_frame_num_value_allowed_flag

    uint32_t pic_width_in_mbs_minus1 = bs_read_ue(&b);
    uint32_t pic_height_in_map_units_minus1 = bs_read_ue(&b);
    uint32_t frame_mbs_only_flag = bs_read_bit(&b);
    if (!frame_mbs_only_flag) (void)bs_read_bit(&b); // mb_adaptive_frame_field_flag
    (void)bs_read_bit(&b); // direct_8x8_inference_flag

    uint32_t frame_crop_left_offset = 0, frame_crop_right_offset = 0, frame_crop_top_offset = 0, frame_crop_bottom_offset = 0;
    uint32_t frame_cropping_flag = bs_read_bit(&b);
    if (frame_cropping_flag) {
        frame_crop_left_offset = bs_read_ue(&b);
        frame_crop_right_offset = bs_read_ue(&b);
        frame_crop_top_offset = bs_read_ue(&b);
        frame_crop_bottom_offset = bs_read_ue(&b);
    }

    // compute width/height
    uint32_t width_val = (pic_width_in_mbs_minus1 + 1) * 16;
    uint32_t height_val = (pic_height_in_map_units_minus1 + 1) * 16 * (frame_mbs_only_flag ? 1 : 2);

    // apply cropping
    uint32_t crop_unit_x = 1;
    uint32_t crop_unit_y = 2 - frame_mbs_only_flag;
    if (chroma_format_idc == 1) { // 4:2:0
        crop_unit_x = 2;
        crop_unit_y = 2 * (2 - frame_mbs_only_flag);
    } else if (chroma_format_idc == 2) { // 4:2:2
        crop_unit_x = 2;
        crop_unit_y = 2 - frame_mbs_only_flag;
    } else { // 4:4:4
        crop_unit_x = 1;
        crop_unit_y = 2 - frame_mbs_only_flag;
    }

    width_val -= (frame_crop_left_offset + frame_crop_right_offset) * crop_unit_x;
    height_val -= (frame_crop_top_offset + frame_crop_bottom_offset) * crop_unit_y;

    *width = (int)width_val;
    *height = (int)height_val;
    *profile_idc = (uint8_t)rbsp[0];
    *constraint_flags = (uint8_t)rbsp[1];
    *level_idc = (uint8_t)rbsp[2];
    return 0;
}

/* write NALs from coded_data into mdat as length-prefixed NALs.
 * Extract first SPS/PPS and detect IDR (nal type 5).
 * When extracting SPS/PPS we store the full NAL (without NAL header) in *sps_rbsp / *pps_rbsp.
 */
static size_t write_nals_to_mdat_and_capture_rbsp(FILE *out, uint8_t *buf, int buf_size, int *is_key,
                                 uint8_t **sps_rbsp, int *sps_rbsp_size,
                                 uint8_t **pps_rbsp, int *pps_rbsp_size)
{
    uint8_t *p = buf;
    uint8_t *end = buf + buf_size;
    size_t written = 0;
    *is_key = 0;

    uint8_t *sc = find_start_code_in_buf(p, end);
    if (!sc) {
        /* assume already length-prefixed (4-byte lengths). Write as-is and scan */
        fwrite(buf, 1, buf_size, out);
        written = buf_size;
        uint8_t *q = buf;
        while (q + 4 <= end) {
            uint32_t nal_len = (q[0]<<24)|(q[1]<<16)|(q[2]<<8)|q[3];
            q += 4;
            if (q + nal_len > end) break;
            int nal_type = q[0] & 0x1F;
            if (nal_type == 5) *is_key = 1;
            if (nal_type == 7 && sps_rbsp && !*sps_rbsp) {
                int rbsp_sz = 0;
                uint8_t *rbsp = rbsp_from_ebsp(q+1, nal_len-1, &rbsp_sz);
                if (rbsp) { *sps_rbsp = rbsp; *sps_rbsp_size = rbsp_sz; }
            }
            if (nal_type == 8 && pps_rbsp && !*pps_rbsp) {
                int rbsp_sz = 0;
                uint8_t *rbsp = rbsp_from_ebsp(q+1, nal_len-1, &rbsp_sz);
                if (rbsp) { *pps_rbsp = rbsp; *pps_rbsp_size = rbsp_sz; }
            }
            q += nal_len;
        }
        return written;
    }

    while (1) {
        uint8_t *start = find_start_code_in_buf(p, end);
        if (!start) break;
        int sc_len = 3;
        if (start + 3 < end && start[0]==0x00 && start[1]==0x00 && start[2]==0x00 && start[3]==0x01) sc_len = 4;
        uint8_t *nal_start = start + sc_len;
        uint8_t *next = find_start_code_in_buf(nal_start, end);
        uint8_t *nal_end = next ? next : end;
        int nal_size = (int)(nal_end - nal_start);
        if (nal_size <= 0) { p = nal_end; if (!next) break; else continue; }
        int nal_type = nal_start[0] & 0x1F;
        // write length-prefixed payload (without start code)
        write_u32(out, (uint32_t)nal_size);
        write_bytes(out, nal_start, nal_size);
        written += 4 + nal_size;
        if (nal_type == 5) *is_key = 1;
        if (nal_type == 7 && sps_rbsp && !*sps_rbsp) {
            // nal_start[0] is NAL header; RBSP is nal_start+1, size nal_size-1
            int rbsp_sz = 0;
            uint8_t *rbsp = rbsp_from_ebsp(nal_start + 1, nal_size - 1, &rbsp_sz);
            if (rbsp) { *sps_rbsp = rbsp; *sps_rbsp_size = rbsp_sz; }
        }
        if (nal_type == 8 && pps_rbsp && !*pps_rbsp) {
            int rbsp_sz = 0;
            uint8_t *rbsp = rbsp_from_ebsp(nal_start + 1, nal_size - 1, &rbsp_sz);
            if (rbsp) { *pps_rbsp = rbsp; *pps_rbsp_size = rbsp_sz; }
        }
        p = nal_end;
        if (!next) break;
    }
    return written;
}

/* ---------------- main ---------------- */

int main(int argc, char *argv[])
{
    int i, frames = 0;
    const char *fnin, *fnout;
    int use_v4l2 = 0;

    if (!read_cmdline_options(argc, argv))
        return 1;
    fnin  = cmdline->input_file;
    fnout = cmdline->output_file;

    /* register SIGINT handler so Ctrl+C triggers graceful shutdown */
    signal(SIGINT, sigint_handler);

    if (!cmdline->gen)
    {
        if (!fnin || strcmp(fnin, "/dev/video0") == 0) {
            use_v4l2 = 1;
            g_w = 640;
            g_h = 480;
        } else {
            g_w = 352;
            g_h = 288;
            guess_format_from_name(fnin, &g_w, &g_h);
            fin = fopen(fnin, "rb");
            if (!fin)
            {
                printf("ERROR: cant open input file %s\n", fnin);
                return 1;
            }
        }
    } else
    {
        g_w = 1024;
        g_h = 768;
    }

    if (!fnout)
        fnout = "out.mp4";

    /* MP4 setup: open file, write ftyp + mdat placeholder */
    fout = fopen(fnout, "wb+");
    if (!fout)
    {
        printf("ERROR: cant open output file %s\n", fnout);
        return 1;
    }
    write_ftyp(fout);
    long mdat_size_pos = write_box_header(fout, "mdat");
    long mdat_payload_start = ftell(fout);
    uint64_t current_mdat_pos = mdat_payload_start;

    /* sample list and SPS/PPS RBSP holders */
    sample_list_t samples; samples_init(&samples);
    uint8_t *first_sps_rbsp = NULL, *first_pps_rbsp = NULL;
    int first_sps_rbsp_size = 0, first_pps_rbsp_size = 0;

    create_param.enableNEON = 1;
#if H264E_SVC_API
    create_param.num_layers = 1;
    create_param.inter_layer_pred_flag = 0;
#endif
    create_param.gop = cmdline->gop;
    create_param.height = g_h;
    create_param.width  = g_w;
    create_param.max_long_term_reference_frames = 0;
#if ENABLE_TEMPORAL_SCALABILITY
    create_param.max_long_term_reference_frames = MAX_LONG_TERM_FRAMES;
#endif
    create_param.fine_rate_control_flag = 0;
    create_param.const_input_flag = cmdline->psnr ? 0 : 1;
    create_param.vbv_size_bytes = cmdline->kbps*1000/8*2;
    create_param.temporal_denoise_flag = cmdline->denoise;

#if H264E_MAX_THREADS
    void *thread_pool = NULL;
    create_param.max_threads = cmdline->threads;
    if (cmdline->threads)
    {
        thread_pool = h264e_thread_pool_init(cmdline->threads);
        create_param.token = thread_pool;
        create_param.run_func_in_thread = h264e_thread_pool_run;
    }
#endif

    frame_size = g_w*g_h*3/2;
    buf_in   = (uint8_t*)ALIGNED_ALLOC(64, frame_size);
    buf_save = (uint8_t*)ALIGNED_ALLOC(64, frame_size);

    if (!buf_in || !buf_save)
    {
        printf("ERROR: not enough memory\n");
        return 1;
    }

    {
        int sum_bytes = 0;
        int max_bytes = 0;
        int min_bytes = 10000000;
        int sizeof_persist = 0, sizeof_scratch = 0, error;
        H264E_persist_t *enc = NULL;
        H264E_scratch_t *scratch = NULL;
        if (cmdline->psnr)
            psnr_init();

        error = H264E_sizeof(&create_param, &sizeof_persist, &sizeof_scratch);
        if (error)
        {
            printf("H264E_init error = %d\n", error);
            return 0;
        }
        printf("sizeof_persist = %d sizeof_scratch = %d\n", sizeof_persist, sizeof_scratch);
        enc     = (H264E_persist_t *)ALIGNED_ALLOC(64, sizeof_persist);
        scratch = (H264E_scratch_t *)ALIGNED_ALLOC(64, sizeof_scratch);
        error = H264E_init(enc, &create_param);

        if (fin)
            fseek(fin, 0, SEEK_SET);

        if (use_v4l2) {
            if (v4l2_init("/dev/video0", g_w, g_h) < 0) {
                fprintf(stderr, "Failed to init /dev/video0\n");
                return 1;
            }
        }

        for (i = 0; cmdline->max_frames; i++)
        {
            if (stop_flag) {
                /* Ctrl+C pressed: break and finalize MP4 */
                break;
            }

            if (!fin && !use_v4l2)
            {
                if (i > 300) break;
                memset(buf_in + g_w*g_h, 128, g_w*g_h/2);
                gen_chessboard_rot(buf_in, g_w, g_h, i);
            }
            else if (use_v4l2)
            {
                int r = v4l2_read_frame_to_yuv420(buf_in, g_w, g_h);
                if (r <= 0) {
                    if (r < 0) break;
                    --i;
                    continue;
                }
            }
            else
            {
                if (!fread(buf_in, frame_size, 1, fin)) break;
            }

            if (cmdline->psnr)
                memcpy(buf_save, buf_in, frame_size);

            yuv.yuv[0] = buf_in; yuv.stride[0] = g_w;
            yuv.yuv[1] = buf_in + g_w*g_h; yuv.stride[1] = g_w/2;
            yuv.yuv[2] = buf_in + g_w*g_h*5/4; yuv.stride[2] = g_w/2;

            run_param.frame_type = 0;
            run_param.encode_speed = cmdline->speed;

            if (cmdline->kbps)
            {
                run_param.desired_frame_bytes = cmdline->kbps*1000/8/30;
                run_param.qp_min = 10;
                run_param.qp_max = 50;
            } else
            {
                run_param.qp_min = run_param.qp_max = cmdline->qp;
            }

            error = H264E_encode(enc, scratch, &run_param, &yuv, &coded_data, &sizeof_coded_data);
            assert(!error);

            if (i)
            {
                sum_bytes += sizeof_coded_data - 4;
                if (min_bytes > sizeof_coded_data - 4) min_bytes = sizeof_coded_data - 4;
                if (max_bytes < sizeof_coded_data - 4) max_bytes = sizeof_coded_data - 4;
            }

            if (cmdline->stats)
                printf("frame=%d, bytes=%d\n", frames++, sizeof_coded_data);

            /* MP4: write coded_data into mdat as length-prefixed NALs and record sample.
             * Capture SPS/PPS RBSP (without NAL header) when they appear.
             */
            if (fout)
            {
                int is_key = 0;
                size_t bytes_written = write_nals_to_mdat_and_capture_rbsp(fout, coded_data, sizeof_coded_data, &is_key,
                                                         &first_sps_rbsp, &first_sps_rbsp_size,
                                                         &first_pps_rbsp, &first_pps_rbsp_size);
                sample_t s;
                s.size = (uint32_t)bytes_written;
                s.is_key = is_key;
                s.offset = current_mdat_pos;
                samples_push(&samples, s);
                current_mdat_pos += bytes_written;

                /* If we just captured SPS RBSP, parse it to get width/height and update avc1 fields */
                if (first_sps_rbsp && first_sps_rbsp_size && (g_w == 640 && g_h == 480 || g_w == 352 && g_h == 288)) {
                    int parsed_w = 0, parsed_h = 0;
                    uint8_t prof=0, cons=0, lev=0;
                    if (parse_sps_rbsp(first_sps_rbsp, first_sps_rbsp_size, &parsed_w, &parsed_h, &prof, &cons, &lev) == 0) {
                        if (parsed_w > 0 && parsed_h > 0) {
                            g_w = parsed_w;
                            g_h = parsed_h;
                            // update create_param width/height if needed (not used further here)
                        }
                    }
                }
            }

            if (cmdline->psnr)
                psnr_add(buf_save, buf_in, g_w, g_h, sizeof_coded_data);
        }

        if (cmdline->psnr)
            psnr_print(psnr_get());

        if (enc)
            free(enc);
        if (scratch)
            free(scratch);
    }

    free(buf_in);
    free(buf_save);

    if (fin)
        fclose(fin);

    /* finalize MP4: patch mdat size and write moov */
    long mdat_end = ftell(fout);
    long curpos = ftell(fout);
    uint32_t mdat_size = (uint32_t)(mdat_end - mdat_size_pos);
    fseek(fout, mdat_size_pos, SEEK_SET);
    write_u32(fout, mdat_size);
    fseek(fout, curpos, SEEK_SET);

    /* If SPS/PPS not captured during encoding, try to extract from mdat payload */
    if ((!first_sps_rbsp || !first_pps_rbsp) && fout) {
        if (extract_sps_pps_from_mdat(fout, mdat_payload_start, mdat_end, NULL, NULL, NULL, NULL) == 0) {
            // extract_sps_pps_from_mdat variant above returns NALs; we used different function earlier.
            // For simplicity, attempt again to extract RBSPs into our variables:
            uint8_t *tmp_sps = NULL, *tmp_pps = NULL; int tmp_sps_sz=0, tmp_pps_sz=0;
            if (extract_sps_pps_from_mdat(fout, mdat_payload_start, mdat_end, &tmp_sps, &tmp_sps_sz, &tmp_pps, &tmp_pps_sz) == 0) {
                if (!first_sps_rbsp && tmp_sps) {
                    // tmp_sps is NAL payload (RBSP already if we wrote length-prefixed RBSP earlier)
                    int rbsp_sz = 0;
                    uint8_t *rbsp = rbsp_from_ebsp(tmp_sps + 0, tmp_sps_sz, &rbsp_sz);
                    if (rbsp) { first_sps_rbsp = rbsp; first_sps_rbsp_size = rbsp_sz; }
                    free(tmp_sps);
                }
                if (!first_pps_rbsp && tmp_pps) {
                    int rbsp_sz = 0;
                    uint8_t *rbsp = rbsp_from_ebsp(tmp_pps + 0, tmp_pps_sz, &rbsp_sz);
                    if (rbsp) { first_pps_rbsp = rbsp; first_pps_rbsp_size = rbsp_sz; }
                    free(tmp_pps);
                }
            }
        }
    }

    /* build avcC from RBSPs (no NAL header) */
    uint8_t *avcc = NULL;
    int avcc_size = 0;
    if (first_sps_rbsp && first_pps_rbsp) {
        if (build_avcc_from_rbsp(first_sps_rbsp, first_sps_rbsp_size, first_pps_rbsp, first_pps_rbsp_size, &avcc, &avcc_size) < 0) {
            avcc = NULL; avcc_size = 0;
        }
    }

    /* write minimal moov */
    long moov_pos = write_box_header(fout, "moov");
    /* mvhd */
    long mvhd_pos = write_box_header(fout, "mvhd");
    write_u32(fout, 0);
    write_u32(fout, (uint32_t)time(NULL)); write_u32(fout, (uint32_t)time(NULL));
    write_u32(fout, 30); /* timescale */
    write_u32(fout, (uint32_t)samples.count); /* duration */
    write_u32(fout, 0x00010000); write_u16(fout, 0x0100); write_u16(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0);
    write_u32(fout, 0x00010000); write_u32(fout, 0); write_u32(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0x00010000); write_u32(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0); write_u32(fout, 0x40000000);
    for (int _i=0; _i<6; ++_i) write_u32(fout, 0);
    write_u32(fout, 2);
    patch_box_size(fout, mvhd_pos);

    /* trak */
    long trak_pos = write_box_header(fout, "trak");
    long tkhd_pos = write_box_header(fout, "tkhd");
    write_u32(fout, 0x00000007);
    write_u32(fout, 0); write_u32(fout, 0);
    write_u32(fout, 1); write_u32(fout, 0);
    write_u32(fout, (uint32_t)samples.count);
    write_u32(fout, 0); write_u32(fout, 0);
    write_u16(fout, 0); write_u16(fout, 0);
    write_u16(fout, 0); write_u16(fout, 0);
    write_u32(fout, 0x00010000); write_u32(fout, 0); write_u32(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0x00010000); write_u32(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0); write_u32(fout, 0x40000000);
    write_u32(fout, (uint32_t)(g_w << 16));
    write_u32(fout, (uint32_t)(g_h << 16));
    patch_box_size(fout, tkhd_pos);

    long mdia_pos = write_box_header(fout, "mdia");
    long mdhd_pos = write_box_header(fout, "mdhd");
    write_u32(fout, 0); write_u32(fout, (uint32_t)time(NULL)); write_u32(fout, (uint32_t)time(NULL));
    write_u32(fout, 30); write_u32(fout, (uint32_t)samples.count);
    write_u16(fout, 0); write_u16(fout, 0);
    patch_box_size(fout, mdhd_pos);

    long hdlr_pos = write_box_header(fout, "hdlr");
    write_u32(fout, 0); write_u32(fout, 0);
    write_bytes(fout, "vide", 4);
    write_u32(fout, 0); write_u32(fout, 0); write_u32(fout, 0);
    write_bytes(fout, "VideoHandler", 13); write_bytes(fout, "\0", 1);
    patch_box_size(fout, hdlr_pos);

    long minf_pos = write_box_header(fout, "minf");
    long vmhd_pos = write_box_header(fout, "vmhd");
    write_u32(fout, 0x00000001);
    write_u16(fout, 0); write_u16(fout, 0); write_u16(fout, 0);
    patch_box_size(fout, vmhd_pos);

    long dinf_pos = write_box_header(fout, "dinf");
    long dref_pos = write_box_header(fout, "dref");
    write_u32(fout, 0); write_u32(fout, 1);
    long url_pos = write_box_header(fout, "url ");
    write_u32(fout, 0x00000001);
    patch_box_size(fout, url_pos);
    patch_box_size(fout, dref_pos);
    patch_box_size(fout, dinf_pos);

    long stbl_pos = write_box_header(fout, "stbl");
    long stsd_pos = write_box_header(fout, "stsd");
    write_u32(fout, 0); write_u32(fout, 1);
    long avc1_pos = write_box_header(fout, "avc1");
    write_bytes(fout, "\0\0\0\0\0\0", 6);
    write_u16(fout, 1);
    write_u16(fout, 0); write_u16(fout, 0);
    write_u32(fout, 0); write_u32(fout, 0);
    write_u16(fout, g_w); write_u16(fout, g_h);
    write_u32(fout, 0x00480000); write_u32(fout, 0x00480000);
    write_u32(fout, 0); write_u16(fout, 1);
    write_bytes(fout, "\0", 1);
    for (int _i=0; _i<31; ++_i) write_bytes(fout, "\0", 1);
    write_u16(fout, 0x0018); write_u16(fout, 0xFFFF);
    long avcC_pos = write_box_header(fout, "avcC");
    if (avcc && avcc_size > 0) {
        write_bytes(fout, avcc, avcc_size);
    } else if (first_sps_rbsp && first_pps_rbsp) {
        if (build_avcc_from_rbsp(first_sps_rbsp, first_sps_rbsp_size, first_pps_rbsp, first_pps_rbsp_size, &avcc, &avcc_size) == 0) {
            write_bytes(fout, avcc, avcc_size);
        } else {
            uint8_t fallback[7] = {0x01, 0x42,0x00,0x1f, 0xFF, 0xE1, 0x00};
            write_bytes(fout, fallback, 7);
        }
    } else {
        uint8_t fallback[7] = {0x01, 0x42,0x00,0x1f, 0xFF, 0xE1, 0x00};
        write_bytes(fout, fallback, 7);
    }
    patch_box_size(fout, avcC_pos);
    patch_box_size(fout, avc1_pos);
    patch_box_size(fout, stsd_pos);

    long stts_pos = write_box_header(fout, "stts");
    write_u32(fout, 0); write_u32(fout, 1);
    write_u32(fout, (uint32_t)samples.count); write_u32(fout, 1);
    patch_box_size(fout, stts_pos);

    long stsc_pos = write_box_header(fout, "stsc");
    write_u32(fout, 0); write_u32(fout, 1);
    write_u32(fout, 1); write_u32(fout, 1); write_u32(fout, 1);
    patch_box_size(fout, stsc_pos);

    long stsz_pos = write_box_header(fout, "stsz");
    write_u32(fout, 0); write_u32(fout, 0);
    write_u32(fout, (uint32_t)samples.count);
    for (size_t si=0; si<samples.count; ++si) write_u32(fout, samples.samples[si].size);
    patch_box_size(fout, stsz_pos);

    long stco_pos = write_box_header(fout, "stco");
    write_u32(fout, 0); write_u32(fout, 1);
    uint32_t first_chunk_offset = (uint32_t)(samples.count ? samples.samples[0].offset : mdat_payload_start);
    write_u32(fout, first_chunk_offset);
    patch_box_size(fout, stco_pos);

    uint32_t keycount = 0;
    for (size_t si=0; si<samples.count; ++si) if (samples.samples[si].is_key) keycount++;
    long stss_pos = write_box_header(fout, "stss");
    write_u32(fout, 0); write_u32(fout, keycount);
    for (size_t si=0, idx=1; si<samples.count; ++si, ++idx) {
        if (samples.samples[si].is_key) write_u32(fout, (uint32_t)idx);
    }
    patch_box_size(fout, stss_pos);

    patch_box_size(fout, stbl_pos);
    patch_box_size(fout, minf_pos);
    patch_box_size(fout, mdia_pos);
    patch_box_size(fout, trak_pos);
    patch_box_size(fout, moov_pos);

    if (avcc) free(avcc);
    if (first_sps_rbsp) free(first_sps_rbsp);
    if (first_pps_rbsp) free(first_pps_rbsp);
    samples_free(&samples);

    if (fout)
        fclose(fout);

#if H264E_MAX_THREADS
    if (thread_pool)
    {
        h264e_thread_pool_close(thread_pool, cmdline->threads);
    }
#endif

    if (use_v4l2) {
        v4l2_close_device();
    }

    return 0;
}
