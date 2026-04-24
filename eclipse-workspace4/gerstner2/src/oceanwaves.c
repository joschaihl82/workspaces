#include <SDL2/SDL.h>
#include <math.h>
#include <time.h>

#define WIDTH 800
#define HEIGHT 600
#define GRID_SIZE 60
#define NUM_WAVES 4

typedef struct {
    float amplitude;
    float phase;
    float frequency;
    float dirX, dirY;
    float steepness;
} Wave;

Wave waves[NUM_WAVES] = {
    {15.0f, 0.5f, 0.05f, 1.0f, 0.2f, 0.4f},
    {10.0f, 1.2f, 0.08f, 0.5f, 0.8f, 0.3f},
    {5.0f, 0.2f, 0.15f, -0.7f, 0.3f, 0.2f},
    {8.0f, 0.8f, 0.1f, 0.1f, 1.0f, 0.25f}
};

void calculate_gerstner(float x, float y, float time, float *ox, float *oy, float *oz) {
    *ox = x; *oy = y; *oz = 0;
    for (int i = 0; i < NUM_WAVES; i++) {
        float dot = (x * waves[i].dirX + y * waves[i].dirY) * waves[i].frequency;
        float theta = dot + time * waves[i].phase;
        float c = cosf(theta);
        float s = sinf(theta);

        float q = waves[i].steepness / (waves[i].frequency * waves[i].amplitude * NUM_WAVES);
        *ox += q * waves[i].amplitude * waves[i].dirX * c;
        *oy += q * waves[i].amplitude * waves[i].dirY * c;
        *oz += waves[i].amplitude * s;
    }
}

int main(int argc, char* argv[]) {
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window* win = SDL_CreateWindow("High-Perf Gerstner Waves", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, WIDTH, HEIGHT, 0);
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);

    int running = 1;
    float time = 0;

    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT) running = 0;

        SDL_SetRenderDrawColor(ren, 10, 20, 40, 255);
        SDL_RenderClear(ren);
        SDL_SetRenderDrawColor(ren, 50, 150, 255, 255);

        time += 0.05f;
        float points[GRID_SIZE][GRID_SIZE][2];

        // 1. Berechnung & Projektion
        for (int i = 0; i < GRID_SIZE; i++) {
            for (int j = 0; j < GRID_SIZE; j++) {
                float x = (i - GRID_SIZE / 2) * 15.0f;
                float y = (j - GRID_SIZE / 2) * 15.0f;
                float ox, oy, oz;
                calculate_gerstner(x, y, time, &ox, &oy, &oz);

                // Einfache 3D -> 2D Projektion
                float scale = 400.0f / (500.0f + oy);
                points[i][j][0] = WIDTH / 2 + ox * scale;
                points[i][j][1] = HEIGHT / 2 - (oz - 50.0f) * scale;
            }
        }

        // 2. Zeichnen des Gitters
        for (int i = 0; i < GRID_SIZE - 1; i++) {
            for (int j = 0; j < GRID_SIZE - 1; j++) {
                SDL_RenderDrawLine(ren, points[i][j][0], points[i][j][1], points[i+1][j][0], points[i+1][j][1]);
                SDL_RenderDrawLine(ren, points[i][j][0], points[i][j][1], points[i][j+1][0], points[i][j+1][1]);
            }
        }

        SDL_RenderPresent(ren);
        SDL_Delay(10);
    }

    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
