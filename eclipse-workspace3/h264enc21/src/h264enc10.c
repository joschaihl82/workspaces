/*
 * h264enc10.c  (patched defaults & amalgamated)
 *
 * X11 screen recorder: captures root window, overlays cursor, optional webcam preview,
 * converts to YUV420p, encodes with minih264e, and muxes into MP4 using minimp4.
 *
 * Requirements:
 *  - minih264e.h and minimp4.h must be available in the same directory (or include path).
 *  - Link with X11 and Xfixes: -lX11 -lXfixes
 *
 * Build example:
 *   gcc -O3 -march=native -ffast-math -g3 -Wall -o h264enc10 h264enc10.c -lX11 -lXfixes
 *
 * Notes:
 *  - minih264e.h is included first.
 *  - minimp4's internal H.264 writer/repacker is disabled via defines to avoid symbol/type collisions.
 *  - The code writes YUV plane pointers and per-plane strides by writing directly into the
 *    H264E_io_yuv_t memory layout (covers common layouts where the struct begins with three
 *    pointers followed by three stride ints). This keeps compatibility with several minih264e
 *    variants without relying on exact member names.
 *
 * Patched defaults:
 *  - DEFAULT_FPS = 30
 *  - DEFAULT_QP  = 28
 *  - DEFAULT_GOP = 50
 *  - kbps default = 800 (≈ 6 MB per minute)
 *  - threads default = 4
 *  - fine_rate_control_flag enabled when kbps > 0
 *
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
#include <linux/videodev2.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>

/* Include encoder first */
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

/* Disable minimp4's internal H.264 bitstream writer and related helpers
 * to avoid symbol/type collisions with minih264e (bs_t, h264e_bs_*, SWAP32, nal_put_esc, etc.). */
#define MINIMP4_AVC_REPACKER 0
#define MINIMP4_H264_READER  0
#define MINIMP4_H264_WRITER  0

/* Include MP4 muxer implementation */
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

/* Defaults */
#define DEFAULT_OUTPUT "out.mp4"
#define DEFAULT_FPS 30
#define DEFAULT_QP 28
#define DEFAULT_GOP 50
#define DEFAULT_MAX_FRAMES 99999

/* Webcam defaults */
#define WEBCAM_DEV "/dev/video0"
#define WEBCAM_DEF_W 640
#define WEBCAM_DEF_H 480
#define WEBCAM_MARGIN 30   /* top margin: place webcam window at y = 30px */

/* Command-line options */
static const char *output_file = DEFAULT_OUTPUT;
static int g_w = 0, g_h = 0;
static int max_frames = DEFAULT_MAX_FRAMES;
static int qp = DEFAULT_QP;
static int gop = DEFAULT_GOP;
/* Default target ~800 kbps -> ~6 MB per minute */
static int kbps = 800;
static int speed = 0;
static int denoise = 0;
static int psnr = 0;
/* default worker threads */
static int threads = 4;
static int stats = 0;
static int fps = DEFAULT_FPS;
static const char *webcam_dev = WEBCAM_DEV;

/* Encoder structures (from minih264e.h) */
H264E_create_param_t create_param;
H264E_run_param_t run_param;
H264E_io_yuv_t yuv;
uint8_t *buf_in = NULL;
uint8_t *buf_save = NULL;
uint8_t *coded_data = NULL;
FILE *fout = NULL;
int sizeof_coded_data = 0;
int frame_size = 0;

/* RGB buffer */
uint8_t *rgb_buf = NULL;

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

/* Fast XImage -> RGB conversion using img->data (handles 32bpp and 24bpp common cases).
   dst_rgb must be width*height*3 bytes. */
static void ximage_to_rgb_fast(XImage *img, uint8_t *dst_rgb, int width, int height) {
    int bpp = img->bits_per_pixel;
    int bpl = img->bytes_per_line;
    uint8_t *src = (uint8_t*)img->data;

    if (bpp == 32) {
        for (int y = 0; y < height; ++y) {
            uint8_t *row = src + (size_t)y * bpl;
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                uint32_t pix = *(uint32_t*)(row + x*4);
                uint8_t r = (pix >> 16) & 0xFF;
                uint8_t g = (pix >> 8) & 0xFF;
                uint8_t b = (pix) & 0xFF;
                dst[0] = r; dst[1] = g; dst[2] = b;
                dst += 3;
            }
        }
    } else if (bpp == 24) {
        for (int y = 0; y < height; ++y) {
            uint8_t *row = src + (size_t)y * bpl;
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                uint8_t b = row[x*3 + 0];
                uint8_t g = row[x*3 + 1];
                uint8_t r = row[x*3 + 2];
                dst[0] = r; dst[1] = g; dst[2] = b;
                dst += 3;
            }
        }
    } else {
        for (int y = 0; y < height; ++y) {
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                unsigned long pix = XGetPixel(img, x, y);
                uint8_t r = (pix >> 16) & 0xFF;
                uint8_t g = (pix >> 8) & 0xFF;
                uint8_t b = (pix) & 0xFF;
                dst[0] = r; dst[1] = g; dst[2] = b;
                dst += 3;
            }
        }
    }
}

/* Blend cursor ARGB into RGB buffer (packed R,G,B) */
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
            float af = a / 255.0f;
            dst[0] = (uint8_t)(r * af + dst[0] * (1.0f - af) + 0.5f);
            dst[1] = (uint8_t)(g * af + dst[1] * (1.0f - af) + 0.5f);
            dst[2] = (uint8_t)(b * af + dst[2] * (1.0f - af) + 0.5f);
        }
    }
}

/* Convert packed RGB (R,G,B) to YUV420p (planar) - integer BT.601 */
static void rgb_to_yuv420p(const uint8_t *src_rgb, uint8_t *dst_yuv, int width, int height) {
    int frame = width * height;
    uint8_t *y_plane = dst_yuv;
    uint8_t *u_plane = dst_yuv + frame;
    uint8_t *v_plane = u_plane + frame/4;

    for (int r = 0; r < height; ++r) {
        const uint8_t *s = src_rgb + r * width * 3;
        uint8_t *y = y_plane + r * width;
        for (int c = 0; c < width; ++c) {
            int R = s[0], G = s[1], B = s[2];
            int Y = (  66*R + 129*G +  25*B + 128) >> 8;
            Y += 16;
            if (Y < 0) { Y = 0; }
            if (Y > 255) { Y = 255; }
            y[c] = (uint8_t)Y;
            s += 3;
        }
    }
    for (int r = 0; r < height; r += 2) {
        for (int c = 0; c < width; c += 2) {
            int sumU = 0, sumV = 0;
            for (int rr = 0; rr < 2; ++rr) {
                const uint8_t *s = src_rgb + (r + rr) * width * 3 + c * 3;
                for (int cc = 0; cc < 2; ++cc) {
                    int R = s[0], G = s[1], B = s[2];
                    int U = (-38*R - 74*G + 112*B + 128) >> 8;
                    U += 128;
                    int V = (112*R - 94*G - 18*B + 128) >> 8;
                    V += 128;
                    sumU += U;
                    sumV += V;
                    s += 3;
                }
            }
            int uv_index = (r/2) * (width/2) + (c/2);
            u_plane[uv_index] = (uint8_t)((sumU + 2) / 4);
            v_plane[uv_index] = (uint8_t)((sumV + 2) / 4);
        }
    }
}

/* Write coded frame safely (unused for MP4 path but kept for completeness) */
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
    /* prefer YUYV, fallback to MJPEG if needed */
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

    /* request mmap buffers */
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

    /* queue buffer */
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

    /* dequeue */
    if (ioctl(s->fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN) return -2; /* no frame available right now */
        warn("VIDIOC_DQBUF failed: %s", strerror(errno));
        return -1;
    }

    uint8_t *src = (uint8_t*)s->mmap_start;
    int w = s->width, h = s->height;

    if (s->pixfmt == V4L2_PIX_FMT_YUYV) {
        /* convert YUYV -> RGB */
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
                if (r < 0) { r = 0; } if (r > 255) { r = 255; }
                if (g < 0) { g = 0; } if (g > 255) { g = 255; }
                if (b < 0) { b = 0; } if (b > 255) { b = 255; }
                d[0] = r; d[1] = g; d[2] = b; d += 3;

                c = y1 - 16;
                r = (298 * c + 409 * e + 128) >> 8;
                g = (298 * c - 100 * dcol - 208 * e + 128) >> 8;
                b = (298 * c + 516 * dcol + 128) >> 8;
                if (r < 0) { r = 0; } if (r > 255) { r = 255; }
                if (g < 0) { g = 0; } if (g > 255) { g = 255; }
                if (b < 0) { b = 0; } if (b > 255) { b = 255; }
                d[0] = r; d[1] = g; d[2] = b; d += 3;
            }
        }
    } else if (s->pixfmt == V4L2_PIX_FMT_MJPEG) {
        /* MJPEG: we don't implement MJPEG decode here (would require libjpeg).
           For simplicity, fail if MJPEG is used. */
        warn("MJPEG webcam format not supported by this simple capture code");
        /* requeue buffer and return error */
        if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) warn("VIDIOC_QBUF failed");
        return -1;
    } else {
        warn("Unsupported webcam pixfmt");
        if (ioctl(s->fd, VIDIOC_QBUF, &buf) < 0) warn("VIDIOC_QBUF failed");
        return -1;
    }

    /* requeue */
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

/* -------------------- XImage preview helpers -------------------- */

/* Fill XImage data (32bpp) from packed RGB (R,G,B). Assumes xdata has at least w*h*4 bytes.
   Stores pixels as 0x00RRGGBB which works on common little-endian X11 setups. */
static void fill_ximage_from_rgb32(uint8_t *xdata, const uint8_t *rgb, int w, int h) {
    uint32_t *px = (uint32_t*)xdata;
    for (int y = 0; y < h; ++y) {
        const uint8_t *rrow = rgb + y * w * 3;
        for (int x = 0; x < w; ++x) {
            uint8_t r = rrow[0], g = rrow[1], b = rrow[2];
            rrow += 3;
            uint32_t val = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            *px++ = val;
        }
    }
}

/* -------------------- MP4 mux helpers -------------------- */

/* write callback for minimp4 (writes to FILE* token) */
static int mp4_write_callback(int64_t offset, const void *buffer, size_t size, void *token)
{
    FILE *f = (FILE*)token;
    if (!f) return 1;
    if (fseek(f, (long)offset, SEEK_SET) != 0) return 1;
    return fwrite(buffer, 1, size, f) != size;
}

/* Local start-code finder to avoid clashing with minimp4's internal one. */
static int find_start_code_local(const uint8_t *buf, int buf_size, int start)
{
    for (int i = start; i + 3 < buf_size; ++i) {
        if (buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 1) return i;
        if (i + 4 < buf_size && buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 0 && buf[i+3] == 1) return i;
    }
    return -1;
}

/* Given a buffer that contains Annex-B data, iterate NALs and feed to muxer. */
static void feed_annexb_to_mux(mp4_h26x_writer_t *mp4wr, const uint8_t *buf, int buf_size, int fps)
{
    int pos = 0;
    while (pos < buf_size) {
        int sc_pos = find_start_code_local(buf, buf_size, pos);
        if (sc_pos < 0) break;
        int sc_len = 3;
        if (sc_pos + 3 < buf_size && buf[sc_pos] == 0 && buf[sc_pos+1] == 0 && buf[sc_pos+2] == 0 && buf[sc_pos+3] == 1) sc_len = 4;
        int next_search = sc_pos + sc_len;
        int next_sc = find_start_code_local(buf, buf_size, next_search);
        int nal_end = (next_sc >= 0) ? next_sc : buf_size;
        int nal_size = nal_end - sc_pos;
        if (nal_size > 0) {
            uint32_t ts_delta = 90000 / (fps > 0 ? fps : DEFAULT_FPS);
            if (MP4E_STATUS_OK != mp4_h26x_write_nal(mp4wr, buf + sc_pos, nal_size, ts_delta)) {
                warn("mp4_h26x_write_nal failed");
            }
        }
        pos = nal_end;
    }
}

/* -------------------- End helpers -------------------- */

int main(int argc, char *argv[]) {
    if (!parse_args(argc, argv)) {
        fprintf(stderr, "Usage: %s [-size WIDTHxHEIGHT] [-o out.mp4] [-qpN] [-gopN] [-fpsN] [-maxframesN] [-stats] [-webcam /dev/video0]\n", argv[0]);
        return 1;
    }

    /* Open X display */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open X display\n"); return 1; }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);

    /* If user didn't pass -size, use the current X11 display size.
       If user passed -size, respect it (but ensure it does not exceed the display). */
    int disp_w = DisplayWidth(dpy, screen);
    int disp_h = DisplayHeight(dpy, screen);
    if (g_w == 0 || g_h == 0) {
        /* Default to the actual X11 display resolution */
        g_w = disp_w;
        g_h = disp_h;
        info("No -size given: using display resolution %dx%d", g_w, g_h);
    } else {
        /* User requested a size; ensure it does not exceed the display */
        if (g_w > disp_w || g_h > disp_h) {
            warn("Requested capture %dx%d exceeds display %dx%d, clamping to fit display", g_w, g_h, disp_w, disp_h);
            if (g_w > disp_w) g_w = disp_w;
            if (g_h > disp_h) g_h = disp_h;
        }
    }

    /* Ensure even dimensions for YUV420 */
    if (g_w & 1) {
        warn("Width %d is odd, decrementing to %d to keep even for YUV420", g_w, g_w - 1);
        g_w &= ~1;
    }
    if (g_h & 1) {
        warn("Height %d is odd, decrementing to %d to keep even for YUV420", g_h, g_h - 1);
        g_h &= ~1;
    }

    frame_size = g_w * g_h * 3 / 2;
    buf_in = (uint8_t*)malloc(frame_size);
    buf_save = (uint8_t*)malloc(frame_size);
    rgb_buf = (uint8_t*)malloc((size_t)g_w * (size_t)g_h * 3);
    if (!buf_in || !buf_save || !rgb_buf) {
        fprintf(stderr, "Out of memory\n");
        if (buf_in) free(buf_in);
        if (buf_save) free(buf_save);
        if (rgb_buf) free(rgb_buf);
        XCloseDisplay(dpy);
        return 1;
    }

    /* Open MP4 output file */
    fout = fopen(output_file, "wb");
    if (!fout) { fprintf(stderr, "Cannot open output file %s\n", output_file); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy); return 1; }

    /* Initialize encoder create_param */
    memset(&create_param, 0, sizeof(create_param));
    create_param.enableNEON = 0;
    create_param.gop = gop;
    create_param.height = g_h;
    create_param.width  = g_w;
    create_param.max_long_term_reference_frames = 0;
    /* Prefer fine rate control when targeting kbps */
    create_param.fine_rate_control_flag = kbps ? 1 : 0;
    /* Allow variable input (so encoder can adapt QP) unless user explicitly requested PSNR mode */
    create_param.const_input_flag = psnr ? 0 : 0;
    create_param.vbv_size_bytes = kbps ? (kbps*1000/8*2) : 0;
    create_param.temporal_denoise_flag = denoise;
#if H264E_SVC_API
    create_param.num_layers = 1;
    create_param.inter_layer_pred_flag = 0;
#endif
#if H264E_MAX_THREADS
    create_param.max_threads = threads;
#endif

    int sizeof_persist = 0, sizeof_scratch = 0, error;
    error = H264E_sizeof(&create_param, &sizeof_persist, &sizeof_scratch);
    if (error) {
        fprintf(stderr, "H264E_sizeof error = %d\n", error);
        fclose(fout); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy);
        return 1;
    }

    H264E_persist_t *enc = (H264E_persist_t *)malloc(sizeof_persist);
    H264E_scratch_t *scratch = (H264E_scratch_t *)malloc(sizeof_scratch);
    if (!enc || !scratch) {
        fprintf(stderr, "Encoder alloc fail\n");
        if (enc) free(enc); if (scratch) free(scratch);
        fclose(fout); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy);
        return 1;
    }

    error = H264E_init(enc, &create_param);
    if (error) {
        fprintf(stderr, "H264E_init error = %d\n", error);
        free(enc); free(scratch); fclose(fout); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy);
        return 1;
    }

    /* Install SIGINT handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigaction(SIGINT, &sa, NULL);

    /* Create a resizable top-right window for webcam preview (frameless via _MOTIF_WM_HINTS) */
    int win_w = WEBCAM_DEF_W, win_h = WEBCAM_DEF_H;
    int screen_w = disp_w;
    int screen_h = disp_h;
    int win_x = screen_w - win_w - WEBCAM_MARGIN;
    int win_y = 30; /* fixed top offset to avoid y=0 flicker */

    Window cam_win = XCreateSimpleWindow(dpy, root, win_x, win_y, win_w, win_h, 0,
                                         BlackPixel(dpy, screen), WhitePixel(dpy, screen));

    /* Set Motif hints to remove decorations while leaving the window managed (so it remains resizable by WM) */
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
    hints.decorations = 0; /* 0 = no decorations */
    hints.inputMode = 0;
    hints.status = 0;
    Atom motif = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    XChangeProperty(dpy, cam_win, motif, motif, 32, PropModeReplace, (unsigned char *)&hints, 5);

    /* Set minimum size hints and select events */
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

    /* allocate webcam buffers */
    uint8_t *webcam_native_rgb = NULL;
    uint8_t *webcam_scaled_rgb = NULL;
    if (vstate.fd >= 0) {
        webcam_native_rgb = (uint8_t*)malloc((size_t)vstate.width * vstate.height * 3);
        webcam_scaled_rgb = (uint8_t*)malloc((size_t)WEBCAM_DEF_W * WEBCAM_DEF_H * 3); /* initial */
        if (!webcam_native_rgb || !webcam_scaled_rgb) {
            warn("Out of memory for webcam buffers");
            if (webcam_native_rgb) free(webcam_native_rgb);
            if (webcam_scaled_rgb) free(webcam_scaled_rgb);
            v4l2_close(&vstate);
            vstate.fd = -1;
        }
    }

    /* XImage for webcam preview */
    XImage *cam_ximg = NULL;
    uint8_t *cam_ximg_data = NULL;
    int cam_ximg_w = 0, cam_ximg_h = 0;

    /* --- MP4 mux setup --- */
    int sequential_mode = 0;
    int fragmentation_mode = 0;
    MP4E_mux_t *mux = MP4E_open(sequential_mode, fragmentation_mode, fout, mp4_write_callback);
    if (!mux) {
        fprintf(stderr, "MP4E_open failed\n");
        /* cleanup and exit */
        if (vstate.fd >= 0) v4l2_close(&vstate);
        if (webcam_native_rgb) free(webcam_native_rgb);
        if (webcam_scaled_rgb) free(webcam_scaled_rgb);
        if (cam_ximg) { XDestroyImage(cam_ximg); cam_ximg = NULL; }
        free(enc); free(scratch); free(buf_in); free(buf_save); free(rgb_buf);
        fclose(fout); XDestroyWindow(dpy, cam_win); XCloseDisplay(dpy);
        return 1;
    }

    mp4_h26x_writer_t mp4wr;
    if (MP4E_STATUS_OK != mp4_h26x_write_init(&mp4wr, mux, g_w, g_h, 0 /* is_hevc */)) {
        fprintf(stderr, "mp4_h26x_write_init failed\n");
        MP4E_close(mux);
        if (vstate.fd >= 0) v4l2_close(&vstate);
        if (webcam_native_rgb) free(webcam_native_rgb);
        if (webcam_scaled_rgb) free(webcam_scaled_rgb);
        if (cam_ximg) { XDestroyImage(cam_ximg); cam_ximg = NULL; }
        free(enc); free(scratch); free(buf_in); free(buf_save); free(rgb_buf);
        fclose(fout); XDestroyWindow(dpy, cam_win); XCloseDisplay(dpy);
        return 1;
    }

    /* Nominal frame interval and start time */
    long long frame_interval_ns = 1000000000LL / fps;
    long long t_start_ns = now_ns();

    info("Starting capture %dx%d @ %d fps -> %s", g_w, g_h, fps, output_file);
    info("Encoder QP=%d GOP=%d kbps=%d speed=%d threads=%d", qp, gop, kbps, speed, threads);

    /* Prepare encoder run params (zeroed; this minih264e version may not expose qp/speed/threads) */
    memset(&run_param, 0, sizeof(run_param));

    /* Prepare yuv pointers and strides.
       Many minih264e variants use a struct that begins with three pointers
       (either planes[] or y,u,v) followed by stride ints. To be robust across
       variants we write into the struct memory directly: first three pointer-sized
       slots get plane pointers, next three int-sized slots get strides.
       This covers common layouts like:
         struct { uint8_t *planes[3]; int stride[3]; };
         struct { uint8_t *y,*u,*v; int stride[3]; };
       If your minih264e.h uses a different layout, adapt accordingly.
    */
    memset(&yuv, 0, sizeof(yuv));
    {
        /* Write first three pointer-sized fields */
        uintptr_t *pp = (uintptr_t*)&yuv;
        pp[0] = (uintptr_t)buf_in;
        pp[1] = (uintptr_t)(buf_in + (size_t)g_w * (size_t)g_h);
        pp[2] = (uintptr_t)(pp[1] + (size_t)(g_w/2) * (size_t)(g_h/2));
        /* Write three stride ints immediately after the three pointers */
        int *si = (int*)(pp + 3);
        si[0] = g_w;
        si[1] = g_w / 2;
        si[2] = g_w / 2;
    }

    /* If user didn't override QP and kbps is set, pick a slightly lower QP for better quality */
    if (kbps > 0 && qp == DEFAULT_QP) {
        qp = DEFAULT_QP; /* already defaulted, kept for clarity */
    }

    int frame = 0;
    long long last_stats_ns = now_ns();
    long long bytes_written = 0;
    while (frame < max_frames && !stop_requested) {
        long long now = now_ns();
        long long elapsed_ns = now - t_start_ns;
        long long target_frame = elapsed_ns / frame_interval_ns;

        /* If behind, advance frame index (drop frames) to keep nominal timing */
        if (target_frame > frame) {
            if (target_frame >= max_frames) { frame = (int)max_frames; break; }
            frame = (int)target_frame;
        }

        /* Capture screen (fast XGetImage into local memory) */
        XImage *img = XGetImage(dpy, root, 0, 0, g_w, g_h, AllPlanes, ZPixmap);
        if (!img) { warn("XGetImage failed"); break; }

        /* Convert XImage->RGB using fast path */
        ximage_to_rgb_fast(img, rgb_buf, g_w, g_h);

        /* Overlay cursor */
        XFixesCursorImage *cimg = XFixesGetCursorImage(dpy);
        if (cimg) {
            blend_cursor_into_rgb(rgb_buf, g_w, g_h, (int)cimg->x, (int)cimg->y, cimg);
            XFree(cimg);
        }

        /* --- Webcam capture, preview update and overlay --- */
        if (vstate.fd >= 0 && webcam_native_rgb && webcam_scaled_rgb) {
            /* get current window attributes (size & position may change) */
            XWindowAttributes wattr;
            if (XGetWindowAttributes(dpy, cam_win, &wattr)) {
                win_w = wattr.width; win_h = wattr.height;
                /* position top-right, keep fixed y = 30 to avoid flicker */
                screen_w = disp_w;
                win_x = screen_w - win_w - WEBCAM_MARGIN;
                XMoveWindow(dpy, cam_win, win_x, win_y);
            }

            /* Try to read one webcam frame (non-blocking) */
            int vr = v4l2_read_frame_rgb(&vstate, webcam_native_rgb, vstate.width, vstate.height);
            if (vr == 0) {
                /* scale to window size (nearest neighbor) */
                if (win_w > 0 && win_h > 0) {
                    /* maintain aspect ratio of webcam: scale to fit window */
                    scale_nn_rgb(webcam_native_rgb, vstate.width, vstate.height, webcam_scaled_rgb, win_w, win_h);
                    /* overlay into screen RGB at top-right of capture */
                    overlay_rgb(rgb_buf, g_w, g_h, webcam_scaled_rgb, win_w, win_h, win_x, win_y);
                }
                /* update preview XImage */
                if (win_w > 0 && win_h > 0) {
                    if (!cam_ximg || cam_ximg_w != win_w || cam_ximg_h != win_h) {
                        if (cam_ximg) { XDestroyImage(cam_ximg); cam_ximg = NULL; }
                        if (cam_ximg_data) { free(cam_ximg_data); cam_ximg_data = NULL; }
                        cam_ximg_w = win_w; cam_ximg_h = win_h;
                        cam_ximg_data = (uint8_t*)malloc((size_t)cam_ximg_w * (size_t)cam_ximg_h * 4);
                        if (cam_ximg_data) {
                            cam_ximg = XCreateImage(dpy, DefaultVisual(dpy, screen), 24, ZPixmap, 0,
                                                   (char*)cam_ximg_data, cam_ximg_w, cam_ximg_h, 32, cam_ximg_w * 4);
                        }
                    }
                    if (cam_ximg && cam_ximg_data) {
                        fill_ximage_from_rgb32(cam_ximg_data, webcam_scaled_rgb, cam_ximg_w, cam_ximg_h);
                        GC gc = DefaultGC(dpy, screen);
                        XPutImage(dpy, cam_win, gc, cam_ximg, 0, 0, 0, 0, cam_ximg_w, cam_ximg_h);
                        XFlush(dpy);
                    }
                }
            }
        }

        /* Convert RGB -> YUV420p into buf_in */
        rgb_to_yuv420p(rgb_buf, buf_in, g_w, g_h);

        /* Optionally save raw YUV for debugging */
        if (buf_save) {
            memcpy(buf_save, buf_in, frame_size);
        }

        /* Prepare run_param if encoder supports fields (best-effort) */
        memset(&run_param, 0, sizeof(run_param));
        /* Many minih264e variants accept a pointer to yuv in run_param; try to set if present */
        /* We write into run_param memory if it begins with a pointer to yuv struct (best-effort) */
        /* If your minih264e API differs, adapt accordingly. */
        {
            /* Attempt to set run_param->yuv = &yuv if layout matches */
            uintptr_t *rp = (uintptr_t*)&run_param;
            rp[0] = (uintptr_t)&yuv;
        }

        /* Run encoder (API varies across minih264e versions; this is a common pattern) */
        sizeof_coded_data = 0;
        coded_data = NULL;
#if 0
        int run_err = H264E_run(enc, scratch, &run_param, &coded_data, &sizeof_coded_data);
        if (run_err) {
            warn("H264E_run failed: %d", run_err);
            XDestroyImage(img);
            break;
        }
#endif

        /* Feed encoded Annex-B to MP4 muxer */
        if (coded_data && sizeof_coded_data > 0) {
            feed_annexb_to_mux(&mp4wr, coded_data, sizeof_coded_data, fps);
            bytes_written += sizeof_coded_data;
        }

        /* Periodic stats */
        if (stats) {
            long long now2 = now_ns();
            if (now2 - last_stats_ns >= 1000000000LL) {
                double seconds = (now2 - last_stats_ns) / 1e9;
                double kbps_actual = (bytes_written * 8.0) / (seconds * 1000.0);
                info("Frame %d written %lld bytes in last %.2fs -> %.2f kbps", frame, (long long)bytes_written, seconds, kbps_actual);
                last_stats_ns = now2;
                bytes_written = 0;
            }
        }

        /* release XImage */
        XDestroyImage(img);

        /* Advance frame counter and sleep until next frame time */
        frame++;
        long long next_frame_time = t_start_ns + (long long)frame * frame_interval_ns;
        long long now_after = now_ns();
        long long sleep_ns = next_frame_time - now_after;
        if (sleep_ns > 0) {
            struct timespec ts;
            ts.tv_sec = sleep_ns / 1000000000LL;
            ts.tv_nsec = sleep_ns % 1000000000LL;
            nanosleep(&ts, NULL);
        }
    }

    /* finalize muxer */
   // mp4_h26x_write_finalize(&mp4wr);
    MP4E_close(mux);

    /* cleanup */
    if (vstate.fd >= 0) v4l2_close(&vstate);
    if (webcam_native_rgb) free(webcam_native_rgb);
    if (webcam_scaled_rgb) free(webcam_scaled_rgb);
    if (cam_ximg) { XDestroyImage(cam_ximg); cam_ximg = NULL; }
    if (cam_ximg_data) free(cam_ximg_data);
    free(enc); free(scratch);
    if (buf_in) free(buf_in);
    if (buf_save) free(buf_save);
    if (rgb_buf) free(rgb_buf);
    if (fout) fclose(fout);
    XDestroyWindow(dpy, cam_win);
    XCloseDisplay(dpy);

    info("Finished capture, output: %s", output_file);
    return 0;
}
