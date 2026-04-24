#include <SDL2/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

// Fenster-Einstellungen
#define WIDTH 640
#define HEIGHT 480
#define ITERATIONS 10

typedef struct { float x, y, z; } vec3;
typedef struct { float x, y; } vec2;

// Mathematische Hilfsfunktionen
float mix(float a, float b, float t) { return a * (1.0f - t) + b * t; }
float clamp(float x, float min, float max) { return fmaxf(min, fminf(max, x)); }

// Die Wellenform: Erzeugt die typischen spitzen Kämme
float wavedx(vec2 position, vec2 direction, float freq, float time) {
    float x = (direction.x * position.x + direction.y * position.y) * freq + time;
    return expf(sinf(x) - 1.0f);
}

// Berechnet die Wellenhöhe und einen "Steilheitsfaktor" für die Gischt
void get_ocean_data(vec2 pos, float time, float *height, float *foam) {
    float amplitude = 2.4f;
    float frequency = 0.15f;
    float total_height = 0.0f;
    float weight_sum = 0.0f;
    float foam_accum = 0.0f;
    float iter = 1.0f;

    for(int i = 0; i < ITERATIONS; i++) {
        vec2 dir = { cosf(iter), sinf(iter) };

        // Schnelle Bewegung
        float phase = time * 4.5f + iter;
        float w = wavedx(pos, dir, frequency, phase);

        total_height += w * amplitude;

        // Gischt-Logik für die ersten Oktaven
        if (i < 4) {
            foam_accum += (w * w) * amplitude;
        }

        weight_sum += amplitude;
        frequency *= 1.5f;
        amplitude *= 0.50f;
        iter += 132.37f;
    }
    *height = total_height / weight_sum;
    *foam = foam_accum / 3.0f;
}

uint32_t get_pixel_color(int x, int y, float time) {
    float uvx = (2.0f * x / WIDTH - 1.0f) * (float)WIDTH / HEIGHT;
    float uvy = (2.0f * y / HEIGHT - 1.0f);

    // Strahl-Richtung: Tiefe Kamera
    vec3 ray_dir = { uvx, -uvy - 0.2f, 1.0f };
    float length = sqrtf(ray_dir.x*ray_dir.x + ray_dir.y*ray_dir.y + ray_dir.z*ray_dir.z);
    ray_dir.x /= length; ray_dir.y /= length; ray_dir.z /= length;

    if (ray_dir.y >= 0.0f) {
        // Heller Himmel
        float grad = clamp(ray_dir.y * 3.0f, 0.0f, 1.0f);
        int r = (int)mix(255.0f, 170.0f, grad);
        int g = (int)mix(255.0f, 210.0f, grad);
        int b = (int)mix(255.0f, 255.0f, grad);
        return (0xFF << 24) | (r << 16) | (g << 8) | b;
    }

    float t = -1.3f / ray_dir.y;
    vec2 world_pos = { ray_dir.x * t, ray_dir.z * t };

    float h, foam;
    get_ocean_data(world_pos, time, &h, &foam);

    // Basis-Farbe
    float color_intensity = powf(h, 3.0f);
    float r_f = color_intensity * 40.0f;
    float g_f = color_intensity * 120.0f;
    float b_f = color_intensity * 200.0f + 50.0f;

    // Gischt hinzufügen
    float foam_factor = clamp((foam - 0.75f) * 3.0f, 0.0f, 1.0f);

    // Konvertierung zu int VOR dem Bit-Shifting (FIX)
    int r = (int)clamp(mix(r_f, 245.0f, foam_factor), 0.0f, 255.0f);
    int g = (int)clamp(mix(g_f, 250.0f, foam_factor), 0.0f, 255.0f);
    int b = (int)clamp(mix(b_f, 255.0f, foam_factor), 0.0f, 255.0f);

    return (0xFFU << 24) | (r << 16) | (g << 8) | b;
}

int main(int argc, char* argv[]) {
    if (SDL_Init(SDL_INIT_VIDEO) < 0) return 1;

    SDL_Window* win = SDL_CreateWindow("Ocean Simulation - Fixed & Fast",
                        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                        WIDTH, HEIGHT, 0);
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    SDL_Texture* tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                        SDL_TEXTUREACCESS_STREAMING, WIDTH, HEIGHT);

    uint32_t* pixels = (uint32_t*)malloc(WIDTH * HEIGHT * sizeof(uint32_t));
    float time = 0.0f;
    int running = 1;

    while(running) {
        SDL_Event e;
        while(SDL_PollEvent(&e)) {
            if(e.type == SDL_QUIT) running = 0;
        }

        time += 0.015f;

        for(int y = 0; y < HEIGHT; y++) {
            for(int x = 0; x < WIDTH; x++) {
                pixels[y * WIDTH + x] = get_pixel_color(x, y, time);
            }
        }

        SDL_UpdateTexture(tex, NULL, pixels, WIDTH * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
    }

    free(pixels);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}

