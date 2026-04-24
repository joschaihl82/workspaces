/*
 * screenrec_timing.c
 *
 * Amalgamated screen recorder with per-step microsecond timing enabled by default.
 * - Captures X11 root window, overlays cursor, optional webcam overlay (v4l2).
 * - Encodes frames with external minih264e API.
 * - Logs per-second encoded frames and detailed per-step timing (microseconds).
 *
 * Build:
 *   gcc -O3 -march=native -ffast-math -g -Wall screenrec_timing.c minih264e.c -o screenrec_timing -lX11 -lXfixes -lpthread
 *
 * Notes:
 * - Timing instrumentation is enabled by default. Use -notiming to disable.
 * - This file is based on your original screenrec.c with timing added around
 *   capture, conversion, cursor blend, webcam read/scale/preview/overlay,
 *   rgb->yuv conversion, encode, and write steps.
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

#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

/* Defaults */
#define DEFAULT_OUTPUT "out.264"
#define DEFAULT_FPS 25
#define DEFAULT_QP 33
#define DEFAULT_GOP (DEFAULT_FPS*2)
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
static int kbps = 0;
static int speed = 0;
static int denoise = 0;
static int psnr = 0;
static int threads = 0;
static int stats = 0;
static int fps = DEFAULT_FPS;
static const char *webcam_dev = WEBCAM_DEV;

/* Timing flag: enabled by default */
static int timing_enabled = 1;

/* Encoder structures */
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
        else if (!strcmp(argv[i], "-notiming")) { timing_enabled = 0; }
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

    /* Y plane */
    for (int r = 0; r < height; ++r) {
        const uint8_t *s = src_rgb + r * width * 3;
        uint8_t *y = y_plane + r * width;
        for (int c = 0; c < width; ++c) {
            int R = s[0], G = s[1], B = s[2];
            int Y = (  66*R + 129*G +  25*B + 128) >> 8;
            Y += 16;
            if (Y < 0) Y = 0; if (Y > 255) Y = 255;
            y[c] = (uint8_t)Y;
            s += 3;
        }
    }
    /* U and V (4:2:0) */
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
        if (errno == EAGAIN) return -2; /* no frame available right now */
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
                if (r < 0) r = 0; if (r > 255) r = 255;
                if (g < 0) g = 0; if (g > 255) g = 255;
                if (b < 0) b = 0; if (b > 255) b = 255;
                d[0] = r; d[1] = g; d[2] = b; d += 3;

                c = y1 - 16;
                r = (298 * c + 409 * e + 128) >> 8;
                g = (298 * c - 100 * dcol - 208 * e + 128) >> 8;
                b = (298 * c + 516 * dcol + 128) >> 8;
                if (r < 0) r = 0; if (r > 255) r = 255;
                if (g < 0) g = 0; if (g > 255) g = 255;
                if (b < 0) b = 0; if (b > 255) b = 255;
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

/* -------------------- XImage preview helpers -------------------- */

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

/* -------------------- End helpers -------------------- */

int main(int argc, char *argv[]) {
    if (!parse_args(argc, argv)) {
        fprintf(stderr, "Usage: %s [-size WIDTHxHEIGHT] [-o out.264] [-qpN] [-kbpsN] [-fpsN] [-maxframesN] [-stats] [-webcam /dev/video0] [-notiming]\n", argv[0]);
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
    buf_in = (uint8_t*)malloc(frame_size);
    buf_save = (uint8_t*)malloc(frame_size);
    rgb_buf = (uint8_t*)malloc((size_t)g_w * (size_t)g_h * 3);
    if (!buf_in || !buf_save || !rgb_buf) {
        fprintf(stderr, "Out of memory\n");
        if (buf_in) free(buf_in); if (buf_save) free(buf_save); if (rgb_buf) free(rgb_buf);
        XCloseDisplay(dpy);
        return 1;
    }

    fout = fopen(output_file, "wb");
    if (!fout) { fprintf(stderr, "Cannot open output file %s\n", output_file); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy); return 1; }

    /* Initialize encoder create_param */
    memset(&create_param, 0, sizeof(create_param));
    create_param.enableNEON = 0;
    create_param.gop = gop;
    create_param.height = g_h;
    create_param.width  = g_w;
    create_param.max_long_term_reference_frames = 0;
    create_param.fine_rate_control_flag = 0;
    create_param.const_input_flag = psnr ? 0 : 1;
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
    int screen_w = DisplayWidth(dpy, screen);
    int screen_h = DisplayHeight(dpy, screen);
    int win_x = screen_w - win_w - WEBCAM_MARGIN;
    int win_y = 30; /* fixed top offset to avoid y=0 flicker */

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
    hints.decorations = 0; /* 0 = no decorations */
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

    /* Nominal frame interval and start time */
    long long frame_interval_ns = 1000000000LL / fps;
    long long t_start_ns = now_ns();

    /* --- Per-second encoded frames logging state --- */
    long long last_log_ns = t_start_ns;
    int frames_last_second = 0;
    int total_encoded_frames = 0;

    /* --- Timing accumulators (microseconds) --- */
    long long t_capture_total = 0;        /* XGetImage */
    long long t_ximage_to_rgb_total = 0;  /* XImage -> RGB conversion */
    long long t_cursor_total = 0;         /* cursor blend */
    long long t_webcam_read_total = 0;    /* v4l2 read */
    long long t_webcam_scale_total = 0;   /* scale_nn_rgb */
    long long t_webcam_preview_total = 0; /* XPutImage preview */
    long long t_overlay_total = 0;        /* overlay webcam into screen */
    long long t_rgb2yuv_total = 0;       /* rgb_to_yuv420p */
    long long t_encode_total = 0;        /* H264E_encode */
    long long t_write_total = 0;         /* write_coded_frame */
    long long t_other_total = 0;         /* other small ops */

    long long steps_count = 0;           /* frames counted for timing */
    long long timing_last_log_ns = t_start_ns;

    info("Starting capture %dx%d @ %d fps -> %s", g_w, g_h, fps, output_file);
    info("Encoder QP=%d GOP=%d kbps=%d speed=%d threads=%d timing=%s", qp, gop, kbps, speed, threads, timing_enabled ? "ON" : "OFF");

    int frame = 0;
    while (frame < max_frames && !stop_requested) {
        long long loop_start_ns = now_ns();

        /* nominal timing bookkeeping */
        long long now = loop_start_ns;
        long long elapsed_ns = now - t_start_ns;
        long long target_frame = elapsed_ns / frame_interval_ns;
        if (target_frame > frame) {
            if (target_frame >= max_frames) { frame = (int)max_frames; break; }
            frame = (int)target_frame;
        }

        /* --- Capture screen (XGetImage) --- */
        long long t0 = now_ns();
        XImage *img = XGetImage(dpy, root, 0, 0, g_w, g_h, AllPlanes, ZPixmap);
        if (!img) { warn("XGetImage failed"); break; }
        long long t1 = now_ns();
        if (timing_enabled) t_capture_total += (t1 - t0) / 1000LL;

        /* --- XImage -> RGB conversion --- */
        t0 = now_ns();
        ximage_to_rgb_fast(img, rgb_buf, g_w, g_h);
        t1 = now_ns();
        if (timing_enabled) t_ximage_to_rgb_total += (t1 - t0) / 1000LL;

        /* --- Cursor blending --- */
        t0 = now_ns();
        XFixesCursorImage *cimg = XFixesGetCursorImage(dpy);
        if (cimg) {
            blend_cursor_into_rgb(rgb_buf, g_w, g_h, (int)cimg->x, (int)cimg->y, cimg);
            XFree(cimg);
        }
        t1 = now_ns();
        if (timing_enabled) t_cursor_total += (t1 - t0) / 1000LL;

        /* --- Webcam read, scale, preview, overlay --- */
        if (vstate.fd >= 0 && webcam_native_rgb && webcam_scaled_rgb) {
            /* get current window attributes (size & position may change) */
            XWindowAttributes wattr;
            if (XGetWindowAttributes(dpy, cam_win, &wattr)) {
                win_w = wattr.width; win_h = wattr.height;
                screen_w = DisplayWidth(dpy, screen);
                screen_h = DisplayHeight(dpy, screen);
                win_x = screen_w - win_w - WEBCAM_MARGIN;
                win_y = 30;
                XMoveWindow(dpy, cam_win, win_x, win_y);
            }

            /* read a webcam frame (non-blocking) */
            t0 = now_ns();
            int r = v4l2_read_frame_rgb(&vstate, webcam_native_rgb, vstate.width, vstate.height);
            t1 = now_ns();
            if (timing_enabled) t_webcam_read_total += (t1 - t0) / 1000LL;

            if (r == 0) {
                /* ensure scaled buffer is large enough */
                size_t needed = (size_t)win_w * (size_t)win_h * 3;
                if (needed > (size_t)WEBCAM_DEF_W * WEBCAM_DEF_H * 3) {
                    uint8_t *tmp = (uint8_t*)realloc(webcam_scaled_rgb, needed);
                    if (tmp) webcam_scaled_rgb = tmp;
                    else warn("Failed to realloc webcam_scaled_rgb");
                }

                /* scale native -> window size */
                t0 = now_ns();
                scale_nn_rgb(webcam_native_rgb, vstate.width, vstate.height, webcam_scaled_rgb, win_w, win_h);
                t1 = now_ns();
                if (timing_enabled) t_webcam_scale_total += (t1 - t0) / 1000LL;

                /* Update XImage for preview */
                if (!cam_ximg || cam_ximg_w != win_w || cam_ximg_h != win_h) {
                    if (cam_ximg) {
                        XDestroyImage(cam_ximg); /* frees cam_ximg_data too */
                        cam_ximg = NULL;
                        cam_ximg_data = NULL;
                        cam_ximg_w = cam_ximg_h = 0;
                    }
                    size_t bytes = (size_t)win_w * (size_t)win_h * 4;
                    cam_ximg_data = (uint8_t*)malloc(bytes);
                    if (cam_ximg_data) {
                        cam_ximg = XCreateImage(dpy, DefaultVisual(dpy, screen), DefaultDepth(dpy, screen),
                                                ZPixmap, 0, (char*)cam_ximg_data, win_w, win_h, 32, 0);
                        if (!cam_ximg) {
                            free(cam_ximg_data);
                            cam_ximg_data = NULL;
                        } else {
                            cam_ximg_w = win_w; cam_ximg_h = win_h;
                        }
                    } else {
                        warn("Failed to allocate cam_ximg_data");
                    }
                }

                if (cam_ximg && cam_ximg_data) {
                    t0 = now_ns();
                    fill_ximage_from_rgb32(cam_ximg_data, webcam_scaled_rgb, win_w, win_h);
                    GC gc = DefaultGC(dpy, screen);
                    XPutImage(dpy, cam_win, gc, cam_ximg, 0, 0, 0, 0, win_w, win_h);
                    XFlush(dpy);
                    t1 = now_ns();
                    if (timing_enabled) t_webcam_preview_total += (t1 - t0) / 1000LL;
                }

                /* overlay into screen rgb at top-right */
                t0 = now_ns();
                int ox = g_w - win_w - WEBCAM_MARGIN;
                int oy = 30;
                if (ox < 0) ox = 0;
                overlay_rgb(rgb_buf, g_w, g_h, webcam_scaled_rgb, win_w, win_h, ox, oy);
                t1 = now_ns();
                if (timing_enabled) t_overlay_total += (t1 - t0) / 1000LL;
            } else if (r == -2) {
                /* no frame available this iteration, ignore */
            } else {
                warn("Webcam read error, disabling webcam overlay");
                v4l2_close(&vstate);
                vstate.fd = -1;
            }
        }

        /* --- RGB -> YUV conversion --- */
        t0 = now_ns();
        rgb_to_yuv420p(rgb_buf, buf_in, g_w, g_h);
        t1 = now_ns();
        if (timing_enabled) t_rgb2yuv_total += (t1 - t0) / 1000LL;

        if (psnr) memcpy(buf_save, buf_in, frame_size);

        /* Prepare yuv pointers */
        yuv.yuv[0] = buf_in; yuv.stride[0] = g_w;
        yuv.yuv[1] = buf_in + g_w*g_h; yuv.stride[1] = g_w/2;
        yuv.yuv[2] = buf_in + g_w*g_h + (g_w*g_h)/4; yuv.stride[2] = g_w/2;

        /* --- Encode --- */
        t0 = now_ns();
        run_param.frame_type = 0;
        run_param.encode_speed = speed;
        if (kbps) {
            run_param.desired_frame_bytes = (kbps * 1000 / 8) / fps;
            if (run_param.desired_frame_bytes <= 0) run_param.desired_frame_bytes = 1;
            run_param.qp_min = 10; run_param.qp_max = 50;
        } else {
            run_param.qp_min = run_param.qp_max = qp;
            run_param.desired_frame_bytes = 0;
        }

        error = H264E_encode(enc, scratch, &run_param, &yuv, &coded_data, &sizeof_coded_data);
        t1 = now_ns();
        if (timing_enabled) t_encode_total += (t1 - t0) / 1000LL;

        if (error) {
            warn("H264E_encode error %d", error);
            XDestroyImage(img);
            break;
        }

        /* --- Write coded frame --- */
        t0 = now_ns();
        if (fout) {
            if (write_coded_frame(fout, coded_data, sizeof_coded_data) < 0) {
                XDestroyImage(img);
                break;
            }
        }
        t1 = now_ns();
        if (timing_enabled) t_write_total += (t1 - t0) / 1000LL;

        /* small cleanup and bookkeeping */
        t0 = now_ns();
        XDestroyImage(img);
        t1 = now_ns();
        if (timing_enabled) t_other_total += (t1 - t0) / 1000LL;

        /* update counters for per-second logging */
        total_encoded_frames++;
        frames_last_second++;
        steps_count++;

        /* per-second encoded frames log (as before) */
        long long now_log = now_ns();
        if (now_log - last_log_ns >= 1000000000LL) {
            long long seconds_passed = (now_log - last_log_ns) / 1000000000LL;
            info("Encoded %d frames in the last %lld second(s); total encoded: %d",
                 frames_last_second, seconds_passed, total_encoded_frames);
            frames_last_second = 0;
            last_log_ns += seconds_passed * 1000000000LL;
            if (last_log_ns < now_log - 1000000000LL) last_log_ns = now_log;
        }

        /* per-second timing log */
        if (timing_enabled && now_log - timing_last_log_ns >= 1000000000LL) {
            long long seconds_passed = (now_log - timing_last_log_ns) / 1000000000LL;
            if (steps_count > 0) {
                double avg_capture = (double)t_capture_total / (double)steps_count;
                double avg_ximg2rgb = (double)t_ximage_to_rgb_total / (double)steps_count;
                double avg_cursor = (double)t_cursor_total / (double)steps_count;
                double avg_webcam_read = (double)t_webcam_read_total / (double)steps_count;
                double avg_webcam_scale = (double)t_webcam_scale_total / (double)steps_count;
                double avg_webcam_preview = (double)t_webcam_preview_total / (double)steps_count;
                double avg_overlay = (double)t_overlay_total / (double)steps_count;
                double avg_rgb2yuv = (double)t_rgb2yuv_total / (double)steps_count;
                double avg_encode = (double)t_encode_total / (double)steps_count;
                double avg_write = (double)t_write_total / (double)steps_count;
                double avg_other = (double)t_other_total / (double)steps_count;

                long long total_us = t_capture_total + t_ximage_to_rgb_total + t_cursor_total +
                                     t_webcam_read_total + t_webcam_scale_total + t_webcam_preview_total +
                                     t_overlay_total + t_rgb2yuv_total + t_encode_total + t_write_total + t_other_total;
                double avg_total = (double)total_us / (double)steps_count;

                info("TIMING (last %llds): frames=%lld avg_total=%.0fus capture=%.0fus ximg2rgb=%.0fus rgb2yuv=%.0fus encode=%.0fus write=%.0fus",
                     seconds_passed, (long long)steps_count, avg_total, avg_capture, avg_ximg2rgb, avg_rgb2yuv, avg_encode, avg_write);

                if (stats) {
                    info("  breakdown (us): cursor=%.0f web_read=%.0f web_scale=%.0f web_preview=%.0f overlay=%.0f other=%.0f",
                         avg_cursor, avg_webcam_read, avg_webcam_scale, avg_webcam_preview, avg_overlay, avg_other);
                }
            } else {
                info("TIMING (last %llds): no frames measured", seconds_passed);
            }

            /* reset accumulators for next interval */
            t_capture_total = t_ximage_to_rgb_total = t_cursor_total = 0;
            t_webcam_read_total = t_webcam_scale_total = t_webcam_preview_total = 0;
            t_overlay_total = t_rgb2yuv_total = t_encode_total = t_write_total = t_other_total = 0;
            steps_count = 0;
            timing_last_log_ns += seconds_passed * 1000000000LL;
            if (timing_last_log_ns < now_log - 1000000000LL) timing_last_log_ns = now_log;
        }

        frame++;
    }

    /* Cleanup */
    if (vstate.fd >= 0) v4l2_close(&vstate);
    if (webcam_native_rgb) free(webcam_native_rgb);
    if (webcam_scaled_rgb) free(webcam_scaled_rgb);

    if (cam_ximg) {
        XDestroyImage(cam_ximg); /* frees cam_ximg_data too */
        cam_ximg = NULL;
        cam_ximg_data = NULL;
    }

    if (enc) free(enc);
    if (scratch) free(scratch);
    if (buf_in) free(buf_in);
    if (buf_save) free(buf_save);
    if (rgb_buf) free(rgb_buf);
    if (fout) fclose(fout);
    XDestroyWindow(dpy, cam_win);
    XCloseDisplay(dpy);

    info("Finished. Encoded %d frames to %s (nominal %d fps)", total_encoded_frames, output_file, fps);
    return 0;
}
