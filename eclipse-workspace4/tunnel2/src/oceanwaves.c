// evilryu_sdl.c
// Compile: gcc -std=c11 -O2 -o evilryu_sdl evilryu_sdl.c -lSDL2 -lGLEW -lGL -lm

#include <SDL2/SDL.h>
#include <GL/glew.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

static const int WIN_W_DEFAULT = 1280;
static const int WIN_H_DEFAULT = 720;

static const char *vertex_src =
"#version 330 core\n"
"layout(location=0) in vec2 aPos;\n"
"layout(location=1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main() {\n"
"    vUV = aUV;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char *fragment_src =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel1;\n"
"\n#define PI 3.1415926535898\n"
"float matid = 0.0;\n"
"float tdist = 0.0;\n"
"\nvec3 hash(float n)\n{ \n    return fract(sin(vec3(n,n+1.0,n+2.0))*vec3(43758.5453123, 22578.1459123, 19642.3490423)); \n}\n\nfloat box(vec3 p, vec3 b)\n{\n    vec3 d = abs(p) - b;\n    return min(max(d.x,max(d.y,d.z)),0.0) + length(max(d,0.0));\n}\n\nfloat infi_box(vec3 p, vec2 b)\n{\n    vec2 d = abs(p.xy) - b;\n    return min(max(d.x, d.y), 0.0) + length(max(d,0.0));\n}\n\nvec3 path(float p)\n{\n    return vec3(sin(p*0.05)*cos(p*0.025)*18.0, 0.0, 0.0);\n}\n\nfloat infi_cylinder(vec3 p, vec2 h)\n{\n    p.yz = p.zy;\n    float d = abs(length(p.xz)-h.x);\n    return min(d,0.0)+max(d,0.0);\n}\n\nfloat cylinder(vec3 p, vec2 h)\n{\n    p.yz = p.zy;\n    vec2 d = abs(vec2(length(p.xz),p.y)) - h;\n    return min(max(d.x,d.y),0.0) + length(max(d,0.0));\n}\n\nvec3 map(vec3 pos)\n{\n    vec3 p = pos - path(pos.z);\n    float d = 2.0 - length(p.xy);\n    float d0 = length(vec3(p.x,-0.5,p.z)-p);\n    float d1 = length(vec3(p.x,1.2,p.z)-p);\n    float d2 = cylinder(vec3(abs(p.x)-1.6,p.y-1.15,mod(p.z,2.0)-1.0), vec2(0.06,0.2));\n    float d3 = infi_box(vec3(abs(p.x)-1.8,p.y+0.5,p.z), vec2(0.5,0.03));\n    float d4 = infi_box(vec3(abs(p.x)-1.3,p.y+0.5,p.z), vec2(0.015,0.04));\n    float d5 = box(vec3(abs(p.x)-1.99,p.y+0.2,mod(p.z,8.0)-4.0), vec3(0.02,0.02,0.02));\n\n    matid = 0.0;\n    if(d0 < d){ d = d0; matid = 1.0; }\n    if(d1 < d){ d = d1; matid = 2.0; }\n    if(d2 < d){ d = d2; matid = 3.0; }\n    if(d3 < d){ d = d3; matid = 1.0; }\n    if(d4 < d){ d = d4; matid = 1.0; }\n    if(d5 < d){ d = d5; matid = 4.0; }\n\n    return vec3(d);\n}\n\nvec3 get_normal(vec3 p) {\n    const vec2 e = vec2(0.002, 0);\n    return normalize(vec3(map(p + e.xyy).x - map(p - e.xyy).x,\n                          map(p + e.yxy).x - map(p - e.yxy).x,\n                          map(p + e.yyx).x - map(p - e.yyx).x));\n}\n\nfloat get_ao(vec3 p, vec3 n)\n{\n    float r = 0.0, w = 1.0, d;\n    for(float i=1.0; i<6.1; i++)\n    {\n        d = i/5.0;\n        r += w*(d - map(p + n*d).x);\n        w *= 0.5;\n    }\n    return 1.0 - clamp(r, 0.0, 1.0);\n}\n\nfloat intersect(vec3 ro, vec3 rd)\n{\n    vec3 res;\n    float t = 0.01;\n    for(int i = 0; i < 128; ++i)\n    {\n        vec3 p = ro + rd * t;\n        res = map(p);\n        if(res.x < 0.005 * t || res.x > 20.0)\n            break;\n        t += res.x;\n        tdist = t;\n    }\n    if(res.x > 20.0) t = -1.0;\n    return t;\n}\n\nvec4 texcube( sampler2D sam, in vec3 p, in vec3 n )\n{\n    vec4 x = texture( sam, p.yz );\n    vec4 y = texture( sam, p.zx );\n    vec4 z = texture( sam, p.xy );\n    return x*abs(n.x) + y*abs(n.y) + z*abs(n.z);\n}\n\nvec3 lighting(vec3 rd, vec3 ro, vec3 lp0, vec3 pos, vec3 n)\n{\n    vec3 p = pos - path(pos.z);\n    float r = sqrt(p.x*p.x + p.y*p.y);\n    float a = atan(p.y, p.x);\n    vec2 uv = vec2(p.z*0.1, a*0.1);\n    vec3 mate = vec3(1.0);\n    if(matid < 0.9)\n        mate = (0.35 + 3.5*pow(p.y,5.0)) * texture(iChannel0, uv).xxx;\n    else if(matid < 1.9 || matid < 2.9)\n    {\n        mate = 0.5 * texcube(iChannel1, p, n).xxx;\n    }\n    else if(matid < 3.9)\n        mate = 10.0 * vec3(0.7,0.8,1.2);\n    else if(matid < 4.9)\n        mate = 10.0 * vec3(1.0,1.0,0.1);\n\n    if(p.y < 0.5)\n    {\n        mate += (1.0 - smoothstep(0.05,0.06,abs(abs(p.x)-1.1))) * vec3(1.0);\n        mate = mix(mate, vec3(1.0), floor(fract(p.z*0.5)+0.5) * (1.0 - smoothstep(0.04,0.05,abs(p.x)-0.001)));\n    }\n\n    if(matid > 1.9 && matid < 2.9)\n        mate += 0.5 * smoothstep(0.8,1.5,abs(p.x));\n\n    vec3 ld0 = normalize(lp0 - pos);\n    float dif = max(0.0, dot(n, ld0));\n    float spe = max(0.0, pow(clamp(dot(ld0, reflect(rd, n)), 0.0, 1.0), 20.0));\n    float ao = get_ao(pos, n);\n    vec3 lin = 4.0 * vec3(0.1, 0.5, 1.0) * dif * ao * ao;\n    lin += 2.5 * vec3(1.0) * spe;\n    lin = lin * 0.2 * mate;\n    return lin;\n}\n\nvec3 shade(vec3 ro, vec3 rd, vec3 l0_pos)\n{\n    vec3 col = rd;\n    float res = intersect(ro, rd);\n    if(res > -0.5)\n    {\n        vec3 pos = ro + rd * res;\n        vec3 n = get_normal(pos);\n        col = lighting(rd, ro, l0_pos, pos, n);\n    }\n    return col;\n}\n\nvoid mainImage( out vec4 fragColor, in vec2 fragCoord )\n{\n    vec2 uv = (fragCoord.xy - iResolution.xy * 0.5) / iResolution.xy;\n    uv.x *= iResolution.x / iResolution.y;\n    float velocity = 8.0;\n    float fov = PI / 3.0;\n    vec3 look_at = vec3(0.0, 0.0, iTime * velocity);\n    vec3 ro = look_at + vec3(0.0, 0.0, -0.5);\n    vec3 l0_pos = ro + vec3(0.0, 0.0, 2.0);\n    look_at += path(look_at.z);\n    ro += path(ro.z);\n    l0_pos += path(l0_pos.z);\n    vec3 forward = normalize(look_at - ro);\n    vec3 right = normalize(cross(forward, vec3(0.0, 1.0, 0.0)));\n    vec3 up = cross(right, forward);\n    vec3 rd = normalize(uv.x * right + uv.y * up + fov * forward);\n    vec3 col = shade(ro, rd, l0_pos);\n    col = mix(col, 0.15 * vec3(0.4,0.75,1.0), 1.0 - exp(-0.002 * tdist * tdist));\n    fragColor = vec4(col, tdist);\n}\n\nvoid main() {\n    vec2 fragCoord = gl_FragCoord.xy;\n    vec4 outc;\n    mainImage(outc, fragCoord);\n    FragColor = outc;\n}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "Shader compile error:\n%s\n", log);
        exit(1);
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
        char log[4096];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "Program link error:\n%s\n", log);
        exit(1);
    }
    return p;
}

static GLuint make_noise_tex(int w, int h) {
    unsigned char *data = malloc(w*h*4);
    srand((unsigned)time(NULL));
    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            int i = (y*w + x)*4;
            data[i+0] = rand() & 255;
            data[i+1] = rand() & 255;
            data[i+2] = rand() & 255;
            data[i+3] = 255;
        }
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
    return tex;
}

static GLuint make_lookup_tex(int w, int h) {
    unsigned char *data = malloc(w*h*4);
    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            int i = (y*w + x)*4;
            float u = (float)x / (w-1);
            float v = (float)y / (h-1);
            data[i+0] = (unsigned char)(255.0 * u);
            data[i+1] = (unsigned char)(255.0 * v);
            data[i+2] = (unsigned char)(255.0 * (0.5 + 0.5*u));
            data[i+3] = 255;
        }
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
    return tex;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if(SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    int winw = WIN_W_DEFAULT, winh = WIN_H_DEFAULT;
    SDL_Window *win = SDL_CreateWindow("evilryu raymarch (SDL2 + GLEW)",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       winw, winh, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if(!win) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if(!ctx) {
        fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    glewExperimental = GL_TRUE;
    if(glewInit() != GLEW_OK) {
        fprintf(stderr, "glewInit failed\n");
        SDL_GL_DeleteContext(ctx);
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    // Build shaders
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_src);
    GLuint prog = link_program(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);

    // Fullscreen quad
    float verts[] = {
        // pos.xy   uv.xy
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 1.0f
    };
    unsigned int idx[] = {0,1,2, 2,3,0};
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

    // Create textures
    GLuint tex0 = make_noise_tex(128, 128); // iChannel0
    GLuint tex1 = make_lookup_tex(256, 256); // iChannel1

    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "iChannel0"), 0);
    glUniform1i(glGetUniformLocation(prog, "iChannel1"), 1);
    glUseProgram(0);

    int running = 1;
    Uint64 start = SDL_GetPerformanceCounter();
    SDL_Event ev;

    glDisable(GL_DEPTH_TEST);

    while(running) {
        while(SDL_PollEvent(&ev)) {
            if(ev.type == SDL_QUIT) running = 0;
            if(ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                winw = ev.window.data1;
                winh = ev.window.data2;
                glViewport(0,0,winw,winh);
            }
            if(ev.type == SDL_KEYDOWN) {
                if(ev.key.keysym.sym == SDLK_ESCAPE) running = 0;
            }
        }

        Uint64 now = SDL_GetPerformanceCounter();
        double elapsed = (double)(now - start) / (double)SDL_GetPerformanceFrequency();
        float iTime = (float)elapsed;

        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(prog);
        // bind textures
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex1);

        // uniforms
        GLint locRes = glGetUniformLocation(prog, "iResolution");
        GLint locTime = glGetUniformLocation(prog, "iTime");
        glUniform2f(locRes, (float)winw, (float)winh);
        glUniform1f(locTime, iTime);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glUseProgram(0);

        SDL_GL_SwapWindow(win);
        SDL_Delay(1); // small sleep to be cooperative
    }

    // cleanup
    glDeleteTextures(1, &tex0);
    glDeleteTextures(1, &tex1);
    glDeleteProgram(prog);
    glDeleteBuffers(1, &vbo);
    glDeleteBuffers(1, &ebo);
    glDeleteVertexArrays(1, &vao);

    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
