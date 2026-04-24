// gcc beatviz_improved.c -o beatviz `sdl2-config --cflags --libs` -lasound -lm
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

#define SAMPLE_RATE         44100
#define CHANNELS            1
#define FRAMES_PER_BUF      1024
#define DEVICE_NAME         "default"   // change to "hw:0,0" if needed

// Beat detection tuning
#define ENERGY_ALPHA        0.05f       // smoothing for long-term energy
#define VAR_ALPHA           0.05f       // smoothing for variance
#define THRESHOLD_MULT      2.0f        // energy > mult * avg triggers candidate
#define MIN_BEAT_MS         200         // minimum ms between beats (cooldown)
#define STROBE_MS           120         // strobe full brightness duration
#define STROBE_FADE_MS      200         // additional fade time after strobe

// UI
#define WINDOW_W            900
#define WINDOW_H            480
#define WAVE_H              200
#define SPECTRUM_H          120
#define VU_W                60

// Utility: monotonic ms
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

// ALSA init
static int init_alsa_capture(snd_pcm_t **handle) {
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *params;
    int err;

    if ((err = snd_pcm_open(&pcm, DEVICE_NAME, SND_PCM_STREAM_CAPTURE, 0)) < 0) {
        fprintf(stderr, "Error opening PCM device %s: %s\n", DEVICE_NAME, snd_strerror(err));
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

// Hann window generator
static void make_hann(float *w, int n) {
    for (int i = 0; i < n; ++i) {
        w[i] = 0.5f * (1.0f - cosf(2.0f * M_PI * i / (n - 1)));
    }
}

// Compute RMS and low-frequency band energy using small DFT for first K bins
static void compute_features(const int16_t *in, int frames, float *out_rms, float *out_low_energy) {
    float sum_sq = 0.0f;
    for (int i = 0; i < frames; ++i) {
        float s = in[i] / 32768.0f;
        sum_sq += s * s;
    }
    float rms = sqrtf(sum_sq / (float)frames);
    *out_rms = rms;

    // Low-frequency energy: compute DFT for first few bins (naive DFT)
    // We only need a few low bins to detect kick/bass energy.
    int K = 8; // number of low bins
    float energy = 0.0f;
    // Apply Hann window to reduce leakage
    static float *hann = NULL;
    static int hann_n = 0;
    if (!hann || hann_n != frames) {
        free(hann);
        hann = malloc(sizeof(float) * frames);
        make_hann(hann, frames);
        hann_n = frames;
    }

    for (int k = 0; k < K; ++k) {
        float re = 0.0f, im = 0.0f;
        for (int n = 0; n < frames; ++n) {
            float s = (in[n] / 32768.0f) * hann[n];
            float angle = 2.0f * M_PI * k * n / (float)frames;
            re += s * cosf(angle);
            im -= s * sinf(angle);
        }
        float mag = re*re + im*im;
        energy += mag;
    }
    // normalize by frames^2 to keep scale consistent
    *out_low_energy = energy / ((float)frames * (float)frames);
}

// Beat detector state
typedef struct {
    float energy_avg;
    float energy_var;
    uint64_t last_beat_ms;
    float sensitivity; // multiplier tweakable at runtime
} BeatState;

static void beat_state_init(BeatState *s) {
    s->energy_avg = 0.0f;
    s->energy_var = 0.0f;
    s->last_beat_ms = 0;
    s->sensitivity = THRESHOLD_MULT;
}

// Returns true if beat detected
static bool detect_beat(BeatState *s, float low_energy, uint64_t t) {
    if (s->energy_avg == 0.0f) {
        s->energy_avg = low_energy;
        s->energy_var = 0.0f;
        return false;
    }
    // update running average and variance (exponential)
    float diff = low_energy - s->energy_avg;
    s->energy_avg = (1.0f - ENERGY_ALPHA) * s->energy_avg + ENERGY_ALPHA * low_energy;
    s->energy_var = (1.0f - VAR_ALPHA) * s->energy_var + VAR_ALPHA * (diff * diff);

    float threshold = s->sensitivity * (s->energy_avg + 0.5f * sqrtf(s->energy_var + 1e-12f));
    bool candidate = (low_energy > threshold);

    if (candidate && (t - s->last_beat_ms) > MIN_BEAT_MS) {
        s->last_beat_ms = t;
        return true;
    }
    return false;
}

// Circular buffer for BPM estimation
#define MAX_BEATS 128
typedef struct {
    uint64_t times[MAX_BEATS];
    int head;
    int count;
} BeatHistory;

static void beat_history_push(BeatHistory *h, uint64_t t) {
    h->times[h->head] = t;
    h->head = (h->head + 1) % MAX_BEATS;
    if (h->count < MAX_BEATS) h->count++;
}

static float beat_history_bpm(const BeatHistory *h) {
    if (h->count < 2) return 0.0f;
    // compute average interval over last N intervals
    int n = h->count;
    int idx = (h->head - 1 + MAX_BEATS) % MAX_BEATS;
    uint64_t newest = h->times[idx];
    int oldest_idx = (h->head - h->count + MAX_BEATS) % MAX_BEATS;
    uint64_t oldest = h->times[oldest_idx];
    double avg_interval_ms = (double)(newest - oldest) / (double)(n - 1);
    if (avg_interval_ms <= 0.0) return 0.0f;
    double bpm = 60000.0 / avg_interval_ms;
    return (float)bpm;
}

int main(void) {
    // Init ALSA
    snd_pcm_t *capture_handle = NULL;
    if (init_alsa_capture(&capture_handle) != 0) {
        return 1;
    }

    // Init SDL
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init error: %s\n", SDL_GetError());
        snd_pcm_close(capture_handle);
        return 1;
    }

    SDL_Window *win = SDL_CreateWindow("BeatViz Improved",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       WINDOW_W, WINDOW_H, SDL_WINDOW_SHOWN);
    if (!win) {
        fprintf(stderr, "SDL_CreateWindow error: %s\n", SDL_GetError());
        SDL_Quit();
        snd_pcm_close(capture_handle);
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    if (!ren) {
        fprintf(stderr, "SDL_CreateRenderer error: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        snd_pcm_close(capture_handle);
        return 1;
    }

    int16_t *buffer = malloc(sizeof(int16_t) * FRAMES_PER_BUF * CHANNELS);
    if (!buffer) {
        fprintf(stderr, "Out of memory\n");
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        snd_pcm_close(capture_handle);
        return 1;
    }

    BeatState beat;
    beat_state_init(&beat);
    BeatHistory history = { .head = 0, .count = 0 };

    uint64_t strobe_end_ms = 0;
    uint64_t strobe_start_ms = 0;

    bool running = true;
    while (running) {
        // SDL events
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            if (e.type == SDL_KEYDOWN) {
                if (e.key.keysym.sym == SDLK_ESCAPE) running = false;
                if (e.key.keysym.sym == SDLK_UP) beat.sensitivity *= 0.9f;
                if (e.key.keysym.sym == SDLK_DOWN) beat.sensitivity *= 1.1f;
            }
        }

        // Read audio
        snd_pcm_sframes_t n = snd_pcm_readi(capture_handle, buffer, FRAMES_PER_BUF);
        if (n < 0) {
            // recover from overrun
            snd_pcm_prepare(capture_handle);
            continue;
        }

        float rms = 0.0f, low_energy = 0.0f;
        compute_features(buffer, (int)n, &rms, &low_energy);

        uint64_t t = now_ms();
        bool is_beat = detect_beat(&beat, low_energy, t);
        if (is_beat) {
            beat_history_push(&history, t);
            strobe_start_ms = t;
            strobe_end_ms = t + STROBE_MS + STROBE_FADE_MS;
        }

        // Render UI
        SDL_SetRenderDrawColor(ren, 12, 12, 20, 255);
        SDL_RenderClear(ren);

        int w, h;
        SDL_GetRendererOutputSize(ren, &w, &h);

        // Strobe overlay (fade)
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
            SDL_Rect full = {0, 0, w, h};
            SDL_RenderFillRect(ren, &full);
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        }

        // Waveform (top)
        int wave_x = 10;
        int wave_y = 10;
        int wave_w = w - VU_W - 30;
        int wave_h = WAVE_H;
        SDL_Rect wave_rect = { wave_x, wave_y, wave_w, wave_h };
        SDL_SetRenderDrawColor(ren, 30, 30, 40, 255);
        SDL_RenderFillRect(ren, &wave_rect);

        // draw waveform samples (downsample to fit)
        int samples_to_draw = wave_w;
        for (int i = 0; i < samples_to_draw - 1; ++i) {
            int idx1 = (int)((double)i / samples_to_draw * n);
            int idx2 = (int)((double)(i+1) / samples_to_draw * n);
            float s1 = buffer[idx1] / 32768.0f;
            float s2 = buffer[idx2] / 32768.0f;
            int y1 = wave_y + wave_h/2 - (int)(s1 * (wave_h/2 - 4));
            int y2 = wave_y + wave_h/2 - (int)(s2 * (wave_h/2 - 4));
            SDL_SetRenderDrawColor(ren, 120, 200, 255, 255);
            SDL_RenderDrawLine(ren, wave_x + i, y1, wave_x + i + 1, y2);
        }

        // Spectrum low-energy bar (middle)
        int spec_x = 10;
        int spec_y = wave_y + wave_h + 10;
        int spec_w = wave_w;
        int spec_h = SPECTRUM_H;
        SDL_Rect spec_rect = { spec_x, spec_y, spec_w, spec_h };
        SDL_SetRenderDrawColor(ren, 20, 20, 30, 255);
        SDL_RenderFillRect(ren, &spec_rect);

        // draw low_energy as a bar
        float spec_val = fminf(low_energy * 2000.0f, 1.0f);
        int bar_h = (int)(spec_val * spec_h);
        SDL_Rect bar = { spec_x + 10, spec_y + spec_h - bar_h, spec_w - 20, bar_h };
        SDL_SetRenderDrawColor(ren, 255, 120, 80, 255);
        SDL_RenderFillRect(ren, &bar);

        // VU meter (right)
        int vu_x = w - VU_W - 10;
        int vu_y = 10;
        int vu_h = wave_h + spec_h + 10;
        SDL_Rect vu_bg = { vu_x, vu_y, VU_W, vu_h };
        SDL_SetRenderDrawColor(ren, 18, 18, 24, 255);
        SDL_RenderFillRect(ren, &vu_bg);

        // level mapping with peak hold
        static float peak = 0.0f;
        static uint64_t peak_time = 0;
        float level = fminf(rms * 6.0f, 1.0f);
        if (level > peak) {
            peak = level;
            peak_time = now;
        } else {
            if (now - peak_time > 300) peak *= 0.98f;
        }
        int level_h = (int)(level * (vu_h - 10));
        SDL_Rect level_rect = { vu_x + 5, vu_y + (vu_h - 5) - level_h, VU_W - 10, level_h };
        SDL_SetRenderDrawColor(ren, (Uint8)(level*255), (Uint8)((1.0f-level)*200), 60, 255);
        SDL_RenderFillRect(ren, &level_rect);

        // peak indicator
        int peak_y = vu_y + (vu_h - 5) - (int)(peak * (vu_h - 10));
        SDL_SetRenderDrawColor(ren, 255, 255, 255, 200);
        SDL_RenderDrawLine(ren, vu_x + 3, peak_y, vu_x + VU_W - 3, peak_y);

        // Beat indicator and BPM text
        float bpm = beat_history_bpm(&history);
        char bpm_text[64];
        if (bpm > 0.1f) snprintf(bpm_text, sizeof(bpm_text), "BPM: %.1f", bpm);
        else snprintf(bpm_text, sizeof(bpm_text), "BPM: --");

        // Draw small text-like rectangles for BPM (no font dependency)
        SDL_SetRenderDrawColor(ren, 255, 255, 255, 200);
        SDL_Rect bpm_box = { vu_x - 10, spec_y + spec_h + 10, VU_W + 20, 28 };
        SDL_RenderDrawRect(ren, &bpm_box);
        // simple numeric representation: draw bars for digits (hacky)
        // Instead, draw BPM as bars: map bpm 60..180 to width
        float bpm_norm = 0.0f;
        if (bpm > 0.1f) bpm_norm = fminf(fmaxf((bpm - 60.0f) / 120.0f, 0.0f), 1.0f);
        SDL_Rect bpm_fill = { bpm_box.x + 2, bpm_box.y + 2, (int)((bpm_box.w - 4) * bpm_norm), bpm_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 120, 255, 140, 200);
        SDL_RenderFillRect(ren, &bpm_fill);

        // Draw sensitivity indicator
        char sens_text[64];
        snprintf(sens_text, sizeof(sens_text), "Sens: %.2f", beat.sensitivity);
        // draw as small bar
        SDL_Rect sens_box = { vu_x - 10, bpm_box.y + bpm_box.h + 8, VU_W + 20, 18 };
        SDL_RenderDrawRect(ren, &sens_box);
        float s_norm = 1.0f / beat.sensitivity;
        if (s_norm > 1.0f) s_norm = 1.0f;
        if (s_norm < 0.0f) s_norm = 0.0f;
        SDL_Rect sens_fill = { sens_box.x + 2, sens_box.y + 2, (int)((sens_box.w - 4) * s_norm), sens_box.h - 4 };
        SDL_SetRenderDrawColor(ren, 200, 200, 255, 200);
        SDL_RenderFillRect(ren, &sens_fill);

        // If beat, draw a pulsing circle
        if (is_beat) {
            int cx = wave_x + 40;
            int cy = wave_y + wave_h / 2;
            int maxr = 60;
            for (int r = 0; r < maxr; r += 6) {
                Uint8 alpha = (Uint8)(200 * (1.0f - (float)r / (float)maxr));
                SDL_SetRenderDrawColor(ren, 255, 200, 120, alpha);
                // draw circle outline (approx)
                for (int a = 0; a < 360; a += 6) {
                    float rad = a * M_PI / 180.0f;
                    int x = cx + (int)((r) * cosf(rad));
                    int y = cy + (int)((r) * sinf(rad));
                    SDL_RenderDrawPoint(ren, x, y);
                }
            }
        }

        SDL_RenderPresent(ren);

        // small sleep to yield CPU
        SDL_Delay(5);
    }

    free(buffer);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    snd_pcm_close(capture_handle);
    return 0;
}
