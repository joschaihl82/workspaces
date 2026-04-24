// Compile: gcc ocean.c -lSDL2 -lm -O2 -o ocean
#include <SDL2/SDL.h>
#include <math.h>
#include <stdlib.h>
#include <time.h>
#define W 800
#define H 600
#define NUM_GERST 5

typedef struct { float dirx, diry, lambda, amp, speed, choppy; } Gerst;
Gerst G[NUM_GERST];

float randf(){ return (float)rand()/RAND_MAX; }
float fade(float t){ return t*t*t*(t*(t*6-15)+10); }
float lerp(float a,float b,float t){ return a + t*(b-a); }

// Simple value noise (cheap Perlin-like)
float noise2(float x,float y){
  int xi=(int)floor(x), yi=(int)floor(y);
  float xf=x-xi, yf=y-yi;
  float v00 = (rand() & 0xffff) / (float)0xffff;
  float v10 = (rand() & 0xffff) / (float)0xffff;
  float v01 = (rand() & 0xffff) / (float)0xffff;
  float v11 = (rand() & 0xffff) / (float)0xffff;
  float u = fade(xf), v = fade(yf);
  return lerp(lerp(v00,v10,u), lerp(v01,v11,u), v);
}

float perlin(float x,float y){
  float sum=0, amp=1, freq=1;
  for(int i=0;i<4;i++){
    sum += noise2(x*freq,y*freq)*amp;
    amp *= 0.5; freq *= 2.0;
  }
  return sum;
}

int main(){
  srand(time(NULL));
  SDL_Init(SDL_INIT_VIDEO);
  SDL_Window *win = SDL_CreateWindow("Ocean",SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED,W,H,0);
  SDL_Renderer *ren = SDL_CreateRenderer(win,-1,SDL_RENDERER_ACCELERATED);
  SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING, W, H);

  // init Gerstner waves
  for(int i=0;i<NUM_GERST;i++){
    float a = 0.6f/(i+1);
    float ang = randf()*2*M_PI;
    G[i].dirx = cosf(ang); G[i].diry = sinf(ang);
    G[i].lambda = 30.0f*(i+1);
    G[i].amp = a*20.0f;
    G[i].speed = sqrtf(9.81f * (2*M_PI/G[i].lambda));
    G[i].choppy = 1.0f + 0.5f*i;
  }

  int running=1; Uint32 ticks0 = SDL_GetTicks();
  while(running){
    SDL_Event e; while(SDL_PollEvent(&e)) if(e.type==SDL_QUIT) running=0;
    Uint32 ticks = SDL_GetTicks(); float t = (ticks - ticks0) * 0.001f;

    void *pixels; int pitch;
    SDL_LockTexture(tex,NULL,&pixels,&pitch);
    Uint32 *px = pixels;
    for(int y=0;y<H;y++){
      for(int x=0;x<W;x++){
        float fx = (x - W*0.5f);
        float fy = (y - H*0.5f);
        float hval = 0.0f;
        // Gerstner sum
        for(int i=0;i<NUM_GERST;i++){
          float k = 2*M_PI / G[i].lambda;
          float dot = G[i].dirx*fx + G[i].diry*fy;
          float phase = k*dot - G[i].speed * k * t;
          hval += G[i].amp * sinf(phase);
        }
        // Perlin detail
        hval += perlin(fx*0.01f, fy*0.01f) * 6.0f;
        // simple shading by slope (approx)
        float shade = 0.5f + 0.5f * (sinf(hval*0.1f));
        int c = (int)fmaxf(0,fminf(255, 100 + shade*155));
        px[y*(pitch/4) + x] = (255<<24) | (c<<16) | (c<<8) | (200);
      }
    }
    SDL_UnlockTexture(tex);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren,tex,NULL,NULL);
    SDL_RenderPresent(ren);
    SDL_Delay(16);
  }
  SDL_DestroyTexture(tex); SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
  return 0;
}
