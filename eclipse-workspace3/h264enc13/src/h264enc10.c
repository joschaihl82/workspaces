// screenrec.c
// Fast X11 screen recorder: captures root window, overlays cursor, converts to YUV420p,
// encodes with minih264 encoder, handles Ctrl+C, nominal 25 fps timing (no sleeping).
//
// Build:
//   gcc -O2 screenrec.c -o screenrec -lX11 -lXfixes -lm
//
// Requirements:
//   - minih264e.h and its implementation must be available in include/link path
//   - libX11 and libXfixes development headers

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
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>

#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

/* Defaults */
#define DEFAULT_OUTPUT "out.264"
#define DEFAULT_FPS 25
#define DEFAULT_QP 33
#define DEFAULT_GOP 20
#define DEFAULT_MAX_FRAMES 99999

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
        /* Common case: 4 bytes per pixel */
        for (int y = 0; y < height; ++y) {
            uint8_t *row = src + (size_t)y * bpl;
            uint8_t *dst = dst_rgb + (size_t)y * width * 3;
            for (int x = 0; x < width; ++x) {
                uint32_t pix = *(uint32_t*)(row + x*4);
                /* Try to extract R,G,B in common order 0xAARRGGBB or 0x00RRGGBB */
                uint8_t r = (pix >> 16) & 0xFF;
                uint8_t g = (pix >> 8) & 0xFF;
                uint8_t b = (pix) & 0xFF;
                dst[0] = r; dst[1] = g; dst[2] = b;
                dst += 3;
            }
        }
    } else if (bpp == 24) {
        /* 3 bytes per pixel packed */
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
        /* Fallback: use XGetPixel (slow) but robust */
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

int main(int argc, char *argv[]) {
    if (!parse_args(argc, argv)) {
        fprintf(stderr, "Usage: %s [-size WIDTHxHEIGHT] [-o out.264] [-qpN] [-kbpsN] [-fpsN] [-maxframesN] [-stats]\n", argv[0]);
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

    /* Nominal frame interval and start time */
    long long frame_interval_ns = 1000000000LL / fps;
    long long t_start_ns = now_ns();

    info("Starting capture %dx%d @ %d fps -> %s", g_w, g_h, fps, output_file);
    info("Encoder QP=%d GOP=%d kbps=%d speed=%d threads=%d", qp, gop, kbps, speed, threads);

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

        /* Convert RGB->YUV420p */
        rgb_to_yuv420p(rgb_buf, buf_in, g_w, g_h);

        if (psnr) memcpy(buf_save, buf_in, frame_size);

        /* Prepare yuv pointers */
        yuv.yuv[0] = buf_in; yuv.stride[0] = g_w;
        yuv.yuv[1] = buf_in + g_w*g_h; yuv.stride[1] = g_w/2;
        yuv.yuv[2] = buf_in + g_w*g_h + (g_w*g_h)/4; yuv.stride[2] = g_w/2;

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
        if (error) {
            warn("H264E_encode error %d", error);
            XDestroyImage(img);
            break;
        }

        if (stats) info("frame=%d bytes=%d", frame, sizeof_coded_data);

        if (fout) {
            if (write_coded_frame(fout, coded_data, sizeof_coded_data) < 0) {
                XDestroyImage(img);
                break;
            }
        }

        XDestroyImage(img);

        frame++;

        if (stop_requested) {
            info("Stopping after frame %d", frame);
            break;
        }
    }

    /* Cleanup */
    if (enc) free(enc);
    if (scratch) free(scratch);
    if (buf_in) free(buf_in);
    if (buf_save) free(buf_save);
    if (rgb_buf) free(rgb_buf);
    if (fout) fclose(fout);
    XCloseDisplay(dpy);

    info("Finished. Encoded %d frames to %s (nominal %d fps)", frame, output_file, fps);
    return 0;
}
