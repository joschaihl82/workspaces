/*
  xamp_browser.c
  Winamp-like MP3 player with X11 file browser, mpg123, ALSA.
  Build: see instructions above.
  Usage: ./xamp_browser [start-directory]
*/
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <strings.h>  // strcasecmp
#include <stdlib.h>   // realpath (if not already included)
#include <mpg123.h>
#include <alsa/asoundlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <limits.h>


#define WIN_W 900
#define WIN_H 520

/* Layout */
#define BROWSER_W 260
#define BTN_W 60
#define BTN_H 28
#define PROG_H 14
#define VU_W 120
#define VU_H 80

/* Audio buffer sizes */
#define PCM_BUFFER_FRAMES 4096

/* File browser entry */
typedef struct {
    char *name;
    bool is_dir;
} Entry;

/* Shared application state */
typedef struct {
    pthread_mutex_t lock;
    bool running;
    bool playing;
    bool stop_request;
    bool eof;
    double position_seconds;
    double duration_seconds;
    float vu_level;
    char filename[1024];   // current playing file full path
    char cwd[1024];        // current browser directory
    Entry *entries;
    int entry_count;
    int selected_index;
} AppState;

/* ALSA playback handle */
typedef struct {
    snd_pcm_t *pcm;
    unsigned int rate;
    int channels;
} AlsaOut;

/* Globals */
static AppState gstate;
static AlsaOut galsa;
static int wakepipe[2] = {-1, -1};
static pthread_t dec_thread = 0;

/* Utility */
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

/* File browser helpers */
static int entry_cmp(const void *a, const void *b) {
    const Entry *ea = a, *eb = b;
    if (ea->is_dir != eb->is_dir) return eb->is_dir - ea->is_dir; // dirs first
    return strcasecmp(ea->name, eb->name);
}

static void free_entries(Entry *e, int n) {
    if (!e) return;
    for (int i = 0; i < n; ++i) free(e[i].name);
    free(e);
}

static int populate_entries(const char *dir, Entry **out_entries) {
    struct dirent **namelist;
    int n = scandir(dir, &namelist, NULL, alphasort);
    if (n < 0) {
        *out_entries = NULL;
        return 0;
    }
    Entry *arr = calloc(n + 1, sizeof(Entry)); // +1 for ".."
    int idx = 0;
    // add parent entry
    arr[idx].name = strdup("..");
    arr[idx].is_dir = true;
    idx++;
    for (int i = 0; i < n; ++i) {
        struct dirent *d = namelist[i];
        // skip . and .. (we already add ..)
        if (strcmp(d->d_name, ".") == 0) { free(d); continue; }
        if (strcmp(d->d_name, "..") == 0) { free(d); continue; }
        char path[2048];
        snprintf(path, sizeof(path), "%s/%s", dir, d->d_name);
        struct stat st;
        bool isdir = false;
        if (stat(path, &st) == 0) isdir = S_ISDIR(st.st_mode);
        arr[idx].name = strdup(d->d_name);
        arr[idx].is_dir = isdir;
        idx++;
        free(d);
    }
    free(namelist);
    // sort entries except the first ".."
    qsort(arr + 1, idx - 1, sizeof(Entry), entry_cmp);
    *out_entries = arr;
    return idx;
}

/* ALSA init and write */
static int alsa_init(AlsaOut *ao, unsigned int rate, int channels) {
    int err;
    snd_pcm_t *pcm;
    snd_pcm_hw_params_t *params;
    if ((err = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        fprintf(stderr, "ALSA open error: %s\n", snd_strerror(err));
        return -1;
    }
    snd_pcm_hw_params_malloc(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, params, channels);
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    snd_pcm_uframes_t frames = 1024;
    snd_pcm_hw_params_set_period_size_near(pcm, params, &frames, 0);
    if ((err = snd_pcm_hw_params(pcm, params)) < 0) {
        fprintf(stderr, "ALSA hw params error: %s\n", snd_strerror(err));
        snd_pcm_hw_params_free(params);
        snd_pcm_close(pcm);
        return -1;
    }
    snd_pcm_hw_params_free(params);
    snd_pcm_prepare(pcm);
    ao->pcm = pcm;
    ao->rate = rate;
    ao->channels = channels;
    return 0;
}

static int alsa_write(AlsaOut *ao, const int16_t *buf, size_t frames) {
    size_t offset = 0;
    while (offset < frames) {
        snd_pcm_sframes_t written = snd_pcm_writei(ao->pcm, buf + offset * ao->channels, frames - offset);
        if (written < 0) {
            if (written == -EPIPE) { snd_pcm_prepare(ao->pcm); continue; }
            else if (written == -ESTRPIPE) {
                while ((written = snd_pcm_resume(ao->pcm)) == -EAGAIN) sleep(1);
                if (written < 0) snd_pcm_prepare(ao->pcm);
                continue;
            } else {
                fprintf(stderr, "ALSA write error: %s\n", snd_strerror((int)written));
                return -1;
            }
        }
        offset += written;
    }
    return 0;
}

/* RMS VU calculation */
static float compute_rms_level(const int16_t *buf, size_t frames, int channels) {
    double sum = 0.0;
    size_t samples = frames * channels;
    for (size_t i = 0; i < samples; ++i) {
        double s = buf[i] / 32768.0;
        sum += s * s;
    }
    double mean = sum / (double)samples;
    double rms = sqrt(mean);
    if (rms > 1.0) rms = 1.0;
    return (float)rms;
}

/* Wake UI */
static void notify_ui(void) {
    if (wakepipe[1] < 0) return;
    ssize_t r = write(wakepipe[1], "w", 1);
    (void)r;
}

/* Decoder thread that plays current gstate.filename */
static void *decode_thread_func(void *arg) {
    (void)arg;
    AppState *st = &gstate;
    mpg123_handle *mh = NULL;
    int err;
    long rate;
    int channels, encoding;
    size_t outsize;
    unsigned char *outbuf = NULL;

    mpg123_init();
    mh = mpg123_new(NULL, &err);
    if (!mh) goto cleanup;

    while (1) {
        pthread_mutex_lock(&st->lock);
        bool running = st->running;
        bool stop_request = st->stop_request;
        bool playing = st->playing;
        char filename_local[1024];
        strncpy(filename_local, st->filename, sizeof(filename_local)-1);
        filename_local[sizeof(filename_local)-1] = '\0';
        pthread_mutex_unlock(&st->lock);

        if (!running || stop_request) break;
        if (filename_local[0] == '\0') {
            // nothing to play yet
            usleep(10000);
            continue;
        }

        if ((err = mpg123_open(mh, filename_local)) != MPG123_OK) {
            fprintf(stderr, "mpg123_open error: %s\n", mpg123_strerror(mh));
            // clear filename to avoid tight loop
            pthread_mutex_lock(&st->lock);
            st->filename[0] = '\0';
            pthread_mutex_unlock(&st->lock);
            notify_ui();
            usleep(200000);
            continue;
        }

        mpg123_getformat(mh, &rate, &channels, &encoding);
        mpg123_format_none(mh);
        mpg123_format(mh, rate, channels, MPG123_ENC_SIGNED_16);

        off_t samples = mpg123_length(mh);
        pthread_mutex_lock(&st->lock);
        if (samples > 0 && rate > 0) st->duration_seconds = (double)samples / (double)rate;
        else st->duration_seconds = 0.0;
        st->position_seconds = 0.0;
        st->eof = false;
        pthread_mutex_unlock(&st->lock);
        notify_ui();

        if (alsa_init(&galsa, (unsigned int)rate, channels) != 0) {
            fprintf(stderr, "ALSA init failed\n");
            mpg123_close(mh);
            usleep(200000);
            continue;
        }

        outsize = mpg123_outblock(mh);
        outbuf = malloc(outsize);
        if (!outbuf) break;

        while (1) {
            pthread_mutex_lock(&st->lock);
            running = st->running;
            stop_request = st->stop_request;
            playing = st->playing;
            pthread_mutex_unlock(&st->lock);

            if (!running || stop_request) break;
            if (!playing) {
                // paused: wait on wakepipe or timeout
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(wakepipe[0], &rfds);
                struct timeval tv = {0, 10000}; // 10 ms
                int sel = select(wakepipe[0] + 1, &rfds, NULL, NULL, &tv);
                if (sel > 0 && FD_ISSET(wakepipe[0], &rfds)) {
                    char buf[64];
                    while (read(wakepipe[0], buf, sizeof(buf)) > 0) {}
                }
                continue;
            }

            size_t done = 0;
            int r = mpg123_read(mh, outbuf, outsize, &done);
            if (r == MPG123_ERR) {
                fprintf(stderr, "mpg123_read error: %s\n", mpg123_strerror(mh));
                break;
            }
            if (done == 0) {
                pthread_mutex_lock(&st->lock);
                st->eof = true;
                st->playing = false;
                pthread_mutex_unlock(&st->lock);
                notify_ui();
                break;
            }

            size_t frames = done / (sizeof(int16_t) * channels);
            int16_t *pcm = (int16_t*)outbuf;
            float rms = compute_rms_level(pcm, frames, channels);
            pthread_mutex_lock(&st->lock);
            st->vu_level = st->vu_level * 0.85f + rms * 0.15f;
            st->position_seconds += (double)frames / (double)rate;
            pthread_mutex_unlock(&st->lock);

            notify_ui();

            if (alsa_write(&galsa, pcm, frames) != 0) break;

            if (r == MPG123_DONE) {
                pthread_mutex_lock(&st->lock);
                st->eof = true;
                st->playing = false;
                pthread_mutex_unlock(&st->lock);
                notify_ui();
                break;
            }
        }

        free(outbuf); outbuf = NULL;
        mpg123_close(mh);
        if (galsa.pcm) { snd_pcm_drain(galsa.pcm); snd_pcm_close(galsa.pcm); galsa.pcm = NULL; }
        // if stop requested, break outer loop to allow restart logic in main thread
        pthread_mutex_lock(&st->lock);
        if (st->stop_request) {
            st->stop_request = false;
            st->filename[0] = '\0';
            pthread_mutex_unlock(&st->lock);
            break;
        }
        pthread_mutex_unlock(&st->lock);
    }

cleanup:
    if (outbuf) free(outbuf);
    if (mh) { mpg123_close(mh); mpg123_delete(mh); }
    mpg123_exit();
    if (galsa.pcm) { snd_pcm_drain(galsa.pcm); snd_pcm_close(galsa.pcm); galsa.pcm = NULL; }
    pthread_mutex_lock(&gstate.lock);
    gstate.running = false;
    pthread_mutex_unlock(&gstate.lock);
    notify_ui();
    return NULL;
}

/* X11 draw helpers */
static void draw_button(Display *dpy, Window win, GC gc, int x, int y, const char *label) {
    XSetForeground(dpy, gc, 0xCCCCCC);
    XFillRectangle(dpy, win, gc, x, y, BTN_W, BTN_H);
    XSetForeground(dpy, gc, 0x000000);
    XDrawRectangle(dpy, win, gc, x, y, BTN_W, BTN_H);
    XDrawString(dpy, win, gc, x + 8, y + 18, label, strlen(label));
}

static void draw_progress(Display *dpy, Window win, GC gc, int x, int y, int w, int h, double pos, double dur) {
    XSetForeground(dpy, gc, 0x222222);
    XFillRectangle(dpy, win, gc, x, y, w, h);
    if (dur > 0.001) {
        double frac = pos / dur;
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        int fill = (int)(frac * w);
        XSetForeground(dpy, gc, 0x66CCFF);
        XFillRectangle(dpy, win, gc, x, y, fill, h);
    }
    XSetForeground(dpy, gc, 0x000000);
    XDrawRectangle(dpy, win, gc, x, y, w, h);
}

static void draw_vu(Display *dpy, Window win, GC gc, int x, int y, int w, int h, float level) {
    XSetForeground(dpy, gc, 0x111111);
    XFillRectangle(dpy, win, gc, x, y, w, h);
    int bars = 20;
    int bh = h / bars;
    for (int i = 0; i < bars; ++i) {
        float bar_frac = (float)(i + 1) / (float)bars;
        int bx = x + 2;
        int by = y + h - (i + 1) * bh;
        int bw = w - 4;
        if (bar_frac <= level) {
            int r = (int)(255 * fminf(1.0f, (bar_frac - 0.6f) / 0.4f));
            int g = (int)(255 * fminf(1.0f, (0.6f - bar_frac) / 0.6f + 0.0f));
            unsigned long color = (r << 16) | (g << 8);
            XSetForeground(dpy, gc, color);
            XFillRectangle(dpy, win, gc, bx, by, bw, bh - 2);
        } else {
            XSetForeground(dpy, gc, 0x333333);
            XFillRectangle(dpy, win, gc, bx, by, bw, bh - 2);
        }
    }
    XSetForeground(dpy, gc, 0x000000);
    XDrawRectangle(dpy, win, gc, x, y, w, h);
}

/* Format seconds to mm:ss */
static void format_time(double s, char *out, size_t n) {
    if (s < 0) s = 0;
    int total = (int)round(s);
    int m = total / 60;
    int sec = total % 60;
    snprintf(out, n, "%02d:%02d", m, sec);
}

/* Start decoder thread helper */
static int start_decoder_thread(void) {
    // if a thread is running, request stop and join
    if (dec_thread) {
        pthread_mutex_lock(&gstate.lock);
        gstate.stop_request = true;
        pthread_mutex_unlock(&gstate.lock);
        // wake decoder
        notify_ui();
        pthread_join(dec_thread, NULL);
        dec_thread = 0;
    }
    // reset running flag and start new thread
    pthread_mutex_lock(&gstate.lock);
    gstate.running = true;
    pthread_mutex_unlock(&gstate.lock);
    if (pthread_create(&dec_thread, NULL, decode_thread_func, NULL) != 0) {
        fprintf(stderr, "Failed to create decoder thread\n");
        return -1;
    }
    return 0;
}

/* Main */
int main(int argc, char **argv) {
    /* initial directory */
    const char *startdir = argc > 1 ? argv[1] : ".";
    pthread_mutex_init(&gstate.lock, NULL);
    gstate.running = true;
    gstate.playing = false;
    gstate.stop_request = false;
    gstate.eof = false;
    gstate.position_seconds = 0.0;
    gstate.duration_seconds = 0.0;
    gstate.vu_level = 0.0f;
    gstate.entries = NULL;
    gstate.entry_count = 0;
    gstate.selected_index = 0;
    gstate.filename[0] = '\0';
    realpath(startdir, gstate.cwd);

    /* wake pipe */
    if (pipe(wakepipe) != 0) { perror("pipe"); return 1; }
    int flags = fcntl(wakepipe[0], F_GETFL, 0);
    fcntl(wakepipe[0], F_SETFL, flags | O_NONBLOCK);

    /* populate initial entries */
    free_entries(gstate.entries, gstate.entry_count);
    gstate.entry_count = populate_entries(gstate.cwd, &gstate.entries);

    /* start decoder thread (idle until filename set) */
    start_decoder_thread();

    /* X11 setup */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open X display\n"); return 1; }
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    Window win = XCreateSimpleWindow(dpy, root, 50, 50, WIN_W, WIN_H, 1, BlackPixel(dpy, scr), WhitePixel(dpy, scr));
    XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask);
    XMapWindow(dpy, win);
    GC gc = XCreateGC(dpy, win, 0, NULL);
    XStoreName(dpy, win, "Xamp Browser");

    int xfd = ConnectionNumber(dpy);
    char drainbuf[128];
    uint64_t last_click_ms = 0;
    int last_click_idx = -1;

    bool running = true;
    while (running) {
        /* process X events */
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == Expose) { /* redraw below */ }
            else if (ev.type == KeyPress) {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                if (ks == XK_Escape) running = false;
                else if (ks == XK_space) {
                    pthread_mutex_lock(&gstate.lock);
                    gstate.playing = !gstate.playing;
                    pthread_mutex_unlock(&gstate.lock);
                    notify_ui();
                } else if (ks == XK_s) {
                    pthread_mutex_lock(&gstate.lock);
                    gstate.stop_request = true;
                    gstate.playing = false;
                    pthread_mutex_unlock(&gstate.lock);
                    notify_ui();
                }
            } else if (ev.type == ButtonPress) {
                int bx = ev.xbutton.x, by = ev.xbutton.y;
                // browser click area
                if (bx >= 10 && bx < 10 + BROWSER_W - 20) {
                    int list_x = 10, list_y = 40;
                    int item_h = 18;
                    int idx = (by - list_y) / item_h;
                    if (idx >= 0 && idx < gstate.entry_count) {
                        pthread_mutex_lock(&gstate.lock);
                        gstate.selected_index = idx;
                        pthread_mutex_unlock(&gstate.lock);
                        uint64_t t = now_ms();
                        if (last_click_idx == idx && t - last_click_ms < 400) {
                            // double click -> act
                            Entry *e = &gstate.entries[idx];
                            if (e->is_dir) {
                                // change directory
                                char newpath[2048];
                                if (strcmp(e->name, "..") == 0) {
                                    // parent
                                    char parent[1024];
                                    strncpy(parent, gstate.cwd, sizeof(parent)-1);
                                    parent[sizeof(parent)-1] = '\0';
                                    char *p = strrchr(parent, '/');
                                    if (p && p != parent) *p = '\0';
                                    else strcpy(parent, "/");
                                    realpath(parent, gstate.cwd);
                                } else {
                                    snprintf(newpath, sizeof(newpath), "%s/%s", gstate.cwd, e->name);
                                    realpath(newpath, gstate.cwd);
                                }
                                free_entries(gstate.entries, gstate.entry_count);
                                gstate.entry_count = populate_entries(gstate.cwd, &gstate.entries);
                                gstate.selected_index = 0;
                            } else {
                                // file -> play
                                char full[2048];
                                snprintf(full, sizeof(full), "%s/%s", gstate.cwd, e->name);
                                realpath(full, gstate.filename);
                                // restart decoder thread with new file
                                start_decoder_thread();
                                pthread_mutex_lock(&gstate.lock);
                                gstate.playing = true;
                                pthread_mutex_unlock(&gstate.lock);
                                notify_ui();
                            }
                        }
                        last_click_idx = idx;
                        last_click_ms = t;
                    }
                }
                // up directory button
                int up_x = 10, up_y = 10, up_w = 80, up_h = 20;
                if (bx >= up_x && bx <= up_x + up_w && by >= up_y && by <= up_y + up_h) {
                    // go up
                    char parent[1024];
                    strncpy(parent, gstate.cwd, sizeof(parent)-1);
                    parent[sizeof(parent)-1] = '\0';
                    char *p = strrchr(parent, '/');
                    if (p && p != parent) *p = '\0';
                    else strcpy(parent, "/");
                    realpath(parent, gstate.cwd);
                    free_entries(gstate.entries, gstate.entry_count);
                    gstate.entry_count = populate_entries(gstate.cwd, &gstate.entries);
                    gstate.selected_index = 0;
                }
                // play/pause buttons
                int btn_x = BROWSER_W + 20, btn_y = WIN_H - BTN_H - 20;
                if (bx >= btn_x && bx <= btn_x + BTN_W && by >= btn_y && by <= btn_y + BTN_H) {
                    pthread_mutex_lock(&gstate.lock);
                    gstate.playing = !gstate.playing;
                    pthread_mutex_unlock(&gstate.lock);
                    notify_ui();
                }
                int stop_x = btn_x + BTN_W + 8;
                if (bx >= stop_x && bx <= stop_x + BTN_W && by >= btn_y && by <= btn_y + BTN_H) {
                    pthread_mutex_lock(&gstate.lock);
                    gstate.stop_request = true;
                    gstate.playing = false;
                    pthread_mutex_unlock(&gstate.lock);
                    notify_ui();
                }
            }
        }

        /* Draw UI */
        XSetForeground(dpy, gc, 0xFFFFFF);
        XFillRectangle(dpy, win, gc, 0, 0, WIN_W, WIN_H);

        // left browser panel background
        XSetForeground(dpy, gc, 0xF0F0F0);
        XFillRectangle(dpy, win, gc, 10, 10, BROWSER_W - 20, WIN_H - 20);

        // up button
        XSetForeground(dpy, gc, 0xCCCCCC);
        XFillRectangle(dpy, win, gc, 10, 10, 80, 20);
        XSetForeground(dpy, gc, 0x000000);
        XDrawString(dpy, win, gc, 14, 25, "Up", 2);

        // current path
        XDrawString(dpy, win, gc, 10, 40, gstate.cwd, strlen(gstate.cwd) < 40 ? strlen(gstate.cwd) : 40);

        // list entries
        int list_x = 10, list_y = 60, item_h = 18;
        for (int i = 0; i < gstate.entry_count; ++i) {
            int y = list_y + i * item_h;
            if (i == gstate.selected_index) {
                XSetForeground(dpy, gc, 0x99CCFF);
                XFillRectangle(dpy, win, gc, list_x, y, BROWSER_W - 40, item_h);
            }
            XSetForeground(dpy, gc, gstate.entries[i].is_dir ? 0x0000FF : 0x000000);
            XDrawString(dpy, win, gc, list_x + 4, y + 13, gstate.entries[i].name, strlen(gstate.entries[i].name));
        }

        // right area: waveform placeholder and controls
        int right_x = BROWSER_W + 20;
        int prog_x = right_x, prog_y = 36, prog_w = WIN_W - right_x - VU_W - 40, prog_h = PROG_H;
        double pos, dur; float vu; bool playing, eof;
        pthread_mutex_lock(&gstate.lock);
        pos = gstate.position_seconds;
        dur = gstate.duration_seconds;
        vu = gstate.vu_level;
        playing = gstate.playing;
        eof = gstate.eof;
        pthread_mutex_unlock(&gstate.lock);

        draw_progress(dpy, win, gc, prog_x, prog_y, prog_w, prog_h, pos, dur);
        char tbuf[64], dbuf[64], timestr[128];
        format_time(pos, tbuf, sizeof(tbuf));
        format_time(dur, dbuf, sizeof(dbuf));
        snprintf(timestr, sizeof(timestr), "%s / %s", tbuf, dbuf);
        XDrawString(dpy, win, gc, prog_x, prog_y + prog_h + 16, timestr, strlen(timestr));

        // VU meter
        int vu_x = WIN_W - VU_W - 12, vu_y = 12;
        draw_vu(dpy, win, gc, vu_x, vu_y, VU_W, VU_H, vu);

        // buttons
        int btn_x = BROWSER_W + 20, btn_y = WIN_H - BTN_H - 20;
        draw_button(dpy, win, gc, btn_x, btn_y, playing ? "Pause" : "Play");
        draw_button(dpy, win, gc, btn_x + BTN_W + 8, btn_y, "Stop");

        // status
        char status[128];
        if (eof) snprintf(status, sizeof(status), "Status: EOF");
        else snprintf(status, sizeof(status), "Status: %s", playing ? "Playing" : "Paused");
        XDrawString(dpy, win, gc, right_x, WIN_H - BTN_H - 40, status, strlen(status));

        XFlush(dpy);

        /* Wait for X events or wake pipe or timeout */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(xfd, &rfds);
        FD_SET(wakepipe[0], &rfds);
        int maxfd = (xfd > wakepipe[0]) ? xfd : wakepipe[0];
        struct timeval tv = {0, 10000}; // 10 ms
        int sel = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (sel < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (sel > 0) {
            if (FD_ISSET(wakepipe[0], &rfds)) {
                while (read(wakepipe[0], drainbuf, sizeof(drainbuf)) > 0) {}
            }
            // X events will be processed at top of loop
        }

        pthread_mutex_lock(&gstate.lock);
        bool still_running = gstate.running;
        pthread_mutex_unlock(&gstate.lock);
        if (!still_running) running = false;
    }

    /* cleanup */
    pthread_mutex_lock(&gstate.lock);
    gstate.running = false;
    gstate.stop_request = true;
    pthread_mutex_unlock(&gstate.lock);
    notify_ui();
    if (dec_thread) pthread_join(dec_thread, NULL);

    free_entries(gstate.entries, gstate.entry_count);
    if (wakepipe[0] >= 0) close(wakepipe[0]);
    if (wakepipe[1] >= 0) close(wakepipe[1]);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
