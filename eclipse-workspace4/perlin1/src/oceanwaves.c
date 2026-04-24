// Compile: gcc ocean_side.c -lSDL2 -lm -O2 -o ocean_side
#include <SDL2/SDL.h>
#include <math.h>
#include <stdlib.h>
#include <time.h>
#define W 1024
#define H 600
#define COLS 400   // number of vertical strips (x samples)
#define ROWS 1     // not used, we render vertical strips
#define NUM_G 6

typedef struct{ float dirx,diry,lambda,amp,speed,choppy; } Gerst;
Gerst G[NUM_G];

float randf(){ return (float)rand()/RAND_MAX; }
float fade(float t){ return t*t*t*(t*(t*6-15)+10); }
float lerp(float a,float b,float t){ return a + t*(b-a); }

// cheap value noise (tile-safe not required)
float noise2(float x,float y){
  int xi=(int)floor(x), yi=(int)floor(y);
  float xf=x-xi, yf=y-yi;
  float a = (float)( (xi*374761393 + yi*668265263) & 0xffff )/65535.0f;
  float b = (float)( (xi*374761393 + (yi+1)*668265263) & 0xffff )/65535.0f;
  float c = (float)( ((xi+1)*374761393 + yi*668265263) & 0xffff )/65535.0f;
  float d = (float)( ((xi+1)*374761393 + (yi+1)*668265263) & 0xffff )/65535.0f;
  float u = fade(xf), v = fade(yf);
  return lerp(lerp(a,c,u), lerp(b,d,u), v);
}
float perlin(float x,float y){
  float sum=0, amp=1, freq=1;
  for(int i=0;i<4;i++){ sum += noise2(x*freq,y*freq)*amp; amp*=0.5f; freq*=2.0f; }
  return sum;
}

void initG(){
  for(int i=0;i<NUM_G;i++){
    float ang = randf()*2*M_PI;
    G[i].dirx = cosf(ang); G[i].diry = sinf(ang);
    G[i].lambda = 40.0f*(i+1);
    G[i].amp = 6.0f/(i+1);
    G[i].speed = sqrtf(9.81f * (2*M_PI/G[i].lambda));
    G[i].choppy = 1.0f + 0.3f*i;
  }
}

Uint32 rgb(int r,int g,int b){ return (255<<24)|(r<<16)|(g<<8)|b; }

int main(){
  srand(time(NULL)); initG();
  SDL_Init(SDL_INIT_VIDEO);
  SDL_Window *win = SDL_CreateWindow("Ocean Side View",SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED,W,H,0);
  SDL_Renderer *ren = SDL_CreateRenderer(win,-1,0);
  SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_STREAMING, W, H);
  Uint32 *pixels = malloc(W*H*sizeof(Uint32));
  int running=1; Uint32 t0=SDL_GetTicks();
  while(running){
    SDL_Event e; while(SDL_PollEvent(&e)) if(e.type==SDL_QUIT) running=0;
    float t = (SDL_GetTicks()-t0)*0.001f;
    // clear sky + horizon
    for(int i=0;i<W*H;i++) pixels[i] = rgb(135,206,235);
    // camera params
    float camY = 2.0f; // boat eye height
    float fov = 60.0f * (M_PI/180.0f);
    float near = 0.1f, far = 400.0f;
    // render vertical strips from near to far
    for(int i=0;i<COLS;i++){
      float u = (float)i/(COLS-1); // left->right
      // map u to world x across some span
      float worldX = (u-0.5f)*200.0f;
      // sample along view direction (z forward)
      float prevScreenY = H; // start bottom
      for(float z=1.0f; z<200.0f; z += 0.5f){
        // compute height via Gerstner + Perlin
        float hx = 0;
        for(int g=0; g<NUM_G; g++){
          float k = 2*M_PI / G[g].lambda;
          float dot = G[g].dirx*worldX + G[g].diry*z;
          float phase = k*dot - G[g].speed * k * t;
          hx += G[g].amp * sinf(phase);
        }
        hx += perlin(worldX*0.05f, z*0.05f) * 1.8f;
        // perspective project point (worldX, hx, z) to screen
        float viewY = hx - camY;
        float proj = (1.0f / tanf(fov*0.5f)) * (1.0f / z);
        int sy = (int)(H*0.5f - viewY * proj * H);
        if(sy < 0) sy = 0;
        if(sy > H) sy = H;
        // draw vertical segment between sy and prevScreenY with color based on foam
        float slope = fabsf(hx - perlin(worldX*0.05f, (z+0.5f)*0.05f));
        int foam = slope > 0.6f ? 1 : 0;
        Uint32 col = foam ? rgb(240,240,240) : rgb(10 + (int)fminf(120, 80 + hx*6), 30 + (int)fminf(120, 60 + hx*4), 100);
        for(int py = sy; py < prevScreenY && py < H; ++py) pixels[py*W + (int)(u*(W-1))] = col;
        prevScreenY = sy;
      }
    }
    SDL_UpdateTexture(tex,NULL,pixels,W*sizeof(Uint32));
    SDL_RenderClear(ren); SDL_RenderCopy(ren,tex,NULL,NULL); SDL_RenderPresent(ren);
    SDL_Delay(16);
  }
  free(pixels); SDL_DestroyTexture(tex); SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
  return 0;
}
