/*
  main.c
  SDL2 + OpenGL + GLEW host for a Shadertoy-style fragment shader
  Procedural textures generated at initialization (no stb_image)

  Build:
    gcc -std=c11 -O2 main.c -o shader_app `pkg-config --cflags --libs sdl2` -lGLEW -lGL
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include <GL/glew.h>
#include <SDL2/SDL.h>

/* -------------------- file read helper -------------------- */
static char* read_file(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    if(!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = (char*)malloc(len + 1);
    if(!buf) { fclose(f); return NULL; }
    if(fread(buf, 1, len, f) != (size_t)len) { free(buf); fclose(f); return NULL; }
    buf[len] = '\0';
    if(out_len) *out_len = (size_t)len;
    fclose(f);
    return buf;
}

/* -------------------- shader helpers -------------------- */
static GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        char log[8192];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "Shader compile error:\n%s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if(!ok) {
        char log[8192];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "Program link error:\n%s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

/* -------------------- procedural noise utilities -------------------- */
/* Simple hash */
static unsigned int wang_hash(unsigned int x) {
    x = (x ^ 61) ^ (x >> 16);
    x *= 9;
    x = x ^ (x >> 4);
    x *= 0x27d4eb2d;
    x = x ^ (x >> 15);
    return x;
}

/* 2D value noise */
static float value_noise2(int ix, int iy, unsigned int seed) {
    unsigned int h = wang_hash((unsigned int)ix + (unsigned int)iy * 374761393u + seed);
    return (h & 0xFFFF) / 65535.0f;
}

/* Smooth interpolation */
static float smoothstepf(float a, float b, float t) {
    if(t <= a) return 0.0f;
    if(t >= b) return 1.0f;
    t = (t - a) / (b - a);
    return t * t * (3.0f - 2.0f * t);
}

/* Fractal noise (fBm) */
static float fbm2(float x, float y, int octaves, unsigned int seed) {
    float amp = 0.5f;
    float freq = 1.0f;
    float sum = 0.0f;
    for(int i=0;i<octaves;i++) {
        int ix = (int)floorf(x * freq);
        int iy = (int)floorf(y * freq);
        float fx = x * freq - ix;
        float fy = y * freq - iy;
        /* bilinear interpolation of value_noise2 */
        float v00 = value_noise2(ix,   iy,   seed + i*101);
        float v10 = value_noise2(ix+1, iy,   seed + i*101);
        float v01 = value_noise2(ix,   iy+1, seed + i*101);
        float v11 = value_noise2(ix+1, iy+1, seed + i*101);
        float vx0 = v00 + (v10 - v00) * fx;
        float vx1 = v01 + (v11 - v01) * fx;
        float v = vx0 + (vx1 - vx0) * fy;
        sum += v * amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    return sum;
}

/* -------------------- procedural texture creation -------------------- */

/* Create a GL texture from raw RGBA8 buffer */
static GLuint create_texture_rgba(int w, int h, const unsigned char* data, int mipmap) {
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    if(mipmap) {
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    } else {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    return tex;
}

/* iChannel0: large cloud/height map (grayscale stored in R) */
static GLuint make_channel0(int w, int h) {
    unsigned char* buf = (unsigned char*)malloc(w * h * 4);
    if(!buf) return 0;
    unsigned int seed = (unsigned int)time(NULL) ^ 0x12345678u;
    for(int y=0;y<h;y++) {
        for(int x=0;x<w;x++) {
            float nx = (float)x / (float)w;
            float ny = (float)y / (float)h;
            float v = fbm2(nx * 8.0f, ny * 8.0f, 6, seed);
            /* contrast */
            v = powf(v, 1.1f);
            unsigned char c = (unsigned char)fminf(255.0f, fmaxf(0.0f, v * 255.0f));
            int idx = (y*w + x) * 4;
            buf[idx+0] = c;
            buf[idx+1] = c;
            buf[idx+2] = c;
            buf[idx+3] = 255;
        }
    }
    GLuint t = create_texture_rgba(w,h,buf,1);
    free(buf);
    return t;
}

/* iChannel1: small detail map (grayscale in G) */
static GLuint make_channel1(int w, int h) {
    unsigned char* buf = (unsigned char*)malloc(w * h * 4);
    if(!buf) return 0;
    unsigned int seed = (unsigned int)time(NULL) ^ 0x87654321u;
    for(int y=0;y<h;y++) {
        for(int x=0;x<w;x++) {
            float nx = (float)x / (float)w;
            float ny = (float)y / (float)h;
            float v = fbm2(nx * 64.0f, ny * 64.0f, 4, seed);
            v = smoothstepf(0.1f, 0.9f, v);
            unsigned char c = (unsigned char)(v * 255.0f);
            int idx = (y*w + x) * 4;
            buf[idx+0] = c;
            buf[idx+1] = c;
            buf[idx+2] = c;
            buf[idx+3] = 255;
        }
    }
    GLuint t = create_texture_rgba(w,h,buf,1);
    free(buf);
    return t;
}

/* iChannel2: 256x256 RG lookup texture with pseudo-random values */
static GLuint make_channel2(int w, int h) {
    unsigned char* buf = (unsigned char*)malloc(w * h * 4);
    if(!buf) return 0;
    unsigned int seed = 0xCAFEBABE;
    for(int y=0;y<h;y++) {
        for(int x=0;x<w;x++) {
            unsigned int v = wang_hash((unsigned int)x + ((unsigned int)y<<16) + seed);
            unsigned char r = (unsigned char)((v >> 0) & 0xFF);
            unsigned char g = (unsigned char)((v >> 8) & 0xFF);
            unsigned char b = (unsigned char)((v >> 16) & 0xFF);
            int idx = (y*w + x) * 4;
            buf[idx+0] = r;
            buf[idx+1] = g;
            buf[idx+2] = b;
            buf[idx+3] = 255;
        }
    }
    GLuint t = create_texture_rgba(w,h,buf,0);
    free(buf);
    return t;
}

/* iChannel3: color variation texture */
static GLuint make_channel3(int w, int h) {
    unsigned char* buf = (unsigned char*)malloc(w * h * 4);
    if(!buf) return 0;
    unsigned int seed = (unsigned int)time(NULL) ^ 0x0F0F0F0Fu;
    for(int y=0;y<h;y++) {
        for(int x=0;x<w;x++) {
            float nx = (float)x / (float)w;
            float ny = (float)y / (float)h;
            float v = fbm2(nx * 12.0f, ny * 12.0f, 5, seed);
            float r = 0.6f + 0.4f * v;
            float g = 0.5f + 0.5f * fbm2(nx * 6.0f + 10.0f, ny * 6.0f + 10.0f, 4, seed+1);
            float b = 0.4f + 0.6f * fbm2(nx * 8.0f + 20.0f, ny * 8.0f + 20.0f, 4, seed+2);
            int idx = (y*w + x) * 4;
            buf[idx+0] = (unsigned char)(fminf(255.0f, fmaxf(0.0f, r*255.0f)));
            buf[idx+1] = (unsigned char)(fminf(255.0f, fmaxf(0.0f, g*255.0f)));
            buf[idx+2] = (unsigned char)(fminf(255.0f, fmaxf(0.0f, b*255.0f)));
            buf[idx+3] = 255;
        }
    }
    GLuint t = create_texture_rgba(w,h,buf,1);
    free(buf);
    return t;
}

/* -------------------- fallback fragment shader -------------------- */
static const char* vertex_shader_src =
"#version 330 core\n"
"layout(location=0) in vec2 pos;\n"
"out vec2 vUV;\n"
"void main() {\n"
"  vUV = pos*0.5 + 0.5;\n"
"  gl_Position = vec4(pos, 0.0, 1.0);\n"
"}\n";

static const char* shader_frag_fallback =
"#version 330 core\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel1;\n"
"uniform sampler2D iChannel2;\n"
"uniform sampler2D iChannel3;\n"
"out vec4 fragColor;\n"
"void mainImage(out vec4 frag, in vec2 fragCoord) {\n"
"  vec2 uv = fragCoord.xy / iResolution.xy;\n"
"  vec3 col = texture(iChannel3, uv*2.0).rgb * 0.6;\n"
"  float clouds = texture(iChannel0, uv*0.5).r;\n"
"  col = mix(col, vec3(1.0,0.9,0.7), clouds*0.8);\n"
"  frag = vec4(col,1.0);\n"
"}\n"
"void main() { mainImage(fragColor, gl_FragCoord.xy); }\n";

/* -------------------- program creation -------------------- */
static GLuint create_program_from_frag_source(const char* frag_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
    if(!vs) return 0;
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, frag_src);
    if(!fs) { glDeleteShader(vs); return 0; }
    GLuint prog = link_program(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return prog;
}

/* -------------------- main -------------------- */
int main(int argc, char** argv) {
    if(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init error: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);

    SDL_Window* win = SDL_CreateWindow("Shader Host (procedural textures)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1280, 720, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if(!win) { fprintf(stderr, "SDL_CreateWindow failed\n"); return 1; }

    SDL_GLContext glctx = SDL_GL_CreateContext(win);
    if(!glctx) { fprintf(stderr, "SDL_GL_CreateContext failed\n"); return 1; }

    glewExperimental = GL_TRUE;
    GLenum glewErr = glewInit();
    if(glewErr != GLEW_OK) {
        fprintf(stderr, "glewInit: %s\n", glewGetErrorString(glewErr));
        return 1;
    }
    glGetError();

    /* load shader.frag if present */
    size_t frag_len = 0;
    char* frag_src = read_file("shader.frag", &frag_len);
    const char* frag_to_use = frag_src ? frag_src : shader_frag_fallback;
    if(frag_src) printf("Loaded shader.frag (%zu bytes)\n", frag_len);
    else printf("shader.frag not found; using fallback fragment shader.\n");

    GLuint program = create_program_from_frag_source(frag_to_use);
    if(!program) {
        fprintf(stderr, "Failed to create shader program\n");
        if(frag_src) free(frag_src);
        return 1;
    }

    /* fullscreen triangle */
    float verts[] = { -1.0f, -1.0f,  3.0f, -1.0f,  -1.0f, 3.0f };
    GLuint vao, vbo;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void*)0);

    /* create procedural textures */
    GLuint channels[4];
    channels[0] = make_channel0(1024, 1024); /* iChannel0 */
    channels[1] = make_channel1(512, 512);   /* iChannel1 */
    channels[2] = make_channel2(256, 256);   /* iChannel2 */
    channels[3] = make_channel3(512, 512);   /* iChannel3 */

    /* set uniforms and texture units */
    glUseProgram(program);
    GLint loc_iResolution = glGetUniformLocation(program, "iResolution");
    GLint loc_iTime = glGetUniformLocation(program, "iTime");
    GLint loc_iMouse = glGetUniformLocation(program, "iMouse");
    GLint loc_ch0 = glGetUniformLocation(program, "iChannel0");
    GLint loc_ch1 = glGetUniformLocation(program, "iChannel1");
    GLint loc_ch2 = glGetUniformLocation(program, "iChannel2");
    GLint loc_ch3 = glGetUniformLocation(program, "iChannel3");
    if(loc_ch0>=0) glUniform1i(loc_ch0, 0);
    if(loc_ch1>=0) glUniform1i(loc_ch1, 1);
    if(loc_ch2>=0) glUniform1i(loc_ch2, 2);
    if(loc_ch3>=0) glUniform1i(loc_ch3, 3);

    double start_time = SDL_GetPerformanceCounter();
    double freq = (double)SDL_GetPerformanceFrequency();

    int running = 1;
    SDL_Event ev;
    int mouse_down = 0;
    double mouse_x = 0, mouse_y = 0;
    int win_w = 1280, win_h = 720;
    SDL_GetWindowSize(win, &win_w, &win_h);

    glDisable(GL_DEPTH_TEST);
    glViewport(0,0,win_w,win_h);

    while(running) {
        while(SDL_PollEvent(&ev)) {
            if(ev.type == SDL_QUIT) running = 0;
            else if(ev.type == SDL_KEYDOWN) {
                if(ev.key.keysym.sym == SDLK_ESCAPE) running = 0;
            } else if(ev.type == SDL_MOUSEBUTTONDOWN) {
                if(ev.button.button == SDL_BUTTON_LEFT) mouse_down = 1;
            } else if(ev.type == SDL_MOUSEBUTTONUP) {
                if(ev.button.button == SDL_BUTTON_LEFT) mouse_down = 0;
            } else if(ev.type == SDL_MOUSEMOTION) {
                mouse_x = ev.motion.x;
                mouse_y = ev.motion.y;
            } else if(ev.type == SDL_WINDOWEVENT) {
                if(ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    win_w = ev.window.data1;
                    win_h = ev.window.data2;
                    glViewport(0,0,win_w,win_h);
                }
            }
        }

        double now = SDL_GetPerformanceCounter();
        float iTime = (float)((now - start_time) / freq);

        glClearColor(0,0,0,1);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(program);
        if(loc_iResolution>=0) glUniform3f(loc_iResolution, (float)win_w, (float)win_h, 0.0f);
        if(loc_iTime>=0) glUniform1f(loc_iTime, iTime);
        if(loc_iMouse>=0) glUniform4f(loc_iMouse, (float)mouse_x, (float)(win_h - mouse_y), mouse_down ? 1.0f : 0.0f, 0.0f);

        for(int i=0;i<4;i++) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, channels[i]);
        }

        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        SDL_GL_SwapWindow(win);
        SDL_Delay(1);
    }

    for(int i=0;i<4;i++) if(channels[i]) glDeleteTextures(1, &channels[i]);
    glDeleteProgram(program);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);

    SDL_GL_DeleteContext(glctx);
    SDL_DestroyWindow(win);
    SDL_Quit();

    if(frag_src) free(frag_src);
    return 0;
}
