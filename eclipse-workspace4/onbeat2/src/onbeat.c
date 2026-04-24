// gcc beatviz_full.c -o beatviz `sdl2-config --cflags --libs` -lasound -lm
// Requires: libasound2-dev, libsdl2-dev

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <time.h>
#include <string.h>
#include <alsa/asoundlib.h>
#include <SDL2/SDL.h>

/* ----------------- Configurable parameters ----------------- */
#define DEVICE_NAME         "default"   // ALSA card for mixer and capture
#define MIXER_SELEM_NAME    "Capture"   // try "Capture", "Mic", "Capture Mic"
#define SAMPLE_RATE         44100
#define CHANNELS            1
#define FRAMES_PER_BUF      1024

// AGC
#define TARGET_RMS          0.08f
#define MIN_GAIN            0.2f
#define MAX_GAIN            8.0f
#define AGC_ATTACK          0.02f
#define AGC_RELEASE         0.002f

// Limiter
#define LIMITER_THRESHOLD   0.98f
#define LIMITER_SOFT_K      0.6f

// Beat detection
#define ENERGY_ALPHA        0.05f
#define VAR_ALPHA           0.05f
#define THRESHOLD_MULT      2.0f
#define MIN_BEAT_MS         200
#define STROBE_MS           120
#define STROBE_FADE_MS      200

// UI
#define WINDOW_W            1000
#define WINDOW_H            520
#define VU_W                80

/* ----------------- Utilities ----------------- */
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

/* ----------------- ALSA capture init ----------------- */
static int init_alsa_capture(snd_pcm_t **handle, const char *device) {
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *params;
    int err;
    if ((err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_CAPTURE, 0)) < 0) {
        fprintf(stderr, "Error opening PCM device %s: %s\n", device, snd_strerror(err));
        return -1;
    }
    snd_pcm_hw_params_malloc(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, params, CHANNELS);
    unsigned int rate = SAMPLE_RATE;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    snd_pcm_uframes_t frames = FRAMES_PER_BUF;
    snd_pcm_hw_params_set_period_size_near(pcm, params, &frames, 0);
    if ((err = snd_pcm_hw_params(pcm, params)) < 0) {
        fprintf(stderr, "Error setting HW params: %s\n", snd_strerror(err));
        snd_pcm_hw_params_free(params);
        snd_pcm_close(pcm);
        return -1;
    }
    snd_pcm_hw_params_free(params);
    snd_pcm_prepare(pcm);
    *handle = pcm;
    return 0;
}

/* ----------------- ALSA mixer: set capture volume percent ----------------- */
static int set_capture_volume_percent(const char *card, const char *selem_name, long vol_percent) {
    int err;
    snd_mixer_t *handle = NULL;
    snd_mixer_selem_id_t *sid = NULL;
    const char *card_name = card ? card : "default";

    if ((err = snd_mixer_open(&handle, 0)) < 0) {
        fprintf(stderr, "snd_mixer_open error: %s\n", snd_strerror(err));
        return -1;
    }
    if ((err = snd_mixer_attach(handle, card_name)) < 0) {
        fprintf(stderr, "snd_mixer_attach(%s) error: %s\n", card_name, snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }
    if ((err = snd_mixer_selem_register(handle, NULL, NULL)) < 0) {
        fprintf(stderr, "snd_mixer_selem_register error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }
    if ((err = snd_mixer_load(handle)) < 0) {
        fprintf(stderr, "snd_mixer_load error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    snd_mixer_selem_id_malloc(&sid);
    if (!sid) { snd_mixer_close(handle); return -1; }
    snd_mixer_selem_id_set_index(sid, 0);
    snd_mixer_selem_id_set_name(sid, selem_name);

    snd_mixer_elem_t *elem = snd_mixer_find_selem(handle, sid);
    if (!elem) {
        snd_mixer_selem_id_free(sid);
        snd_mixer_close(handle);
        return -2;
    }
    if (!snd_mixer_selem_has_capture_volume(elem)) {
        snd_mixer_selem_id_free(sid);
        snd_mixer_close(handle);
        return -3;
    }

    long minv = 0, maxv = 0;
    snd_mixer_selem_get_capture_volume_range(elem, &minv, &maxv);
    if (vol_percent < 0) vol_percent = 0;
    if (vol_percent > 100) vol_percent = 100;
    long setv = minv + (vol_percent * (maxv - minv)) / 100;
    if ((err = snd_mixer_selem_set_capture_volume_all(elem, setv)) < 0) {
        snd_mixer_selem_id_free(sid);
        snd_mixer_close(handle);
        return -4;
    }

    snd_mixer_selem_id_free(sid);
    snd_mixer_close(handle);
    return 0;
}

/* ----------------- Signal analysis helpers ----------------- */
static void compute_rms_peak(const int16_t *in, int frames, float *out_rms, float *out_peak) {
    double sum_sq = 0.0;
    float peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        float s = in[i] / 32768.0f;
        sum_sq += s * s;
        if (fabsf(s) > peak) peak = fabsf(s);
    }
    *out_rms = (float)sqrt(sum_sq / (double)frames);
    *out_peak = peak;
}

/* naive low-frequency energy via small DFT on windowed buffer */
static void make_hann(float *w, int n) {
    for (int i = 0; i < n; ++i) w[i] = 0.5f * (1.0f - cosf(2.0f * M_PI * i / (n - 1)));
}
static float low_band_energy(const int16_t *in, int frames) {
    int K = 8;
    static float *hann = NULL;
    static int hann_n = 0;
    if (!hann || hann_n != frames) {
        free(hann);
        hann = malloc(sizeof(float) * frames);
        make_hann(hann, frames);
        hann_n = frames;
    }
    float energy = 0.0f;
    for (int k = 0; k < K; ++k) {
        double re = 0.0, im = 0.0;
        for (int n = 0; n < frames; ++n) {
            float s = (in[n] / 32768.0f) * hann[n];
            double angle = 2.0 * M_PI * k * n / (double)frames;
            re += s * cos(angle);
            im -= s * sin(angle);
        }
        energy += (float)(re*re + im*im);
    }
    return energy / ((float)frames * (float)frames);
}

/* ----------------- AGC and limiter ----------------- */
static float agc_update(float current_gain, float measured_rms) {
    const float eps = 1e-6f;
    float desired_gain = TARGET_RMS / (measured_rms + eps);
    if (desired_gain < MIN_GAIN) desired_gain = MIN_GAIN;
    if (desired_gain > MAX_GAIN) desired_gain = MAX_GAIN;
    if (desired_gain > current_gain) {
        current_gain = current_gain * (1.0f - AGC_ATTACK) + desired_gain * AGC_ATTACK;
    } else {
        current_gain = current_gain * (1.0f - AGC_RELEASE) + desired_gain * AGC_RELEASE;
    }
    return current_gain;
}
static float apply_limiter(float *buf, int frames, float threshold) {
    float peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        float a = fabsf(buf[i]);
        if (a > peak) peak = a;
    }
    if (peak <= threshold) return peak;
    float reduction = threshold / (peak + 1e-12f);
    float final_scale = powf(reduction, LIMITER_SOFT_K);
    for (int i = 0; i < frames; ++i) buf[i] *= final_scale;
    float new_peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        float a = fabsf(buf[i]);
        if (a > new_peak) new_peak = a;
    }
    return new_peak;
}

/* ----------------- Beat detection and history ----------------- */
typedef struct {
    float energy_avg;
    float energy_var;
    uint64_t last_beat_ms;
    float sensitivity;
} BeatState;
static void beat_state_init(BeatState *s) {
    s->energy_avg = 0.0f;
    s->energy_var = 0.0f;
    s->last_beat_ms = 0;
    s->sensitivity = THRESHOLD_MULT;
}
static bool detect_beat(BeatState *s, float energy, uint64_t t) {
    if (s->energy_avg == 0.0f) {
        s->energy_avg = energy;
        s->energy_var = 0.0f;
        return false;
    }
    float diff = energy - s->energy_avg;
    s->energy_avg = (1.0f - ENERGY_ALPHA) * s->energy_avg + ENERGY_ALPHA * energy;
    s->energy_var = (1.0f - VAR_ALPHA) * s->energy_var + VAR_ALPHA * (diff * diff);
    float threshold = s->sensitivity * (s->energy_avg + 0.5f * sqrtf(s->energy_var + 1e-12f));
    bool candidate = (energy > threshold);
    if (candidate && (t - s->last_beat_ms) > MIN_BEAT_MS) {
        s->last_beat_ms = t;
        return true;
    }
    return false;
}
#define MAX_BEATS 128
typedef struct { uint64_t times[MAX_BEATS]; int head; int count; } BeatHistory;
static void beat_history_push(BeatHistory *h, uint64_t t) {
    h->times[h->head] = t;
    h->head = (h->head + 1) % MAX_BEATS;
    if (h->count < MAX_BEATS) h->count++;
}
static float beat_history_bpm(const BeatHistory *h) {
    if (h->count < 2) return 0.0f;
    int n = h->count;
    int idx = (h->head - 1 + MAX_BEATS) % MAX_BEATS;
    uint64_t newest = h->times[idx];
    int oldest_idx = (h->head - h->count + MAX_BEATS) % MAX_BEATS;
    uint64_t oldest = h->times[oldest_idx];
    double avg_interval_ms = (double)(newest - oldest) / (double)(n - 1);
    if (avg_interval_ms <= 0.0) return 0.0f;
    return (float)(60000.0 / avg_interval_ms);
}

/* ----------------- Main ----------------- */
int main(void) {
    // ALSA capture
    snd_pcm_t *capture_handle = NULL;
    if (init_alsa_capture(&capture_handle, DEVICE_NAME) != 0) {
        fprintf(stderr, "Failed to open capture device\n");
        return 1;
    }

    // SDL init
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init error: %s\n", SDL_GetError());
        snd_pcm_close(capture_handle);
        return 1;
    }
    SDL_Window *win = SDL_CreateWindow("BeatViz Full",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       WINDOW_W, WINDOW_H, SDL_WINDOW_SHOWN);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);

    int16_t *inbuf = malloc(sizeof(int16_t) * FRAMES_PER_BUF * CHANNELS);
    float *floatbuf = malloc(sizeof(float) * FRAMES_PER_BUF * CHANNELS);
    if (!inbuf || !floatbuf) { fprintf(stderr, "OOM\n"); return 1; }

    // state
    BeatState beat; beat_state_init(&beat);
    BeatHistory history = { .head = 0, .count = 0 };
    float current_gain = 1.0f;
    uint64_t strobe_start_ms = 0, strobe_end_ms = 0;
    int hw_vol_percent = 60;
    // try to set hardware capture volume initially
    int setv = set_capture_volume_percent(DEVICE_NAME, MIXER_SELEM_NAME, hw_vol_percent);
    if (setv != 0) {
        // ignore error, continue with software AGC
    }

    bool running = true;
    while (running) {
        // events
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            if (e.type == SDL_KEYDOWN) {
                if (e.key.keysym.sym == SDLK_ESCAPE) running = false;
                if (e.key.keysym.sym == SDLK_UP) beat.sensitivity *= 0.9f;
                if (e.key.keysym.sym == SDLK_DOWN) beat.sensitivity *= 1.1f;
                if (e.key.keysym.sym == SDLK_RIGHT) { hw_vol_percent += 5; if (hw_vol_percent>100) hw_vol_percent=100; set_capture_volume_percent(DEVICE_NAME, MIXER_SELEM_NAME, hw_vol_percent); }
                if (e.key.keysym.sym == SDLK_LEFT)  { hw_vol_percent -= 5; if (hw_vol_percent<0) hw_vol_percent=0; set_capture_volume_percent(DEVICE_NAME, MIXER_SELEM_NAME, hw_vol_percent); }
            }
        }

        // read audio
        snd_pcm_sframes_t n = snd_pcm_readi(capture_handle, inbuf, FRAMES_PER_BUF);
        if (n < 0) { snd_pcm_prepare(capture_handle); continue; }

        // measure raw
        float raw_rms = 0.0f, raw_peak = 0.0f;
        compute_rms_peak(inbuf, (int)n, &raw_rms, &raw_peak);

        // AGC update
        current_gain = agc_update(current_gain, raw_rms);

        // convert to float and apply gain
        for (int i = 0; i < n; ++i) floatbuf[i] = (inbuf[i] / 32768.0f) * current_gain;

        // limiter
        float post_peak = apply_limiter(floatbuf, (int)n, LIMITER_THRESHOLD);

        // post RMS
        double sum_sq = 0.0;
        for (int i = 0; i < n; ++i) sum_sq += (double)floatbuf[i] * (double)floatbuf[i];
        float post_rms = (float)sqrt(sum_sq / (double)n);

        // low band energy for beat detection
        float low_energy = low_band_energy(inbuf, (int)n); // use raw input for band energy
        uint64_t t = now_ms();
        bool is_beat = detect_beat(&beat, low_energy, t);
        if (is_beat) {
            beat_history_push(&history, t);
            strobe_start_ms = t;
            strobe_end_ms = t + STROBE_MS + STROBE_FADE_MS;
        }

        // render
        SDL_SetRenderDrawColor(ren, 10, 10, 18, 255);
        SDL_RenderClear(ren);
        int w, h; SDL_GetRendererOutputSize(ren, &w, &h);

        // strobe overlay
        uint64_t now = now_ms();
        if (now < strobe_end_ms) {
            float alpha = 0.0f;
            if (now < strobe_start_ms + STROBE_MS) alpha = 1.0f;
            else {
                float fade_t = (float)(now - (strobe_start_ms + STROBE_MS)) / (float)STROBE_FADE_MS;
                if (fade_t > 1.0f) fade_t = 1.0f;
                alpha = 1.0f - fade_t;
            }
            Uint8 a = (Uint8)(alpha * 220.0f);
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(ren, 255, 255, 255, a);
            SDL_Rect full = {0,0,w,h};
            SDL_RenderFillRect(ren, &full);
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        }

        // waveform area
        int left_w = w - VU_W - 30;
        int wave_x = 10, wave_y = 10, wave_w = left_w, wave_h = 260;
        SDL_Rect wave_rect = { wave_x, wave_y, wave_w, wave_h };
        SDL_SetRenderDrawColor(ren, 30, 30, 40, 255);
        SDL_RenderFillRect(ren, &wave_rect);
        int samples_to_draw = wave_w;
        for (int i = 0; i < samples_to_draw - 1; ++i) {
            int idx1 = (int)((double)i / samples_to_draw * n);
            int idx2 = (int)((double)(i+1) / samples_to_draw * n);
            float s1 = floatbuf[idx1];
            float s2 = floatbuf[idx2];
            int y1 = wave_y + wave_h/2 - (int)(s1 * (wave_h/2 - 4));
            int y2 = wave_y + wave_h/2 - (int)(s2 * (wave_h/2 - 4));
            SDL_SetRenderDrawColor(ren, 120, 200, 255, 255);
            SDL_RenderDrawLine(ren, wave_x + i, y1, wave_x + i + 1, y2);
        }

        // low-energy bar
        int spec_x = wave_x, spec_y = wave_y + wave_h + 10, spec_w = wave_w, spec_h = 120;
        SDL_Rect spec_rect = { spec_x, spec_y, spec_w, spec_h };
        SDL_SetRenderDrawColor(ren, 20, 20, 30, 255);
        SDL_RenderFillRect(ren, &spec_rect);
        float spec_val = fminf(low_energy * 2000.0f, 1.0f);
        int bar_h = (int)(spec_val * spec_h);
        SDL_Rect bar = { spec_x + 10, spec_y + spec_h - bar_h, spec_w - 20, bar_h };
        SDL_SetRenderDrawColor(ren, 255, 120, 80, 255);
        SDL_RenderFillRect(ren, &bar);

        // VU meter
        int vu_x = w - VU_W - 10, vu_y = 10, vu_h = wave_h + spec_h + 10;
        SDL_Rect vu_bg = { vu_x, vu_y, VU_W, vu_h };
        SDL_SetRenderDrawColor(ren, 18, 18, 24, 255);
        SDL_RenderFillRect(ren, &vu_bg);
        static float peak = 0.0f; static uint64_t peak_time = 0;
        float level = fminf(post_rms * 6.0f, 1.0f);
        if (level > peak) { peak = level; peak_time = now; } else { if (now - peak_time > 300) peak *= 0.98f; }
        int level_h = (int)(level * (vu_h - 10));
        SDL_Rect level_rect = { vu_x + 5, vu_y + (vu_h - 5) - level_h, VU_W - 10, level_h };
        SDL_SetRenderDrawColor(ren, (Uint8)(level*255), (Uint8)((1.0f-level)*200), 60, 255);
        SDL_RenderFillRect(ren, &level_rect);
        int peak_y = vu_y + (vu_h - 5) - (int)(peak * (vu_h - 10));
        SDL_SetRenderDrawColor(ren, 255, 255, 255, 200);
        SDL_RenderDrawLine(ren, vu_x + 3, peak_y, vu_x + VU_W - 3, peak_y);

        // BPM bar
        float bpm = beat_history_bpm(&history);
        int bpm_box_w = VU_W + 20;
        SDL_Rect bpm_box = { vu_x - 10, spec_y + spec_h + 10, bpm_box_w, 28 };
        SDL_SetRenderDrawColor(ren, 255, 255, 255, 200);
        SDL_RenderDrawRect(ren, &bpm_box);
        float bpm_norm = 0.0f;
        if (bpm > 0.1f) bpm_norm = fminf(fmaxf((bpm - 60.0f) / 120.0f, 0.0f), 1.0f);
        SDL_Rect bpm_fill = { bpm_box.x + 2, bpm_box.y + 2, (int)((bpm_box.w - 4) * bpm_norm), bpm_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 120, 255, 140, 200);
        SDL_RenderFillRect(ren, &bpm_fill);

        // Gain and hardware volume indicators
        SDL_Rect gain_box = { vu_x - 10, bpm_box.y + bpm_box.h + 8, bpm_box_w, 18 };
        SDL_RenderDrawRect(ren, &gain_box);
        float gnorm = (current_gain - MIN_GAIN) / (MAX_GAIN - MIN_GAIN);
        if (gnorm < 0.0f) gnorm = 0.0f; if (gnorm > 1.0f) gnorm = 1.0f;
        SDL_Rect gain_fill = { gain_box.x + 2, gain_box.y + 2, (int)((gain_box.w - 4) * gnorm), gain_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 120, 200, 255, 200);
        SDL_RenderFillRect(ren, &gain_fill);

        SDL_Rect hw_box = { vu_x - 10, gain_box.y + gain_box.h + 6, bpm_box_w, 18 };
        SDL_RenderDrawRect(ren, &hw_box);
        float hwnorm = hw_vol_percent / 100.0f;
        SDL_Rect hw_fill = { hw_box.x + 2, hw_box.y + 2, (int)((hw_box.w - 4) * hwnorm), hw_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 200, 200, 120, 200);
        SDL_RenderFillRect(ren, &hw_fill);

        // Sensitivity indicator
        SDL_Rect sens_box = { vu_x - 10, hw_box.y + hw_box.h + 6, bpm_box_w, 18 };
        SDL_RenderDrawRect(ren, &sens_box);
        float s_norm = 1.0f / beat.sensitivity;
        if (s_norm > 1.0f) s_norm = 1.0f; if (s_norm < 0.0f) s_norm = 0.0f;
        SDL_Rect sens_fill = { sens_box.x + 2, sens_box.y + 2, (int)((sens_box.w - 4) * s_norm), sens_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 200, 200, 255, 200);
        SDL_RenderFillRect(ren, &sens_fill);

        // small textual hints drawn as lines (no font)
        SDL_SetRenderDrawColor(ren, 220, 220, 220, 200);
        SDL_RenderDrawLine(ren, wave_x, wave_y - 2, wave_x + 120, wave_y - 2);
        SDL_RenderDrawLine(ren, spec_x, spec_y - 2, spec_x + 120, spec_y - 2);

        // beat pulse visual
        if (is_beat) {
            int cx = wave_x + 60, cy = wave_y + wave_h/2, maxr = 64;
            for (int r = 0; r < maxr; r += 6) {
                Uint8 alpha = (Uint8)(200 * (1.0f - (float)r / (float)maxr));
                SDL_SetRenderDrawColor(ren, 255, 200, 120, alpha);
                for (int a = 0; a < 360; a += 6) {
                    float rad = a * M_PI / 180.0f;
                    int x = cx + (int)((r) * cosf(rad));
                    int y = cy + (int)((r) * sinf(rad));
                    SDL_RenderDrawPoint(ren, x, y);
                }
            }
        }

        SDL_RenderPresent(ren);
        SDL_Delay(5);
    }

    free(inbuf); free(floatbuf);
    SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
    snd_pcm_close(capture_handle);
    return 0;
}
