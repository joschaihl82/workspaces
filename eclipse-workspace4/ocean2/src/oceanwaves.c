// shader_ocean.c
// Compile: gcc -std=c11 -O2 -Wall shader_ocean.c -o shader_ocean `sdl2-config --cflags --libs` -lGLEW -lGL

#include <SDL2/SDL.h>
#include <GL/glew.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static const char* vertexShaderSrc =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"layout(location = 1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main() {\n"
"    vUV = aUV;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char* fragmentShaderSrc =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"uniform sampler2D iChannel0;\n"
"\n"
"const float tau = 6.28318530717958647692;\n"
"#define GAMMA (2.2)\n"
"\n"
"vec3 ToLinear( in vec3 col ) { return pow( col, vec3(GAMMA) ); }\n"
"vec3 ToGamma( in vec3 col ) { return pow( col, vec3(1.0/GAMMA) ); }\n"
"\n"
"vec3 localRay;\n"
"\n"
"void CamPolar( out vec3 pos, out vec3 ray, in vec3 origin, in vec2 rotation, in float distance, in float zoom, in vec2 fragCoord )\n"
"{\n"
"    vec2 c = vec2(cos(rotation.x),cos(rotation.y));\n"
"    vec4 s;\n"
"    s.xy = vec2(sin(rotation.x),sin(rotation.y));\n"
"    s.zw = -s.xy;\n"
"\n"
"    ray.xy = fragCoord.xy - iResolution.xy * 0.5;\n"
"    ray.z = iResolution.y * zoom;\n"
"    ray = normalize(ray);\n"
"    localRay = ray;\n"
"\n"
"    ray.yz = ray.yz * c.xx + ray.zy * s.zx;\n"
"    ray.xz = ray.xz * c.yy + ray.zx * s.yw;\n"
"\n"
"    pos = origin - distance * vec3(c.x*s.y, s.z, c.x*c.y);\n"
"}\n"
"\n"
"vec2 Noise( in vec3 x )\n"
"{\n"
"    vec3 p = floor(x);\n"
"    vec3 f = fract(x);\n"
"    f = f*f*(3.0-2.0*f);\n"
"    vec2 uv = (p.xy + vec2(37.0,17.0)*p.z);\n"
"    vec4 rg = textureLod(iChannel0, (uv + f.xy + 0.5) / 256.0, 0.0);\n"
"    return mix(rg.yw, rg.xz, f.z);\n"
"}\n"
"\n"
"vec2 NoisePrecise( in vec3 x )\n"
"{\n"
"    vec3 p = floor(x);\n"
"    vec3 f = fract(x);\n"
"    f = f*f*(3.0-2.0*f);\n"
"    vec2 uv = (p.xy + vec2(37.0,17.0)*p.z);\n"
"    vec4 a = textureLod(iChannel0, (uv + 0.5) / 256.0, 0.0);\n"
"    vec4 b = textureLod(iChannel0, (uv + vec2(1,0) + 0.5) / 256.0, 0.0);\n"
"    vec4 c = textureLod(iChannel0, (uv + vec2(0,1) + 0.5) / 256.0, 0.0);\n"
"    vec4 d = textureLod(iChannel0, (uv + 1.5) / 256.0, 0.0);\n"
"    vec4 rg = mix(mix(a, b, f.x), mix(c, d, f.x), f.y);\n"
"    return mix(rg.yw, rg.xz, f.z);\n"
"}\n"
"\n"
"vec4 Noise( in vec2 x )\n"
"{\n"
"    vec2 p = floor(x.xy);\n"
"    vec2 f = fract(x.xy);\n"
"    f = f*f*(3.0-2.0*f);\n"
"    vec2 uv = p.xy + f.xy;\n"
"    return textureLod(iChannel0, (uv + 0.5) / 256.0, 0.0);\n"
"}\n"
"\n"
"vec4 Noise( in ivec2 x )\n"
"{\n"
"    return textureLod(iChannel0, (vec2(x) + 0.5) / 256.0, 0.0);\n"
"}\n"
"\n"
"vec2 Noise( in ivec3 x )\n"
"{\n"
"    vec2 uv = vec2(x.xy) + vec2(37.0,17.0) * float(x.z);\n"
"    return textureLod(iChannel0, (uv + 0.5) / 256.0, 0.0).xz;\n"
"}\n"
"\n"
"float Waves( vec3 pos )\n"
"{\n"
"    pos *= .2;\n"
"    const int octaves = 5;\n"
"    float f = 0.0;\n"
"    pos += iTime * vec3(0, .1, .1);\n"
"    for ( int i=0; i < octaves; i++ )\n"
"    {\n"
"        pos = (pos.yzx + pos.zyx * vec3(1,-1,1)) / sqrt(2.0);\n"
"        f = f*2.0 + abs(Noise(pos).x - .5) * 2.0;\n"
"        pos *= 2.0;\n"
"    }\n"
"    f /= exp2(float(octaves));\n"
"    return (.5 - f) * 1.0;\n"
"}\n"
"\n"
"float WavesDetail( vec3 pos )\n"
"{\n"
"    pos *= .2;\n"
"    const int octaves = 8;\n"
"    float f = 0.0;\n"
"    pos += iTime * vec3(0, .1, .1);\n"
"    for ( int i=0; i < octaves; i++ )\n"
"    {\n"
"        pos = (pos.yzx + pos.zyx * vec3(1,-1,1)) / sqrt(2.0);\n"
"        f = f*2.0 + abs(NoisePrecise(pos).x - .5) * 2.0;\n"
"        pos *= 2.0;\n"
"    }\n"
"    f /= exp2(float(octaves));\n"
"    return (.5 - f) * 1.0;\n"
"}\n"
"\n"
"float WavesSmooth( vec3 pos )\n"
"{\n"
"    pos *= .2;\n"
"    const int octaves = 2;\n"
"    float f = 0.0;\n"
"    pos += iTime * vec3(0, .1, .1);\n"
"    for ( int i=0; i < octaves; i++ )\n"
"    {\n"
"        pos = (pos.yzx + pos.zyx * vec3(1,-1,1)) / sqrt(2.0);\n"
"        f = f*2.0 + sqrt(pow(NoisePrecise(pos).x - .5, 2.0) + .01) * 2.0;\n"
"        pos *= 2.0;\n"
"    }\n"
"    f /= exp2(float(octaves));\n"
"    return (.5 - f) * 1.0;\n"
"}\n"
"\n"
"float WaveCrests( vec3 ipos, in vec2 fragCoord )\n"
"{\n"
"    vec3 pos = ipos;\n"
"    pos *= .2;\n"
"    const int octaves1 = 6;\n"
"    const int octaves2 = 16;\n"
"    float f = 0.0;\n"
"    pos += iTime * vec3(0, .1, .1);\n"
"    vec3 pos2 = pos;\n"
"    for ( int i=0; i < octaves1; i++ )\n"
"    {\n"
"        pos = (pos.yzx + pos.zyx * vec3(1,-1,1)) / sqrt(2.0);\n"
"        f = f*1.5 + abs(Noise(pos).x - .5) * 2.0;\n"
"        pos *= 2.0;\n"
"    }\n"
"    pos = pos2 * exp2(float(octaves1));\n"
"    pos.y = -.05 * iTime;\n"
"    for ( int i=octaves1; i < octaves2; i++ )\n"
"    {\n"
"        pos = (pos.yzx + pos.zyx * vec3(1,-1,1)) / sqrt(2.0);\n"
"        f = f*1.5 + pow(abs(Noise(pos).x - .5) * 2.0, 1.0);\n"
"        pos *= 2.0;\n"
"    }\n"
"    f /= 1500.0;\n"
"    f -= Noise(ivec2(fragCoord.xy)).x * .01;\n"
"    return pow(smoothstep(.4, - .1, f), 6.0);\n"
"}\n"
"\n"
"vec3 Sky( vec3 ray ) { return vec3(.4, .45, .5); }\n"
"\n"
"vec3 boatRight, boatUp, boatForward;\n"
"vec3 boatPosition;\n"
"\n"
"void ComputeBoatTransform( void )\n"
"{\n"
"    vec3 samples[5];\n"
"    samples[0] = vec3(0,0,0);\n"
"    samples[1] = vec3(0,0,.5);\n"
"    samples[2] = vec3(0,0,-.5);\n"
"    samples[3] = vec3(.5,0,0);\n"
"    samples[4] = vec3(-.5,0,0);\n"
"\n"
"    samples[0].y = WavesSmooth(samples[0]);\n"
"    samples[1].y = WavesSmooth(samples[1]);\n"
"    samples[2].y = WavesSmooth(samples[2]);\n"
"    samples[3].y = WavesSmooth(samples[3]);\n"
"    samples[4].y = WavesSmooth(samples[4]);\n"
"\n"
"    boatPosition = (samples[0]+samples[1]+samples[2]+samples[3]+samples[4]) / 5.0;\n"
"\n"
"    boatRight = samples[3] - samples[4];\n"
"    boatForward = samples[1] - samples[2];\n"
"    boatUp = normalize(cross(boatForward, boatRight));\n"
"    boatRight = normalize(cross(boatUp, boatForward));\n"
"    boatForward = normalize(boatForward);\n"
"\n"
"    boatPosition += .0 * boatUp;\n"
"}\n"
"\n"
"vec3 BoatToWorld( vec3 dir )\n"
"{\n"
"    return dir.x * boatRight + dir.x * boatUp + dir.x * boatForward;\n"
"}\n"
"\n"
"vec3 WorldToBoat( vec3 dir )\n"
"{\n"
"    return vec3(dot(dir, boatRight), dot(dir, boatUp), dot(dir, boatForward));\n"
"}\n"
"\n"
"float TraceBoat( vec3 pos, vec3 ray )\n"
"{\n"
"    vec3 c = boatPosition;\n"
"    float r = 1.0;\n"
"    c -= pos;\n"
"    float t = dot(c, ray);\n"
"    float p = length(c - t * ray);\n"
"    if (p > r) return 0.0;\n"
"    return t - sqrt(r*r - p*p);\n"
"}\n"
"\n"
"vec3 ShadeBoat( vec3 pos, vec3 ray )\n"
"{\n"
"    pos -= boatPosition;\n"
"    vec3 norm = normalize(pos);\n"
"    pos = WorldToBoat(pos);\n"
"    vec3 lightDir = normalize(vec3(-2,3,1));\n"
"    float ndotl = dot(norm, lightDir);\n"
"    vec3 light = smoothstep(-.1, 1.0, ndotl) * vec3(1.0, .9, .8) + vec3(.06, .1, .1);\n"
"    float aa = 4.0 / iResolution.x;\n"
"    vec3 albedo = vec3(1, .01, 0);\n"
"    albedo = mix(vec3(.04), albedo, smoothstep(.25 - aa, .25, abs(pos.y)));\n"
"    albedo = mix(mix(vec3(1), vec3(.04), smoothstep(-aa*4.0, aa*4.0, cos(atan(pos.x, pos.z) * 6.0))), albedo, smoothstep(.2 - aa*1.5, .2, abs(pos.y)));\n"
"    albedo = mix(vec3(.04), albedo, smoothstep(.05 - aa*1.0, .05, abs(abs(pos.y) - .6)));\n"
"    albedo = mix(vec3(1, .8, .08), albedo, smoothstep(.05 - aa*1.0, .05, abs(abs(pos.y) - .65)));\n"
"    vec3 col = albedo * light;\n"
"    vec3 h = normalize(lightDir - ray);\n"
"    float s = pow(max(0.0, dot(norm, h)), 100.0) * 100.0 / 32.0;\n"
"    vec3 specular = s * vec3(1,1,1);\n"
"    vec3 rr = reflect(ray, norm);\n"
"    specular += mix(vec3(0, .04, .04), Sky(rr), smoothstep(-.1, .1, rr.y));\n"
"    float ndotr = dot(norm, ray);\n"
"    float fresnel = pow(1.0 - abs(ndotr), 5.0);\n"
"    fresnel = mix(.001, 1.0, fresnel);\n"
"    col = mix(col, specular, fresnel);\n"
"    return col;\n"
"}\n"
"\n"
"float OceanDistanceField( vec3 pos ) { return pos.y - Waves(pos); }\n"
"float OceanDistanceFieldDetail( vec3 pos ) { return pos.y - WavesDetail(pos); }\n"
"\n"
"vec3 OceanNormal( vec3 pos )\n"
"{\n"
"    vec3 norm;\n"
"    vec2 d = vec2(.01 * length(pos), 0);\n"
"    norm.x = OceanDistanceFieldDetail(pos + d.xyy) - OceanDistanceFieldDetail(pos - d.xyy);\n"
"    norm.y = OceanDistanceFieldDetail(pos + d.yxy) - OceanDistanceFieldDetail(pos - d.yxy);\n"
"    norm.z = OceanDistanceFieldDetail(pos + d.yyx) - OceanDistanceFieldDetail(pos - d.yyx);\n"
"    return normalize(norm);\n"
"}\n"
"\n"
"float TraceOcean( vec3 pos, vec3 ray )\n"
"{\n"
"    float h = 1.0;\n"
"    float t = 0.0;\n"
"    for (int i=0; i<100; i++)\n"
"    {\n"
"        if (h < .01 || t > 100.0) break;\n"
"        h = OceanDistanceField(pos + t * ray);\n"
"        t += h;\n"
"    }\n"
"    if (h > .1) return 0.0;\n"
"    return t;\n"
"}\n"
"\n"
"vec3 ShadeOcean( vec3 pos, vec3 ray, in vec2 fragCoord )\n"
"{\n"
"    vec3 norm = OceanNormal(pos);\n"
"    float ndotr = dot(ray, norm);\n"
"    float fresnel = pow(1.0 - abs(ndotr), 5.0);\n"
"    vec3 reflectedRay = ray - 2.0 * norm * ndotr;\n"
"    vec3 refractedRay = ray + (-cos(1.33 * acos(-ndotr)) - ndotr) * norm;\n"
"    refractedRay = normalize(refractedRay);\n"
"    const float crackFudge = .0;\n"
"    vec3 reflection = Sky(reflectedRay);\n"
"    float t = TraceBoat(pos - crackFudge * reflectedRay, reflectedRay);\n"
"    if (t > 0.0) reflection = ShadeBoat(pos + (t - crackFudge) * reflectedRay, reflectedRay);\n"
"    t = TraceBoat(pos - crackFudge * refractedRay, refractedRay);\n"
"    vec3 col = vec3(0, .04, .04);\n"
"    if (t > 0.0) col = mix(col, ShadeBoat(pos + (t - crackFudge) * refractedRay, refractedRay), exp(-t));\n"
"    col = mix(col, reflection, fresnel);\n"
"    col = mix(col, vec3(1), WaveCrests(pos, fragCoord));\n"
"    return col;\n"
"}\n"
"\n"
"void mainImage( out vec4 fragColor, in vec2 fragCoord )\n"
"{\n"
"    ComputeBoatTransform();\n"
"    vec2 camRot = vec2(.5, .5) + vec2(-.35, 4.5) * (iMouse.yx / iResolution.yx);\n"
"    vec3 pos, ray;\n"
"    CamPolar(pos, ray, vec3(0), camRot, 3.0, 1.0, fragCoord);\n"
"    float to = TraceOcean(pos, ray);\n"
"    float tb = TraceBoat(pos, ray);\n"
"    vec3 result;\n"
"    if (to > 0.0 && (to < tb || tb == 0.0))\n"
"        result = ShadeOcean(pos + ray * to, ray, fragCoord);\n"
"    else if (tb > 0.0)\n"
"        result = ShadeBoat(pos + ray * tb, ray);\n"
"    else\n"
"        result = Sky(ray);\n"
"    result *= 1.1 * smoothstep(.35, 1.0, localRay.z);\n"
"    fragColor = vec4(ToGamma(result), 1.0);\n"
"}\n"
"\n"
"void main()\n"
"{\n"
"    vec2 fragCoord = vUV * iResolution.xy;\n"
"    vec4 col;\n"
"    mainImage(col, fragCoord);\n"
"    FragColor = col;\n"
"}\n";

static void checkShaderCompile(GLuint shader, const char* name) {
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
        char* log = (char*)malloc((len + 1) * sizeof(char));
        if (log) {
            glGetShaderInfoLog(shader, len, NULL, log);
            fprintf(stderr, "Shader compile error (%s):\n%s\n", name, log);
            free(log);
        } else {
            fprintf(stderr, "Shader compile error (%s) and failed to allocate log buffer\n", name);
        }
        exit(1);
    }
}

static void checkProgramLink(GLuint prog) {
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
        char* log = (char*)malloc((len + 1) * sizeof(char));
        if (log) {
            glGetProgramInfoLog(prog, len, NULL, log);
            fprintf(stderr, "Program link error:\n%s\n", log);
            free(log);
        } else {
            fprintf(stderr, "Program link error and failed to allocate log buffer\n");
        }
        exit(1);
    }
}

static double now_seconds()
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec * 1e-6;
}

int main(int argc, char** argv)
{
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL_Init error: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);

    const int WIDTH = 1280;
    const int HEIGHT = 720;
    SDL_Window* window = SDL_CreateWindow("Ocean Shader - SDL2 OpenGL (C)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        WIDTH, HEIGHT, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow error: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_GLContext glctx = SDL_GL_CreateContext(window);
    if (!glctx) {
        fprintf(stderr, "SDL_GL_CreateContext error: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    glewExperimental = GL_TRUE;
    GLenum glewErr = glewInit();
    if (glewErr != GLEW_OK) {
        fprintf(stderr, "glewInit error: %s\n", glewGetErrorString(glewErr));
        SDL_GL_DeleteContext(glctx);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    glGetError(); // clear possible GL_INVALID_ENUM

    // Compile shaders
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vertexShaderSrc, NULL);
    glCompileShader(vs);
    checkShaderCompile(vs, "vertex");

    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fragmentShaderSrc, NULL);
    glCompileShader(fs);
    checkShaderCompile(fs, "fragment");

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    checkProgramLink(prog);

    glDeleteShader(vs);
    glDeleteShader(fs);

    // Fullscreen quad
    float verts[] = {
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 1.0f
    };
    unsigned int idx[] = { 0,1,2, 2,3,0 };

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

    // Create 256x256 noise texture
    const int TEX_SIZE = 256;
    unsigned char* tex = (unsigned char*)malloc(TEX_SIZE * TEX_SIZE * 4);
    if (!tex) {
        fprintf(stderr, "Failed to allocate texture memory\n");
        exit(1);
    }
    srand((unsigned)time(NULL));
    for (int y=0;y<TEX_SIZE;y++){
        for (int x=0;x<TEX_SIZE;x++){
            int i = (y*TEX_SIZE + x) * 4;
            tex[i+0] = (unsigned char)(rand() & 0xFF);
            tex[i+1] = (unsigned char)(rand() & 0xFF);
            tex[i+2] = (unsigned char)(rand() & 0xFF);
            tex[i+3] = 255;
        }
    }

    GLuint texId;
    glGenTextures(1, &texId);
    glBindTexture(GL_TEXTURE_2D, texId);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, TEX_SIZE, TEX_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);

    free(tex);

    GLint loc_iResolution = glGetUniformLocation(prog, "iResolution");
    GLint loc_iTime = glGetUniformLocation(prog, "iTime");
    GLint loc_iMouse = glGetUniformLocation(prog, "iMouse");
    GLint loc_iChannel0 = glGetUniformLocation(prog, "iChannel0");

    double tStart = now_seconds();

    int running = 1;
    SDL_Event ev;
    int winW = WIDTH, winH = HEIGHT;
    float mouseX = 0.0f, mouseY = 0.0f;
    int mouseDown = 0;

    glUseProgram(prog);
    glUniform1i(loc_iChannel0, 0);
    glUseProgram(0);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glViewport(0,0,winW,winH);

    while (running) {
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
            else if (ev.type == SDL_WINDOWEVENT) {
                if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    winW = ev.window.data1;
                    winH = ev.window.data2;
                    glViewport(0,0,winW,winH);
                }
            } else if (ev.type == SDL_MOUSEMOTION) {
                mouseX = (float)ev.motion.x;
                mouseY = (float)(winH - ev.motion.y);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN) {
                if (ev.button.button == SDL_BUTTON_LEFT) mouseDown = 1;
            } else if (ev.type == SDL_MOUSEBUTTONUP) {
                if (ev.button.button == SDL_BUTTON_LEFT) mouseDown = 0;
            } else if (ev.type == SDL_KEYDOWN) {
                if (ev.key.keysym.sym == SDLK_ESCAPE) running = 0;
            }
        }

        double t = now_seconds() - tStart;

        glClearColor(0.0f,0.0f,0.0f,1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(prog);

        glUniform3f(loc_iResolution, (float)winW, (float)winH, 1.0f);
        glUniform1f(loc_iTime, (float)t);
        glUniform4f(loc_iMouse, mouseX, mouseY, mouseDown ? mouseX : 0.0f, mouseDown ? mouseY : 0.0f);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texId);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glBindTexture(GL_TEXTURE_2D, 0);
        glUseProgram(0);

        SDL_GL_SwapWindow(window);
        SDL_Delay(1);
    }

    glDeleteTextures(1, &texId);
    glDeleteProgram(prog);
    glDeleteBuffers(1, &vbo);
    glDeleteBuffers(1, &ebo);
    glDeleteVertexArrays(1, &vao);

    SDL_GL_DeleteContext(glctx);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
