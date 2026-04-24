// screenrec.c (final patched)
// Build: gcc -O2 screenrec.c -o screenrec -lX11 -lXfixes -lm -lasound -lpthread
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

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
#include <pthread.h>
#include <arpa/inet.h>
#include <alsa/asoundlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

#define MINIH264_IMPLEMENTATION
#include "minih264e.h"

/* Defaults */
#define DEFAULT_OUTPUT "out.h264a" /* custom container */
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
static uint64_t now_us(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec*1000000ULL + (t.tv_nsec/1000ULL);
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
            if (Y < 0) Y = 0; if (Y > 255) Y = 255;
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

/* Simple custom container: header + framed packets */
/* Helpers to write big-endian integers */
static void write_u32_be(FILE *f, uint32_t v) {
    uint32_t be = htonl(v);
    fwrite(&be, 4, 1, f);
}
static void write_u64_be(FILE *f, uint64_t v) {
    uint32_t hi = (uint32_t)(v >> 32);
    uint32_t lo = (uint32_t)(v & 0xFFFFFFFF);
    uint32_t be_hi = htonl(hi);
    uint32_t be_lo = htonl(lo);
    fwrite(&be_hi, 4, 1, f);
    fwrite(&be_lo, 4, 1, f);
}

/* Write container header */
static int write_container_header(FILE *f, int fps, int sample_rate, int channels) {
    if (!f) return -1;
    fwrite("MYH264A1", 8, 1, f); /* magic */
    uint8_t version = 1; fwrite(&version, 1, 1, f);
    uint8_t reserved = 0; fwrite(&reserved, 1, 1, f);
    write_u32_be(f, (uint32_t)fps);
    write_u32_be(f, (uint32_t)sample_rate);
    fwrite(&channels, 1, 1, f);
    uint8_t pad = 0; fwrite(&pad, 1, 1, f);
    fflush(f);
    return 0;
}

/* Write a framed packet: "PKT0" + type + size + pts_us + payload */
static int write_packet(FILE *f, char type, const uint8_t *data, uint32_t size, uint64_t pts_us) {
    if (!f) return -1;
    if (fwrite("PKT0", 4, 1, f) != 1) return -1;
    if (fwrite(&type, 1, 1, f) != 1) return -1;
    write_u32_be(f, size);
    write_u64_be(f, pts_us);
    if (size > 0) {
        if (fwrite(data, size, 1, f) != 1) return -1;
    }
    fflush(f);
    return 0;
}

/* Ensure data is flushed to disk */
static void flush_and_sync(FILE *f) {
    if (!f) return;
    fflush(f);
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
}

/* ALSA capture thread and ring buffer (S16_LE interleaved) */
#define AUDIO_RING_SLOTS 256
typedef struct {
    uint8_t *data;
    uint32_t size;
    uint64_t pts_us;
} audio_slot_t;
static audio_slot_t audio_ring[AUDIO_RING_SLOTS];
static int audio_ring_head = 0, audio_ring_tail = 0;
static pthread_mutex_t audio_ring_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t audio_ring_cond = PTHREAD_COND_INITIALIZER;
static volatile int audio_thread_running = 0;
static pthread_t audio_thread;
static snd_pcm_t *pcm_handle = NULL;
static int audio_sample_rate = 48000;
static int audio_channels = 1;
static int audio_frames_per_chunk = 1024;

static void *alsa_capture_thread(void *arg) {
    (void)arg;
    int err;
    snd_pcm_hw_params_t *hw;
    snd_pcm_uframes_t frames = audio_frames_per_chunk;

    if ((err = snd_pcm_open(&pcm_handle, "default", SND_PCM_STREAM_CAPTURE, 0)) < 0) {
        warn("ALSA open error: %s", snd_strerror(err));
        audio_thread_running = 0;
        return NULL;
    }
    snd_pcm_hw_params_malloc(&hw);
    snd_pcm_hw_params_any(pcm_handle, hw);
    snd_pcm_hw_params_set_access(pcm_handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm_handle, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_rate(pcm_handle, hw, audio_sample_rate, 0);
    snd_pcm_hw_params_set_channels(pcm_handle, hw, audio_channels);
    snd_pcm_hw_params_set_period_size(pcm_handle, hw, frames, 0);
    snd_pcm_hw_params(pcm_handle, hw);
    snd_pcm_hw_params_free(hw);
    snd_pcm_prepare(pcm_handle);

    int bytes_per_frame = audio_channels * 2;
    int chunk_bytes = (int)frames * bytes_per_frame;
    uint8_t *buf = malloc(chunk_bytes);
    if (!buf) { warn("audio malloc fail"); snd_pcm_close(pcm_handle); pcm_handle = NULL; audio_thread_running = 0; return NULL; }

    audio_thread_running = 1;
    while (audio_thread_running) {
        snd_pcm_sframes_t r = snd_pcm_readi(pcm_handle, buf, frames);
        if (r == -EPIPE) {
            /* overrun: recover */
            if (!audio_thread_running || stop_requested) break;
            snd_pcm_prepare(pcm_handle);
            continue;
        }
        if (r < 0) {
            /* If we're shutting down, break quietly */
            if (!audio_thread_running || stop_requested) break;
            warn("ALSA read error: %s", snd_strerror((int)r));
            /* try to recover */
            snd_pcm_prepare(pcm_handle);
            continue;
        }
        if (r == 0) continue;
        uint32_t got_bytes = (uint32_t)r * bytes_per_frame;
        uint8_t *slot_buf = malloc(got_bytes);
        if (!slot_buf) { warn("audio slot alloc fail"); continue; }
        memcpy(slot_buf, buf, got_bytes);
        uint64_t pts = now_us();

        pthread_mutex_lock(&audio_ring_mutex);
        int next = (audio_ring_head + 1) % AUDIO_RING_SLOTS;
        if (next == audio_ring_tail) {
            audio_slot_t *old = &audio_ring[audio_ring_tail];
            if (old->data) free(old->data);
            audio_ring_tail = (audio_ring_tail + 1) % AUDIO_RING_SLOTS;
        }
        audio_ring[audio_ring_head].data = slot_buf;
        audio_ring[audio_ring_head].size = got_bytes;
        audio_ring[audio_ring_head].pts_us = pts;
        audio_ring_head = next;
        pthread_cond_signal(&audio_ring_cond);
        pthread_mutex_unlock(&audio_ring_mutex);
    }

    free(buf);
    if (pcm_handle) {
        snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
    }
    audio_thread_running = 0;
    return NULL;
}

static int start_audio_capture(void) {
    audio_ring_head = audio_ring_tail = 0;
    audio_thread_running = 0;
    if (pthread_create(&audio_thread, NULL, alsa_capture_thread, NULL) != 0) return -1;
    /* wait briefly for thread to set up */
    for (int i = 0; i < 50; ++i) {
        if (audio_thread_running) break;
        usleep(1000);
    }
    return 0;
}

static void stop_audio_capture(void) {
    /* request thread stop */
    audio_thread_running = 0;

    /* If pcm_handle exists, drop to interrupt blocking read */
    if (pcm_handle) {
        snd_pcm_drop(pcm_handle);
        /* small delay to allow thread to wake */
        usleep(1000);
    }

    /* join thread */
    pthread_join(audio_thread, NULL);

    /* ensure pcm_handle closed */
    if (pcm_handle) {
        snd_pcm_close(pcm_handle);
        pcm_handle = NULL;
    }

    /* free any queued slots (caller may also do this) */
    pthread_mutex_lock(&audio_ring_mutex);
    while (audio_ring_tail != audio_ring_head) {
        audio_slot_t *s = &audio_ring[audio_ring_tail];
        if (s->data) { free(s->data); s->data = NULL; }
        audio_ring_tail = (audio_ring_tail + 1) % AUDIO_RING_SLOTS;
    }
    pthread_mutex_unlock(&audio_ring_mutex);
}

/* Write coded frame safely (kept for compatibility but not used for container) */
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
        fprintf(stderr, "Usage: %s [-size WIDTHxHEIGHT] [-o out.h264a] [-qpN] [-kbpsN] [-fpsN] [-maxframesN] [-stats]\n", argv[0]);
        return 1;
    }

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open X display\n"); return 1; }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);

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

    /* Write custom container header */
    if (write_container_header(fout, fps, audio_sample_rate, audio_channels) < 0) {
        fprintf(stderr, "Failed to write container header\n");
        fclose(fout); free(buf_in); free(buf_save); free(rgb_buf); XCloseDisplay(dpy); return 1;
    }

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

    /* Start audio capture thread */
    if (start_audio_capture() < 0) warn("Audio capture start failed");

    long long frame_interval_ns = 1000000000LL / fps;
    long long t_start_ns = now_ns();
    uint64_t t_start_us = now_us();

    info("Starting capture %dx%d @ %d fps -> %s", g_w, g_h, fps, output_file);
    info("Encoder QP=%d GOP=%d kbps=%d speed=%d threads=%d", qp, gop, kbps, speed, threads);

    int frame = 0;
    while (frame < max_frames && !stop_requested) {
        long long now = now_ns();
        long long elapsed_ns = now - t_start_ns;
        long long target_frame = elapsed_ns / frame_interval_ns;

        if (target_frame > frame) {
            if (target_frame >= max_frames) { frame = (int)max_frames; break; }
            frame = (int)target_frame;
        }

        XImage *img = XGetImage(dpy, root, 0, 0, g_w, g_h, AllPlanes, ZPixmap);
        if (!img) { warn("XGetImage failed"); break; }

        ximage_to_rgb_fast(img, rgb_buf, g_w, g_h);

        XFixesCursorImage *cimg = XFixesGetCursorImage(dpy);
        if (cimg) {
            blend_cursor_into_rgb(rgb_buf, g_w, g_h, (int)cimg->x, (int)cimg->y, cimg);
            XFree(cimg);
        }

        rgb_to_yuv420p(rgb_buf, buf_in, g_w, g_h);

        if (psnr) memcpy(buf_save, buf_in, frame_size);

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

        /* Compute video PTS in microseconds */
        uint64_t video_pts_us = t_start_us + (uint64_t)frame * (1000000ULL / fps);

        /* Write video packet into custom container */
        if (fout) {
            if (write_packet(fout, 'V', coded_data, (uint32_t)sizeof_coded_data, video_pts_us) < 0) {
                warn("Failed to write video packet");
                XDestroyImage(img);
                break;
            }
        }

        /* Drain audio ring and write audio packets (non-blocking) */
        pthread_mutex_lock(&audio_ring_mutex);
        while (audio_ring_tail != audio_ring_head) {
            audio_slot_t slot = audio_ring[audio_ring_tail];
            audio_ring[audio_ring_tail].data = NULL;
            audio_ring_tail = (audio_ring_tail + 1) % AUDIO_RING_SLOTS;
            pthread_mutex_unlock(&audio_ring_mutex);

            if (slot.data) {
                if (write_packet(fout, 'A', slot.data, slot.size, slot.pts_us) < 0) {
                    warn("Failed to write audio packet");
                }
                free(slot.data);
            }

            pthread_mutex_lock(&audio_ring_mutex);
        }
        pthread_mutex_unlock(&audio_ring_mutex);

        XDestroyImage(img);

        frame++;

        if (stop_requested) {
            info("SIGINT received: finishing and flushing to disk");
            break;
        }
    }

    /* Stop audio capture first to prevent new audio being queued and to wake the thread */
    stop_audio_capture();

    /* Flush remaining audio packets (if any) */
    pthread_mutex_lock(&audio_ring_mutex);
    while (audio_ring_tail != audio_ring_head) {
        audio_slot_t slot = audio_ring[audio_ring_tail];
        audio_ring[audio_ring_tail].data = NULL;
        audio_ring_tail = (audio_ring_tail + 1) % AUDIO_RING_SLOTS;
        pthread_mutex_unlock(&audio_ring_mutex);

        if (slot.data) {
            if (write_packet(fout, 'A', slot.data, slot.size, slot.pts_us) < 0) {
                warn("Failed to write audio packet");
            }
            free(slot.data);
        }

        pthread_mutex_lock(&audio_ring_mutex);
    }
    pthread_mutex_unlock(&audio_ring_mutex);

    /* Final flush and sync to ensure everything is on disk */
    flush_and_sync(fout);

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
