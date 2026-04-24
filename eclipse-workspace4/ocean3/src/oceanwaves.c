// water.c
// Build: gcc -O2 -o water water.c -lSDL2 -lGLEW -lGL -lm
// Requires SDL2, GLEW, OpenGL development libraries.

#include <SDL2/SDL.h>
#include <GL/glew.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

static const char *vertex_shader_src =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"layout(location = 1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main() {\n"
"  vUV = aUV;\n"
"  gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char *fragment_shader_src =
"#version 330 core\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse; // xy = mouse pos in pixels\n"
"\n"
"#define DRAG_MULT 0.38\n"
"#define WATER_DEPTH 1.0\n"
"#define CAMERA_HEIGHT 1.5\n"
"#define ITERATIONS_RAYMARCH 12\n"
"#define ITERATIONS_NORMAL 36\n"
"#define NormalizedMouse (iMouse.xy / iResolution.xy)\n"
"\n"
// wavedx
"vec2 wavedx(vec2 position, vec2 direction, float frequency, float timeshift) {\n"
"  float x = dot(direction, position) * frequency + timeshift;\n"
"  float wave = exp(sin(x) - 1.0);\n"
"  float dx = wave * cos(x);\n"
"  return vec2(wave, -dx);\n"
"}\n"
"\n"
// getwaves
"float getwaves(vec2 position, int iterations) {\n"
"  float wavePhaseShift = length(position) * 0.1;\n"
"  float iter = 0.0;\n"
"  float frequency = 1.0;\n"
"  float timeMultiplier = 2.0;\n"
"  float weight = 1.0;\n"
"  float sumOfValues = 0.0;\n"
"  float sumOfWeights = 0.0;\n"
"  for(int i=0; i < iterations; i++) {\n"
"    vec2 p = vec2(sin(iter), cos(iter));\n"
"    vec2 res = wavedx(position, p, frequency, iTime * timeMultiplier + wavePhaseShift);\n"
"    position += p * res.y * weight * DRAG_MULT;\n"
"    sumOfValues += res.x * weight;\n"
"    sumOfWeights += weight;\n"
"    weight = mix(weight, 0.0, 0.2);\n"
"    frequency *= 1.18;\n"
"    timeMultiplier *= 1.07;\n"
"    iter += 1232.399963;\n"
"  }\n"
"  return sumOfValues / sumOfWeights;\n"
"}\n"
"\n"
// raymarchwater
"float raymarchwater(vec3 camera, vec3 start, vec3 end, float depth) {\n"
"  vec3 pos = start;\n"
"  vec3 dir = normalize(end - start);\n"
"  for(int i=0; i < 64; i++) {\n"
"    float height = getwaves(pos.xz, ITERATIONS_RAYMARCH) * depth - depth;\n"
"    if(height + 0.01 > pos.y) {\n"
"      return distance(pos, camera);\n"
"    }\n"
"    pos += dir * (pos.y - height);\n"
"  }\n"
"  return distance(start, camera);\n"
"}\n"
"\n"
// normal
"vec3 normal(vec2 pos, float e, float depth) {\n"
"  vec2 ex = vec2(e, 0);\n"
"  float H = getwaves(pos.xy, ITERATIONS_NORMAL) * depth;\n"
"  vec3 a = vec3(pos.x, H, pos.y);\n"
"  return normalize(\n"
"    cross(\n"
"      a - vec3(pos.x - e, getwaves(pos.xy - ex.xy, ITERATIONS_NORMAL) * depth, pos.y),\n"
"      a - vec3(pos.x, getwaves(pos.xy + ex.yx, ITERATIONS_NORMAL) * depth, pos.y + e)\n"
"    )\n"
"  );\n"
"}\n"
"\n"
// rotation matrix
"mat3 createRotationMatrixAxisAngle(vec3 axis, float angle) {\n"
"  float s = sin(angle);\n"
"  float c = cos(angle);\n"
"  float oc = 1.0 - c;\n"
"  return mat3(\n"
"    oc * axis.x * axis.x + c, oc * axis.x * axis.y - axis.z * s, oc * axis.z * axis.x + axis.y * s,\n"
"    oc * axis.x * axis.y + axis.z * s, oc * axis.y * axis.y + c, oc * axis.y * axis.z - axis.x * s,\n"
"    oc * axis.z * axis.x - axis.y * s, oc * axis.y * axis.z + axis.x * s, oc * axis.z * axis.z + c\n"
"  );\n"
"}\n"
"\n"
// getRay
"vec3 getRay(vec2 fragCoord) {\n"
"  vec2 uv = ((fragCoord.xy / iResolution.xy) * 2.0 - 1.0) * vec2(iResolution.x / iResolution.y, 1.0);\n"
"  vec3 proj = normalize(vec3(uv.x, uv.y, 1.5));\n"
"  if(iResolution.x < 600.0) {\n"
"    return proj;\n"
"  }\n"
"  return createRotationMatrixAxisAngle(vec3(0.0, -1.0, 0.0), 3.0 * ((NormalizedMouse.x + 0.5) * 2.0 - 1.0))\n"
"    * createRotationMatrixAxisAngle(vec3(1.0, 0.0, 0.0), 0.5 + 1.5 * (((NormalizedMouse.y == 0.0 ? 0.27 : NormalizedMouse.y) * 1.0) * 2.0 - 1.0))\n"
"    * proj;\n"
"}\n"
"\n"
// intersectPlane
"float intersectPlane(vec3 origin, vec3 direction, vec3 point, vec3 normalp) {\n"
"  return clamp(dot(point - origin, normalp) / dot(direction, normalp), -1.0, 9991999.0);\n"
"}\n"
"\n"
// atmosphere
"vec3 extra_cheap_atmosphere(vec3 raydir, vec3 sundir) {\n"
"  float special_trick = 1.0 / (raydir.y * 1.0 + 0.1);\n"
"  float special_trick2 = 1.0 / (sundir.y * 11.0 + 1.0);\n"
"  float raysundt = pow(abs(dot(sundir, raydir)), 2.0);\n"
"  float sundt = pow(max(0.0, dot(sundir, raydir)), 8.0);\n"
"  float mymie = sundt * special_trick * 0.2;\n"
"  vec3 suncolor = mix(vec3(1.0), max(vec3(0.0), vec3(1.0) - vec3(5.5, 13.0, 22.4) / 22.4), special_trick2);\n"
"  vec3 bluesky= vec3(5.5, 13.0, 22.4) / 22.4 * suncolor;\n"
"  vec3 bluesky2 = max(vec3(0.0), bluesky - vec3(5.5, 13.0, 22.4) * 0.002 * (special_trick + -6.0 * sundir.y * sundir.y));\n"
"  bluesky2 *= special_trick * (0.24 + raysundt * 0.24);\n"
"  return bluesky2 * (1.0 + 1.0 * pow(1.0 - raydir.y, 3.0));\n"
"}\n"
"\n"
// sun
"vec3 getSunDirection() {\n"
"  return normalize(vec3(-0.0773502691896258 , 0.5 + sin(iTime * 0.2 + 2.6) * 0.45 , 0.5773502691896258));\n"
"}\n"
"\n"
"vec3 getAtmosphere(vec3 dir) {\n"
"   return extra_cheap_atmosphere(dir, getSunDirection()) * 0.5;\n"
"}\n"
"\n"
"float getSun(vec3 dir) {\n"
"  return pow(max(0.0, dot(dir, getSunDirection())), 720.0) * 210.0;\n"
"}\n"
"\n"
// ACES tonemap
"vec3 aces_tonemap(vec3 color) {\n"
"  mat3 m1 = mat3(\n"
"    0.59719, 0.07600, 0.02840,\n"
"    0.35458, 0.90834, 0.13383,\n"
"    0.04823, 0.01566, 0.83777\n"
"  );\n"
"  mat3 m2 = mat3(\n"
"    1.60475, -0.10208, -0.00327,\n"
"    -0.53108,  1.10813, -0.07276,\n"
"    -0.07367, -0.00605,  1.07602\n"
"  );\n"
"  vec3 v = m1 * color;\n"
"  vec3 a = v * (v + 0.0245786) - 0.000090537;\n"
"  vec3 b = v * (0.983729 * v + 0.4329510) + 0.238081;\n"
"  return pow(clamp(m2 * (a / b), 0.0, 1.0), vec3(1.0 / 2.2));\n"
"}\n"
"\n"
// mainImage (adapted)
"void mainImage(out vec4 oColor, in vec2 fragCoord) {\n"
"  vec3 ray = getRay(fragCoord);\n"
"  if(ray.y >= 0.0) {\n"
"    vec3 C = getAtmosphere(ray) + vec3(getSun(ray));\n"
"    oColor = vec4(aces_tonemap(C * 2.0),1.0);\n"
"    return;\n"
"  }\n"
"  vec3 waterPlaneHigh = vec3(0.0, 0.0, 0.0);\n"
"  vec3 waterPlaneLow = vec3(0.0, -WATER_DEPTH, 0.0);\n"
"  vec3 origin = vec3(iTime * 0.2, CAMERA_HEIGHT, 1.0);\n"
"  float highPlaneHit = intersectPlane(origin, ray, waterPlaneHigh, vec3(0.0, 1.0, 0.0));\n"
"  float lowPlaneHit = intersectPlane(origin, ray, waterPlaneLow, vec3(0.0, 1.0, 0.0));\n"
"  vec3 highHitPos = origin + ray * highPlaneHit;\n"
"  vec3 lowHitPos = origin + ray * lowPlaneHit;\n"
"  float dist = raymarchwater(origin, highHitPos, lowHitPos, WATER_DEPTH);\n"
"  vec3 waterHitPos = origin + ray * dist;\n"
"  vec3 N = normal(waterHitPos.xz, 0.01, WATER_DEPTH);\n"
"  N = mix(N, vec3(0.0, 1.0, 0.0), 0.8 * min(1.0, sqrt(dist*0.01) * 1.1));\n"
"  float fresnel = (0.04 + (1.0-0.04)*(pow(1.0 - max(0.0, dot(-N, ray)), 5.0)));\n"
"  vec3 R = normalize(reflect(ray, N));\n"
"  R.y = abs(R.y);\n"
"  vec3 reflection = getAtmosphere(R) + vec3(getSun(R));\n"
"  vec3 scattering = vec3(0.0293, 0.0698, 0.1717) * 0.1 * (0.2 + (waterHitPos.y + WATER_DEPTH) / WATER_DEPTH);\n"
"  vec3 C = fresnel * reflection + scattering;\n"
"  oColor = vec4(aces_tonemap(C * 2.0), 1.0);\n"
"}\n"
"\n"
"void main() {\n"
"  // fragCoord in pixels\n"
"  vec2 fragCoord = vUV * iResolution;\n"
"  mainImage(fragColor, fragCoord);\n"
"}\n";

static void check_shader_compile(GLuint shader, const char *name) {
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        GLint len = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
        char *log = (char*)malloc(len+1);
        glGetShaderInfoLog(shader, len, NULL, log);
        fprintf(stderr, "Shader compile error (%s):\n%s\n", name, log);
        free(log);
        exit(1);
    }
}

static void check_program_link(GLuint prog) {
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if(!ok) {
        GLint len = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
        char *log = (char*)malloc(len+1);
        glGetProgramInfoLog(prog, len, NULL, log);
        fprintf(stderr, "Program link error:\n%s\n", log);
        free(log);
        exit(1);
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // Request OpenGL 3.3 core
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);

    SDL_Window *win = SDL_CreateWindow("Water Shader - Left mouse drag to look",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if(!win) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GLContext glctx = SDL_GL_CreateContext(win);
    if(!glctx) {
        fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return 1;
    }

    glewExperimental = GL_TRUE;
    GLenum glewErr = glewInit();
    if(glewErr != GLEW_OK) {
        fprintf(stderr, "glewInit failed: %s\n", glewGetErrorString(glewErr));
        return 1;
    }
    // Clear GL error left by GLEW
    while(glGetError() != GL_NO_ERROR) {}

    // Create shaders
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vertex_shader_src, NULL);
    glCompileShader(vs);
    check_shader_compile(vs, "vertex");

    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fragment_shader_src, NULL);
    glCompileShader(fs);
    check_shader_compile(fs, "fragment");

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    check_program_link(prog);

    glDeleteShader(vs);
    glDeleteShader(fs);

    // Fullscreen quad (two triangles)
    float verts[] = {
        // pos.x, pos.y,  uv.x, uv.y
        -1.0f, -1.0f,   0.0f, 0.0f,
         1.0f, -1.0f,   1.0f, 0.0f,
         1.0f,  1.0f,   1.0f, 1.0f,
        -1.0f,  1.0f,   0.0f, 1.0f
    };
    unsigned int idx[] = { 0,1,2,  2,3,0 };

    GLuint vao, vbo, ebo;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
    glBindVertexArray(0);

    // Uniform locations
    GLint loc_iResolution = glGetUniformLocation(prog, "iResolution");
    GLint loc_iTime = glGetUniformLocation(prog, "iTime");
    GLint loc_iMouse = glGetUniformLocation(prog, "iMouse");

    int win_w = 1280, win_h = 720;
    SDL_GetWindowSize(win, &win_w, &win_h);
    glViewport(0, 0, win_w, win_h);

    // Mouse state
    int mouse_x = win_w/2, mouse_y = win_h/2;
    float mouse_f_x = (float)mouse_x, mouse_f_y = (float)mouse_y;
    int dragging = 0;
    int last_mouse_x = mouse_x, last_mouse_y = mouse_y;

    // We'll store iMouse.xy as the current mouse position in pixels.
    float iMouse[4] = { mouse_f_x, mouse_f_y, 0.0f, 0.0f };

    // Timing
    Uint64 start = SDL_GetPerformanceCounter();
    int running = 1;
    SDL_Event e;

    // Hide cursor while dragging for nicer control
    SDL_ShowCursor(SDL_ENABLE);

    // Enable vsync if possible
    SDL_GL_SetSwapInterval(1);

    while(running) {
        while(SDL_PollEvent(&e)) {
            if(e.type == SDL_QUIT) {
                running = 0;
            } else if(e.type == SDL_WINDOWEVENT) {
                if(e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    win_w = e.window.data1;
                    win_h = e.window.data2;
                    glViewport(0, 0, win_w, win_h);
                }
            } else if(e.type == SDL_MOUSEBUTTONDOWN) {
                if(e.button.button == SDL_BUTTON_LEFT) {
                    dragging = 1;
                    SDL_SetRelativeMouseMode(SDL_TRUE); // capture mouse
                }
            } else if(e.type == SDL_MOUSEBUTTONUP) {
                if(e.button.button == SDL_BUTTON_LEFT) {
                    dragging = 0;
                    SDL_SetRelativeMouseMode(SDL_FALSE);
                }
            } else if(e.type == SDL_MOUSEMOTION) {
                if(dragging) {
                    // Use relative motion to rotate camera; we accumulate into iMouse.xy
                    int dx = e.motion.xrel;
                    int dy = e.motion.yrel;
                    // scale sensitivity to feel similar to shader expectations
                    float sens = 1.0f;
                    mouse_f_x += dx * sens;
                    mouse_f_y += dy * sens;
                    // clamp to window bounds
                    if(mouse_f_x < 0.0f) mouse_f_x = 0.0f;
                    if(mouse_f_x > (float)win_w) mouse_f_x = (float)win_w;
                    if(mouse_f_y < 0.0f) mouse_f_y = 0.0f;
                    if(mouse_f_y > (float)win_h) mouse_f_y = (float)win_h;
                    iMouse[0] = mouse_f_x;
                    iMouse[1] = mouse_f_y;
                } else {
                    // update mouse position when not dragging so NormalizedMouse reflects pointer
                    mouse_f_x = (float)e.motion.x;
                    mouse_f_y = (float)e.motion.y;
                    iMouse[0] = mouse_f_x;
                    iMouse[1] = mouse_f_y;
                }
            } else if(e.type == SDL_KEYDOWN) {
                if(e.key.keysym.sym == SDLK_ESCAPE) running = 0;
            }
        }

        // compute time
        Uint64 now = SDL_GetPerformanceCounter();
        double elapsed = (double)(now - start) / (double)SDL_GetPerformanceFrequency();
        float iTimeVal = (float)elapsed;

        // render
        glClearColor(0.0f,0.0f,0.0f,1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(prog);
        glUniform2f(loc_iResolution, (float)win_w, (float)win_h);
        glUniform1f(loc_iTime, iTimeVal);
        // iMouse: xy = mouse pos in pixels; zw unused
        glUniform4f(loc_iMouse, iMouse[0], iMouse[1], 0.0f, 0.0f);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        SDL_GL_SwapWindow(win);
        // small delay to avoid 100% CPU if vsync disabled
        SDL_Delay(1);
    }

    // cleanup
    glDeleteProgram(prog);
    glDeleteBuffers(1, &vbo);
    glDeleteBuffers(1, &ebo);
    glDeleteVertexArrays(1, &vao);

    SDL_GL_DeleteContext(glctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
