/*
 * h264enc10.c
 *
 * Optimized screen recorder (X11) with webcam overlay (v4l2) using external
 * minih264e encoder API. Improvements:
 *  - XShm-based capture (with fallback to XGetImage)
 *  - Producer/consumer ring buffer: capture thread fills preallocated YUV frames,
 *    encoder thread runs H264E_encode and writes output
 *  - Faster XImage->RGB and RGB->YUV conversion (pointer arithmetic, loop unroll)
 *  - Integer alpha blending for cursor overlay
 *  - Reduced per-frame allocations and syscalls
 *
 * Build example:
 *   gcc h264enc10.c minih264e.c -o h264enc10 -lX11 -lXfixes -lXext -lpthread
 *
 * Requires minih264e.h and system.h in include path.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/XShm.h>

/* User-provided headers (must exist in include path) */
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"
#include "system.h"

/* Defaults */
#define DEFAULT_OUTPUT "out.264"
#define DEFAULT_FPS 25
#define DEFAULT_QP 18
#define DEFAULT_GOP 50
#define DEFAULT_MAX_FRAMES 99999

/* Webcam defaults */
#define WEBCAM_DEV "/dev/video0"
#define WEBCAM_DEF_W 640
#define WEBCAM_DEF_H 480
#define WEBCAM_MARGIN 30   /* top margin: place webcam window at y = 30px */

/* Ring buffer size (tuneable) */
#define RING_SIZE 8

/* Command-line options */
static const char *output_file = DEFAULT_OUTPUT;
static int g_w = 1920, g_h = 1080;
static int max_frames = DEFAULT_MAX_FRAMES;
static int qp = DEFAULT_QP;
static int gop = DEFAULT_GOP;
static int kbps = 4000;
static int speed = 0;
static int denoise = 0;
static int psnr = 0;
static int threads = 0;
static int stats = 0;
static int fps = DEFAULT_FPS;
static const char *webcam_dev = WEBCAM_DEV;

/* Encoder structures (from minih264e API) */
H264E_create_param_t create_param;
H264E_run_param_t run_param;
H264E_io_yuv_t yuv;
uint8_t *coded_data = NULL;  /* pointer returned by encoder */
FILE *fout = NULL;
int sizeof_coded_data = 0;
int frame_size = 0;

/* Buffers */
static uint8_t *rgb_buf = NULL;   /* packed RGB frame */
static uint8_t *buf_save = NULL;  /* optional save buffer for PSNR */

/* SIGINT handling */
static volatile sig_atomic_t stop_requested = 0;
static void sigint_handler(int signum) { (void)signum; stop_requested = 1; }

/* Simple logging */
static void info(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fprintf(stderr, "\n");
}
static void warn(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fprintf(stderr, "\n");
}

/* Time helper */
static inline long long now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec*1000000000LL + t.tv_nsec;
}

/* Parse args */
static int parse_args(int argc, char *argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-o") && i+1 < argc) { output_file = argv[++i]; }
        else if (!strncmp(argv[i], "-qp", 3)) { qp = atoi(argv[i]+3); }
        else if (!strncmp(argv[i], "-gop", 4)) { gop = atoi(argv[i]+4); }
        else if (!strncmp(argv[i], "-kbps", 5)) { kbps = atoi(argv[i]+5); }
        else if (!strncmp(argv[i], "-maxframes", 10)) { max_frames = atoi(argv[i]+10); }
        else if (!strncmp(argv[i], "-speed", 6)) { speed = atoi(argv[i]+6); }
        else if (!strcmp(argv[i], "-denoise")) { denoise = 1; }
        else if (!strcmp(argv[i], "-psnr")) { psnr = 1; }
        else if (!strncmp(argv[i], "-threads", 8)) { threads = atoi(argv[i]+8); }
        else if (!strcmp(argv[i], "-stats")) { stats = 1; }
        else if (!strncmp(argv[i], "-size", 5) && i+1 < argc) {
            ++i;
            if (sscanf(argv[i], "%dx%d", &g_w, &g_h) != 2) { fprintf(stderr, "Bad size format\n"); return 0; }
        } else if (!strncmp(argv[i], "-fps", 4)) {
            fps = atoi(argv[i]+4); if (fps <= 0) { fprintf(stderr, "Bad fps\n"); return 0; }
        } else if (!strncmp(argv[i], "-webcam", 7) && i+1 < argc) {
            webcam_dev = argv[++i];
        } else {
            fprintf(stderr, "Unknown arg: %s\n", argv[i]); return 0;
        }
    }
    return 1;
}

/* -------------------- Fast pixel ops -------------------- */

/* Fast XImage -> RGB conversion optimized for common 32bpp and 24bpp.
   dst_rgb must be width*height*3 bytes. Uses pointer arithmetic and avoids
   per-pixel function calls. */
static void ximage_to_rgb_fast(XImage *img, uint8_t *dst_rgb, int width, int height) {
    int bpp = img->bits_per_pixel;
    int bpl = img->bytes_per_line;
    uint8_t *src = (uint8_t*)img->data;

    if (bpp == 32) {
        /* assume little-endian 0x00RRGGBB layout in memory */
        for (int y = 0; y < height; ++y) {
            uint32_t *row = (uint32_t*)(src + (size_t)y * bpl);
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                uint32_t pix = row[x];
                dst[0] = (pix >> 16) & 0xFF;
                dst[1] = (pix >> 8) & 0xFF;
                dst[2] = (pix) & 0xFF;
                dst += 3;
            }
        }
    } else if (bpp == 24) {
        for (int y = 0; y < height; ++y) {
            uint8_t *row = src + (size_t)y * bpl;
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                dst[0] = row[2]; dst[1] = row[1]; dst[2] = row[0];
                row += 3; dst += 3;
            }
        }
    } else {
        /* fallback: use XGetPixel (slow) but rare */
        for (int y = 0; y < height; ++y) {
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                unsigned long pix = XGetPixel(img, x, y);
                dst[0] = (pix >> 16) & 0xFF;
                dst[1] = (pix >> 8) & 0xFF;
                dst[2] = (pix) & 0xFF;
                dst += 3;
            }
        }
    }
}

/* Integer alpha blend cursor ARGB into RGB buffer (packed R,G,B).
   Uses integer math to avoid float overhead. */
static void blend_cursor_into_rgb(uint8_t *screen_rgb, int screen_w, int screen_h,
                                  int cx, int cy, XFixesCursorImage *cursor) {
    if (!cursor) return;
    int c_w = cursor->width;
    int c_h = cursor->height;
    uint32_t *cursor_pixels = (uint32_t*)cursor->pixels;
    int x0 = cx - cursor->xhot;
    int y0 = cy - cursor->yhot;
    for (int sy = 0; sy < c_h; ++sy) {
        int dy = y0 + sy;
        if (dy < 0 || dy >= screen_h) continue;
        for (int sx = 0; sx < c_w; ++sx) {
            int dx = x0 + sx;
            if (dx < 0 || dx >= screen_w) continue;
            uint32_t pix = cursor_pixels[sy * c_w + sx];
            uint8_t a = (pix >> 24) & 0xFF;
            if (a == 0) continue;
            uint8_t r = (pix >> 16) & 0xFF;
            uint8_t g = (pix >> 8) & 0xFF;
            uint8_t b = (pix) & 0xFF;
            uint8_t *dst = screen_rgb + (dy * screen_w + dx) * 3;
            /* alpha blend: dst = (a*src + (255-a)*dst)/255 */
            int inv = 255 - a;
            dst[0] = (uint8_t)((a * r + inv * dst[0] + 127) / 255);
            dst[1] = (uint8_t)((a * g + inv * dst[1] + 127) / 255);
            dst[2] = (uint8_t)((a * b + inv * dst[2] + 127) / 255);
        }
    }
}

/* Optimized RGB->YUV420p conversion (BT.601 integer). Loop-unrolled inner loops
   and pointer arithmetic to reduce overhead. */
static void rgb_to_yuv420p(const uint8_t *src_rgb, uint8_t *dst_yuv, int width, int height) {
    int frame = width * height;
    uint8_t *y_plane = dst_yuv;
    uint8_t *u_plane = dst_yuv + frame;
    uint8_t *v_plane = u_plane + frame/4;

    /* Y plane */
    const uint8_t *s = src_rgb;
    uint8_t *y = y_plane;
    int pixels = frame;
    for (int i = 0; i < pixels; ++i) {
        int R = s[0], G = s[1], B = s[2];
        int Y = (  66*R + 129*G +  25*B + 128) >> 8;
        Y += 16;
        if (Y < 0) Y = 0; else if (Y > 255) Y = 255;
        y[i] = (uint8_t)Y;
        s += 3;
    }

    /* U and V (4:2:0) */
    for (int r = 0; r < height; r += 2) {
        const uint8_t *srow0 = src_rgb + (size_t)r * width * 3;
        const uint8_t *srow1 = srow0 + (size_t)width * 3;
        uint8_t *urow = u_plane + (r/2) * (width/2);
        uint8_t *vrow = v_plane + (r/2) * (width/2);
        for (int c = 0; c < width; c += 2) {
            /* sample 2x2 block */
            int R0 = srow0[0], G0 = srow0[1], B0 = srow0[2];
            int R1 = srow0[3], G1 = srow0[4], B1 = srow0[5];
            int R2 = srow1[0], G2 = srow1[1], B2 = srow1[2];
            int R3 = srow1[3], G3 = srow1[4], B3 = srow1[5];

            /* renamed temporaries to avoid macro name collisions in minih264e.h */
            int u0 = (-38*R0 - 74*G0 + 112*B0 + 128) >> 8; u0 += 128;
            int u1 = (-38*R1 - 74*G1 + 112*B1 + 128) >> 8; u1 += 128;
            int u2 = (-38*R2 - 74*G2 + 112*B2 + 128) >> 8; u2 += 128;
            int u3 = (-38*R3 - 74*G3 + 112*B3 + 128) >> 8; u3 += 128;

            int v0 = (112*R0 - 94*G0 - 18*B0 + 128) >> 8; v0 += 128;
            int v1 = (112*R1 - 94*G1 - 18*B1 + 128) >> 8; v1 += 128;
            int v2 = (112*R2 - 94*G2 - 18*B2 + 128) >> 8; v2 += 128;
            int v3 = (112*R3 - 94*G3 - 18*B3 + 128) >> 8; v3 += 128;

            int Uavg = (u0 + u1 + u2 + u3 + 2) >> 2;
            int Vavg = (v0 + v1 + v2 + v3 + 2) >> 2;

            *urow++ = (uint8_t)Uavg;
            *vrow++ = (uint8_t)Vavg;

            srow0 += 6;
            srow1 += 6;
        }
    }
}

/* Write coded frame safely */
static int write_coded_frame(FILE *f, const uint8_t *data, int size) {
    if (!f) return -1;
    if (fwrite(data, size, 1, f) != 1) {
        warn("Write error: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* -------------------- Simple V4L2 capture (YUYV) -------------------- */

struct v4l2_state {
    int fd;
    void *mmap_start;
    size_t mmap_len;
    int width, height;
    int pixfmt;
};

static int v4l2_init(struct v4l2_state *s, const char *dev, int req_w, int req_h) {
    memset(s, 0, sizeof(*s));
    s->fd = open(dev, O_RDWR | O_NONBLOCK, 0);
    if (s->fd < 0) { warn("v4l2 open %s failed: %s", dev, strerror(errno)); return -1; }

    struct v4l2_capability cap;
    if (ioctl(s->fd, VIDIOC_QUERYCAP, &cap) < 0) { warn("VIDIOC_QUERYCAP failed"); close(s->fd); return -1; }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = req_w;
    fmt.fmt.pix.height = req_h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;

    if (ioctl(s->fd, VIDIOC_S_FMT, &fmt) < 0) {
        warn("VIDIOC_S_FMT failed, trying MJPEG");
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
        if (ioctl(s->fd, VIDIOC_S_FMT, &fmt) < 0) { warn("VIDIOC_S_FMT MJPEG failed"); close(s->fd); return -1; }
    }

    s->width = fmt.fmt.pix.width;
    s->height = fmt.fmt.pix.height;
    s->pixfmt = fmt.fmt.pix.pixelformat;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 1;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s->fd, VIDIOC_REQBUFS, &req) < 0) { warn("VIDIOC_REQBUFS failed"); close(s->fd); return -1; }

    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = 0;
    if (ioctl(s->fd, VIDIOC_QUERYBUF, &buf) < 0) { warn("VIDIOC_QUERYBUF failed"); close(s->fd); return -1; }

    s->mmap_len = buf.length;
    s->mmap_start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, buf.m.offset);
    if (s->mmap_start == MAP_FAILED) { warn("mmap failed"); close(s->fd); return -1; }

    if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) { warn("VIDIOC_QBUF failed"); munmap(s->mmap_start, s->mmap_len); close(s->fd); return -1; }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s->fd, VIDIOC_STREAMON, &type) < 0) { warn("VIDIOC_STREAMON failed"); munmap(s->mmap_start, s->mmap_len); close(s->fd); return -1; }

    return 0;
}

static void v4l2_close(struct v4l2_state *s) {
    if (!s || s->fd < 0) return;
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(s->fd, VIDIOC_STREAMOFF, &type);
    if (s->mmap_start && s->mmap_len) munmap(s->mmap_start, s->mmap_len);
    close(s->fd);
    s->fd = -1;
}

/* Read one frame into dst_rgb (dst_w x dst_h). dst_rgb must be allocated by caller.
   This function reads the native frame, converts to RGB (no scaling here). Returns 0 on success. */
static int v4l2_read_frame_rgb(struct v4l2_state *s, uint8_t *dst_rgb, int dst_w, int dst_h) {
    if (!s || s->fd < 0) return -1;

    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    if (ioctl(s->fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN) return -2;
        warn("VIDIOC_DQBUF failed: %s", strerror(errno));
        return -1;
    }

    uint8_t *src = (uint8_t*)s->mmap_start;
    int w = s->width, h = s->height;

    if (s->pixfmt == V4L2_PIX_FMT_YUYV) {
        uint8_t *d = dst_rgb;
        for (int y = 0; y < h; ++y) {
            uint8_t *row = src + y * w * 2;
            for (int x = 0; x < w; x += 2) {
                int y0 = row[0];
                int u  = row[1];
                int y1 = row[2];
                int v  = row[3];
                row += 4;
                int c = y0 - 16;
                int dcol = u - 128;
                int e = v - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * dcol - 208 * e + 128) >> 8;
                int b = (298 * c + 516 * dcol + 128) >> 8;
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;
                d[0] = r; d[1] = g; d[2] = b; d += 3;

                c = y1 - 16;
                r = (298 * c + 409 * e + 128) >> 8;
                g = (298 * c - 100 * dcol - 208 * e + 128) >> 8;
                b = (298 * c + 516 * dcol + 128) >> 8;
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;
                d[0] = r; d[1] = g; d[2] = b; d += 3;
            }
        }
    } else if (s->pixfmt == V4L2_PIX_FMT_MJPEG) {
        warn("MJPEG webcam format not supported by this simple capture code");
        if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) warn("VIDIOC_QBUF failed");
        return -1;
    } else {
        warn("Unsupported webcam pixfmt");
        if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) warn("VIDIOC_QBUF failed");
        return -1;
    }

    if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) warn("VIDIOC_QBUF failed");

    return 0;
}

/* Nearest-neighbor scale from src (sw x sh) to dst (dw x dh). src_rgb and dst_rgb are packed RGB. */
static void scale_nn_rgb(const uint8_t *src_rgb, int sw, int sh, uint8_t *dst_rgb, int dw, int dh) {
    for (int y = 0; y < dh; ++y) {
        int sy = (y * sh) / dh;
        const uint8_t *srow = src_rgb + sy * sw * 3;
        uint8_t *drow = dst_rgb + y * dw * 3;
        for (int x = 0; x < dw; ++x) {
            int sx = (x * sw) / dw;
            const uint8_t *sp = srow + sx * 3;
            uint8_t *dp = drow + x * 3;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        }
    }
}

/* Blend webcam RGB into screen RGB at position (ox, oy) with full alpha (overwrite). */
static void overlay_rgb(uint8_t *screen_rgb, int screen_w, int screen_h,
                        const uint8_t *cam_rgb, int cam_w, int cam_h, int ox, int oy) {
    for (int y = 0; y < cam_h; ++y) {
        int dy = oy + y;
        if (dy < 0 || dy >= screen_h) continue;
        uint8_t *dst = screen_rgb + (dy * screen_w + ox) * 3;
        const uint8_t *src = cam_rgb + y * cam_w * 3;
        memcpy(dst, src, cam_w * 3);
    }
}

/* Fill XImage data (32bpp) from packed RGB (R,G,B). Assumes xdata has at least w*h*4 bytes.
   Stores pixels as 0x00RRGGBB which works on common little-endian X11 setups. */
static void fill_ximage_from_rgb32(uint8_t *xdata, const uint8_t *rgb, int w, int h) {
    uint32_t *px = (uint32_t*)xdata;
    for (int y = 0; y < h; ++y) {
        const uint8_t *rrow = rgb + y * w * 3;
        for (int x = 0; x < w; ++x) {
            uint32_t val = ((uint32_t)rrow[0] << 16) | ((uint32_t)rrow[1] << 8) | (uint32_t)rrow[2];
            rrow += 3;
            *px++ = val;
        }
    }
}

/* -------------------- Ring buffer and encoder thread -------------------- */

typedef struct {
    uint8_t *yuv;   /* pointer to YUV420p buffer (frame_size bytes) */
    int state;      /* 0 = free, 1 = filled waiting for encode, 2 = encoding */
    int frame_number;
} ring_slot_t;

static ring_slot_t ring[RING_SIZE];
static pthread_mutex_t ring_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ring_cond = PTHREAD_COND_INITIALIZER;
static int ring_filled = 0; /* number of filled slots */
static int ring_head = 0;   /* next slot to encode */
static int ring_tail = 0;   /* next slot to fill */
static volatile int encoder_running = 1;

/* Encoder thread uses its own scratch if required by encoder API */
static H264E_scratch_t *encoder_scratch = NULL;

static void *encoder_thread_fn(void *arg) {
    H264E_persist_t *enc = (H264E_persist_t*)arg;
    H264E_io_yuv_t local_yuv;
    uint8_t *local_coded = NULL;
    int local_coded_size = 0;

    while (1) {
        pthread_mutex_lock(&ring_mutex);
        while (ring_filled == 0 && encoder_running) {
            pthread_cond_wait(&ring_cond, &ring_mutex);
        }
        if (ring_filled == 0 && !encoder_running) {
            pthread_mutex_unlock(&ring_mutex);
            break;
        }
        int idx = ring_head;
        ring_head = (ring_head + 1) % RING_SIZE;
        ring_filled--;
        ring[idx].state = 2; /* encoding */
        pthread_mutex_unlock(&ring_mutex);

        /* prepare yuv pointers */
        local_yuv.yuv[0] = ring[idx].yuv;
        local_yuv.stride[0] = g_w;
        local_yuv.yuv[1] = ring[idx].yuv + g_w*g_h;
        local_yuv.stride[1] = g_w/2;
        local_yuv.yuv[2] = ring[idx].yuv + g_w*g_h + (g_w*g_h)/4;
        local_yuv.stride[2] = g_w/2;

        /* copy run_param locally to avoid races */
        H264E_run_param_t local_run = run_param;

        int err = H264E_encode(enc, encoder_scratch, &local_run, &local_yuv, &local_coded, &local_coded_size);
        if (err) {
            warn("H264E_encode error %d in encoder thread", err);
            pthread_mutex_lock(&ring_mutex);
            ring[idx].state = 0;
            pthread_mutex_unlock(&ring_mutex);
            continue;
        }

        if (stats) info("enc thread: frame=%d bytes=%d", ring[idx].frame_number, local_coded_size);

        if (fout && local_coded && local_coded_size > 0) {
            if (write_coded_frame(fout, local_coded, local_coded_size) < 0) {
                warn("Write error in encoder thread");
            }
        }

        pthread_mutex_lock(&ring_mutex);
        ring[idx].state = 0; /* free */
        pthread_mutex_unlock(&ring_mutex);
    }

    return NULL;
}

/* -------------------- XShm helpers -------------------- */

typedef struct {
    XShmSegmentInfo shminfo;
    XImage *ximg;
    uint8_t *data;
    int width, height;
    int available;
} xshm_state_t;

static int xshm_init(Display *dpy, int screen, Window root, xshm_state_t *s, int w, int h) {
    memset(s, 0, sizeof(*s));
    int major, minor;
    Bool pixmaps;
    if (!XShmQueryVersion(dpy, &major, &minor, &pixmaps)) {
        s->available = 0;
        return 0;
    }
    s->width = w; s->height = h;
    s->ximg = XShmCreateImage(dpy, DefaultVisual(dpy, screen), 24, ZPixmap, NULL, &s->shminfo, w, h);
    if (!s->ximg) { s->available = 0; return 0; }
    size_t bytes = (size_t)s->ximg->bytes_per_line * (size_t)h;
    s->shminfo.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
    if (s->shminfo.shmid < 0) { XDestroyImage(s->ximg); s->ximg = NULL; s->available = 0; return 0; }

    /* attach shared memory and set ximg->data (char*) as X expects */
    s->shminfo.shmaddr = shmat(s->shminfo.shmid, 0, 0);
    if (s->shminfo.shmaddr == (void*)-1) {
        shmctl(s->shminfo.shmid, IPC_RMID, 0);
        XDestroyImage(s->ximg);
        s->ximg = NULL;
        s->available = 0;
        return 0;
    }
    s->data = (uint8_t*)s->shminfo.shmaddr;
    s->ximg->data = (char*)s->shminfo.shmaddr;
    s->shminfo.readOnly = False;
    XShmAttach(dpy, &s->shminfo);
    s->available = 1;
    return 1;
}

static void xshm_close(Display *dpy, xshm_state_t *s) {
    if (!s || !s->available) return;
    XShmDetach(dpy, &s->shminfo);
    if (s->ximg) XDestroyImage(s->ximg); /* XDestroyImage will shmdt */
    shmctl(s->shminfo.shmid, IPC_RMID, 0);
    s->available = 0;
}

/* -------------------- Main -------------------- */

int main(int argc, char *argv[]) {
    if (!parse_args(argc, argv)) {
        fprintf(stderr, "Usage: %s [-size WIDTHxHEIGHT] [-o out.264] [-qpN] [-kbpsN] [-fpsN] [-maxframesN] [-stats] [-webcam /dev/video0]\n", argv[0]);
        return 1;
    }

    /* Open X display */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open X display\n"); return 1; }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);

    /* Determine capture size */
    if (g_w == 0 || g_h == 0) {
        g_w = DisplayWidth(dpy, screen);
        g_h = DisplayHeight(dpy, screen);
    }

    frame_size = g_w * g_h * 3 / 2;
    rgb_buf = (uint8_t*)malloc((size_t)g_w * (size_t)g_h * 3);
    buf_save = (uint8_t*)malloc(frame_size);
    if (!rgb_buf || !buf_save) {
        fprintf(stderr, "Out of memory\n");
        if (rgb_buf) free(rgb_buf);
        if (buf_save) free(buf_save);
        XCloseDisplay(dpy);
        return 1;
    }

    fout = fopen(output_file, "wb");
    if (!fout) { fprintf(stderr, "Cannot open output file %s\n", output_file); free(rgb_buf); free(buf_save); XCloseDisplay(dpy); return 1; }

    /* Initialize encoder create_param */
    memset(&create_param, 0, sizeof(create_param));
    create_param.enableNEON = 0;
    create_param.gop = gop;
    create_param.height = g_h;
    create_param.width  = g_w;
    create_param.const_input_flag = psnr ? 0 : 1;
    create_param.vbv_size_bytes = kbps ? (kbps*1000/8*2) : 0;
    create_param.temporal_denoise_flag = denoise;
#if defined(H264E_SVC_API)
    create_param.num_layers = 1;
    create_param.inter_layer_pred_flag = 0;
#endif
#if defined(H264E_MAX_THREADS)
    create_param.max_threads = threads;
#endif

    int sizeof_persist = 0, sizeof_scratch = 0, error;
    error = H264E_sizeof(&create_param, &sizeof_persist, &sizeof_scratch);
    if (error) {
        fprintf(stderr, "H264E_sizeof error = %d\n", error);
        fclose(fout); free(rgb_buf); free(buf_save); XCloseDisplay(dpy);
        return 1;
    }

    H264E_persist_t *enc = (H264E_persist_t *)malloc(sizeof_persist);
    encoder_scratch = (H264E_scratch_t *)malloc(sizeof_scratch);
    if (!enc || !encoder_scratch) {
        fprintf(stderr, "Encoder alloc fail\n");
        if (enc) free(enc);
        if (encoder_scratch) free(encoder_scratch);
        fclose(fout); free(rgb_buf); free(buf_save); XCloseDisplay(dpy);
        return 1;
    }
    memset(enc, 0, sizeof_persist);
    memset(encoder_scratch, 0, sizeof_scratch);

    error = H264E_init(enc, &create_param);
    if (error) {
        fprintf(stderr, "H264E_init error = %d\n", error);
        free(enc); free(encoder_scratch); fclose(fout); free(rgb_buf); free(buf_save); XCloseDisplay(dpy);
        return 1;
    }

    /* Install SIGINT handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigaction(SIGINT, &sa, NULL);

    /* Create webcam preview window (frameless) */
    int win_w = WEBCAM_DEF_W, win_h = WEBCAM_DEF_H;
    int screen_w = DisplayWidth(dpy, screen);
    int win_x = screen_w - win_w - WEBCAM_MARGIN;
    int win_y = 30;

    Window cam_win = XCreateSimpleWindow(dpy, root, win_x, win_y, win_w, win_h, 0,
                                         BlackPixel(dpy, screen), WhitePixel(dpy, screen));

    typedef struct {
        unsigned long flags;
        unsigned long functions;
        unsigned long decorations;
        long inputMode;
        unsigned long status;
    } MotifWmHints;
    MotifWmHints hints;
    const unsigned long MWM_HINTS_DECORATIONS = (1L << 1);
    hints.flags = MWM_HINTS_DECORATIONS;
    hints.functions = 0;
    hints.decorations = 0;
    hints.inputMode = 0;
    hints.status = 0;
    Atom motif = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    XChangeProperty(dpy, cam_win, motif, motif, 32, PropModeReplace, (unsigned char *)&hints, 5);

    XSizeHints *hints2 = XAllocSizeHints();
    if (hints2) {
        hints2->flags = PPosition | PSize | PMinSize;
        hints2->min_width = 160; hints2->min_height = 120;
        XSetWMNormalHints(dpy, cam_win, hints2);
        XFree(hints2);
    }
    XSelectInput(dpy, cam_win, StructureNotifyMask | ExposureMask);
    XMapWindow(dpy, cam_win);
    XFlush(dpy);

    /* Initialize webcam */
    struct v4l2_state vstate;
    if (v4l2_init(&vstate, webcam_dev, WEBCAM_DEF_W, WEBCAM_DEF_H) < 0) {
        warn("Webcam init failed, continuing without webcam overlay");
        vstate.fd = -1;
    }

    uint8_t *webcam_native_rgb = NULL;
    uint8_t *webcam_scaled_rgb = NULL;
    if (vstate.fd >= 0) {
        webcam_native_rgb = (uint8_t*)malloc((size_t)vstate.width * vstate.height * 3);
        webcam_scaled_rgb = (uint8_t*)malloc((size_t)WEBCAM_DEF_W * WEBCAM_DEF_H * 3);
        if (!webcam_native_rgb || !webcam_scaled_rgb) {
            warn("Out of memory for webcam buffers");
            if (webcam_native_rgb) free(webcam_native_rgb);
            if (webcam_scaled_rgb) free(webcam_scaled_rgb);
            v4l2_close(&vstate);
            vstate.fd = -1;
        }
    }

    /* XShm init for fast capture */
    xshm_state_t xshm;
    memset(&xshm, 0, sizeof(xshm));
    int use_xshm = xshm_init(dpy, screen, root, &xshm, g_w, g_h);
    if (use_xshm) info("Using XShm for fast capture");
    else info("XShm not available, falling back to XGetImage");

    /* Preallocate ring buffers */
    for (int i = 0; i < RING_SIZE; ++i) {
        ring[i].yuv = (uint8_t*)malloc(frame_size);
        if (!ring[i].yuv) {
            fprintf(stderr, "Out of memory for ring buffers\n");
            for (int j = 0; j < i; ++j) free(ring[j].yuv);
            goto cleanup_and_exit;
        }
        ring[i].state = 0;
        ring[i].frame_number = -1;
    }

    /* Start encoder thread */
    pthread_t encoder_thread;
    if (pthread_create(&encoder_thread, NULL, encoder_thread_fn, (void*)enc) != 0) {
        fprintf(stderr, "Failed to create encoder thread\n");
        goto cleanup_and_exit;
    }

    /* Nominal frame interval and start time */
    long long frame_interval_ns = 1000000000LL / fps;
    long long t_start_ns = now_ns();

    info("Starting capture %dx%d @ %d fps -> %s", g_w, g_h, fps, output_file);
    info("Encoder QP=%d GOP=%d kbps=%d speed=%d threads=%d", qp, gop, kbps, speed, threads);

    /* XImage for webcam preview */
    XImage *cam_ximg = NULL;
    uint8_t *cam_ximg_data = NULL;
    int cam_ximg_w = 0, cam_ximg_h = 0;

    int frame = 0;
    while (frame < max_frames && !stop_requested) {
        long long now = now_ns();
        long long elapsed_ns = now - t_start_ns;
        long long target_frame = elapsed_ns / frame_interval_ns;

        /* If behind, advance frame index (drop frames) to keep nominal timing */
        if (target_frame > frame) {
            if (target_frame >= max_frames) { frame = (int)max_frames; break; }
            frame = (int)target_frame;
        }

        /* Capture screen: prefer XShmGetImage */
        XImage *img = NULL;
        if (use_xshm && xshm.available) {
            if (!XShmGetImage(dpy, root, xshm.ximg, 0, 0, AllPlanes)) {
                warn("XShmGetImage failed, falling back to XGetImage");
                use_xshm = 0;
            } else {
                img = xshm.ximg;
            }
        }
        if (!img) {
            img = XGetImage(dpy, root, 0, 0, g_w, g_h, AllPlanes, ZPixmap);
            if (!img) { warn("XGetImage failed"); break; }
        }

        /* Convert XImage->RGB */
        ximage_to_rgb_fast(img, rgb_buf, g_w, g_h);

        /* Overlay cursor */
        XFixesCursorImage *cimg = XFixesGetCursorImage(dpy);
        if (cimg) {
            blend_cursor_into_rgb(rgb_buf, g_w, g_h, (int)cimg->x, (int)cimg->y, cimg);
            XFree(cimg);
        }

        /* Webcam capture & overlay */
        if (vstate.fd >= 0 && webcam_native_rgb && webcam_scaled_rgb) {
            XWindowAttributes wattr;
            if (XGetWindowAttributes(dpy, cam_win, &wattr)) {
                win_w = wattr.width; win_h = wattr.height;
                screen_w = DisplayWidth(dpy, screen);
                win_x = screen_w - win_w - WEBCAM_MARGIN;
                win_y = 30;
                XMoveWindow(dpy, cam_win, win_x, win_y);
            }

            int r = v4l2_read_frame_rgb(&vstate, webcam_native_rgb, vstate.width, vstate.height);
            if (r == 0) {
                size_t needed = (size_t)win_w * (size_t)win_h * 3;
                if ((size_t)WEBCAM_DEF_W * WEBCAM_DEF_H * 3 < needed) {
                    uint8_t *tmp = (uint8_t*)realloc(webcam_scaled_rgb, needed);
                    if (tmp) webcam_scaled_rgb = tmp;
                    else warn("Failed to realloc webcam_scaled_rgb");
                }

                scale_nn_rgb(webcam_native_rgb, vstate.width, vstate.height, webcam_scaled_rgb, win_w, win_h);

                if (!cam_ximg || cam_ximg_w != win_w || cam_ximg_h != win_h) {
                    if (cam_ximg) { XDestroyImage(cam_ximg); cam_ximg = NULL; cam_ximg_data = NULL; cam_ximg_w = cam_ximg_h = 0; }
                    size_t bytes = (size_t)win_w * (size_t)win_h * 4;
                    cam_ximg_data = (uint8_t*)malloc(bytes);
                    if (cam_ximg_data) {
                        cam_ximg = XCreateImage(dpy, DefaultVisual(dpy, screen), DefaultDepth(dpy, screen),
                                                ZPixmap, 0, (char*)cam_ximg_data, win_w, win_h, 32, 0);
                        if (!cam_ximg) { free(cam_ximg_data); cam_ximg_data = NULL; }
                        else { cam_ximg_w = win_w; cam_ximg_h = win_h; }
                    } else warn("Failed to allocate cam_ximg_data");
                }

                if (cam_ximg && cam_ximg_data) {
                    fill_ximage_from_rgb32(cam_ximg_data, webcam_scaled_rgb, win_w, win_h);
                    GC gc = DefaultGC(dpy, screen);
                    XPutImage(dpy, cam_win, gc, cam_ximg, 0, 0, 0, 0, win_w, win_h);
                    XFlush(dpy);
                }

                int ox = g_w - win_w - WEBCAM_MARGIN;
                int oy = 30;
                if (ox < 0) ox = 0;
                overlay_rgb(rgb_buf, g_w, g_h, webcam_scaled_rgb, win_w, win_h, ox, oy);
            } else if (r == -2) {
                /* no frame available */
            } else {
                warn("Webcam read error, disabling webcam overlay");
                v4l2_close(&vstate);
                vstate.fd = -1;
            }
        }

        /* Convert RGB->YUV420p into next free ring slot */
        pthread_mutex_lock(&ring_mutex);
        if (ring[ring_tail].state != 0) {
            if (ring_filled > 0) {
                ring[ring_head].state = 0;
                ring_head = (ring_head + 1) % RING_SIZE;
                ring_filled--;
            }
        }
        int idx = ring_tail;
        ring_tail = (ring_tail + 1) % RING_SIZE;
        ring[idx].state = 1; /* filled soon */
        ring[idx].frame_number = frame;
        pthread_mutex_unlock(&ring_mutex);

        rgb_to_yuv420p(rgb_buf, ring[idx].yuv, g_w, g_h);

        if (psnr) memcpy(buf_save, ring[idx].yuv, frame_size);

        pthread_mutex_lock(&ring_mutex);
        ring[idx].state = 1;
        ring_filled++;
        pthread_cond_signal(&ring_cond);
        pthread_mutex_unlock(&ring_mutex);

        if (img && img != xshm.ximg) XDestroyImage(img);

        frame++;

        if (stop_requested) {
            info("Stopping after frame %d", frame);
            break;
        }
    }

    /* signal encoder to finish and join */
    encoder_running = 0;
    pthread_cond_signal(&ring_cond);
    pthread_join(encoder_thread, NULL);

cleanup_and_exit:
    /* Cleanup */
    if (vstate.fd >= 0) v4l2_close(&vstate);
    if (webcam_native_rgb) free(webcam_native_rgb);
    if (webcam_scaled_rgb) free(webcam_scaled_rgb);

    if (cam_ximg) {
        XDestroyImage(cam_ximg);
        cam_ximg = NULL;
    }

    /* call deinit if provided by minih264e (uncomment if available) */
    // H264E_deinit((H264E_persist_t*)enc);

    if (enc) free(enc);
    if (encoder_scratch) free(encoder_scratch);
    if (rgb_buf) free(rgb_buf);
    if (buf_save) free(buf_save);
    if (fout) fclose(fout);

    for (int i = 0; i < RING_SIZE; ++i) {
        if (ring[i].yuv) { free(ring[i].yuv); ring[i].yuv = NULL; }
    }

    if (xshm.available) xshm_close(dpy, &xshm);

    XDestroyWindow(dpy, cam_win);
    XCloseDisplay(dpy);

    info("Finished. Encoded %d frames to %s (nominal %d fps)", frame, output_file, fps);
    return 0;
}
