// tunnel.c
// Amalgamated GLUT + GLEW program with Buffer A raymarch and Motion Blur postprocess.
// This file adapts to freeglut when available; otherwise it falls back to classic GLUT.
// Compile (with freeglut): gcc -std=c11 -O2 -o tunnel tunnel.c -lGL -lGLEW -lfreeglut -lm
// Compile (with classic GLUT): gcc -std=c11 -O2 -o tunnel tunnel.c -lGL -lGLEW -lglut -lm

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <GL/gl.h>
#if defined(__has_include)
  #if __has_include(<GL/freeglut.h>)
    #include <GL/freeglut.h>
    #define HAVE_FREEGLUT 1
  #else
    #include <GL/glut.h>
    #define HAVE_FREEGLUT 0
  #endif
#else
  /* Fallback: try freeglut first, then classic glut */
  #include <GL/glut.h>
  #define HAVE_FREEGLUT 0
#endif

#include <GL/glew.h>

/* Window size */
static int WIN_W = 1280;
static int WIN_H = 720;

/* GL objects */
static GLuint quadVAO = 0;
static GLuint progA = 0; /* Buffer A program */
static GLuint progM = 0; /* Motion blur program */
static GLuint texNoise = 0;
static GLuint texLookup = 0;
static GLuint sceneFBO = 0;
static GLuint sceneTex = 0;
static double start_time = 0.0;

/* ---------- Fullscreen quad ---------- */
static void create_fullscreen_quad() {
    if (quadVAO) return;
    float verts[] = {
        // pos.xy   uv.xy
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 1.0f
    };
    unsigned int idx[] = {0,1,2, 2,3,0};
    GLuint VBO, EBO;
    glGenVertexArrays(1, &quadVAO);
    glGenBuffers(1, &VBO);
    glGenBuffers(1, &EBO);
    glBindVertexArray(quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, EBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
    glBindVertexArray(0);
}

/* ---------- Shader utilities ---------- */
static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[8192];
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
    if (!ok) {
        char log[8192];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "Program link error:\n%s\n", log);
        exit(1);
    }
    return p;
}

/* ---------- Procedural textures ---------- */
static GLuint make_noise_tex(int w, int h) {
    unsigned char *data = malloc(w*h*4);
    if (!data) { fprintf(stderr, "Out of memory\n"); exit(1); }
    srand((unsigned)time(NULL));
    for (int y=0;y<h;y++){
        for (int x=0;x<w;x++){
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
    if (!data) { fprintf(stderr, "Out of memory\n"); exit(1); }
    for (int y=0;y<h;y++){
        for (int x=0;x<w;x++){
            int i = (y*w + x)*4;
            float u = (float)x / (w-1);
            float v = (float)y / (h-1);
            data[i+0] = (unsigned char)(255.0f * u);
            data[i+1] = (unsigned char)(255.0f * v);
            data[i+2] = (unsigned char)(255.0f * (0.5f + 0.5f*u));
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

/* ---------- Scene FBO ---------- */
static void create_scene_fbo(int w, int h) {
    if (sceneFBO) {
        glDeleteFramebuffers(1, &sceneFBO);
        glDeleteTextures(1, &sceneTex);
        sceneFBO = 0; sceneTex = 0;
    }
    glGenFramebuffers(1, &sceneFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, sceneFBO);
    glGenTextures(1, &sceneTex);
    glBindTexture(GL_TEXTURE_2D, sceneTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, w, h, 0, GL_RGBA, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneTex, 0);
    GLenum db[1] = {GL_COLOR_ATTACHMENT0};
    glDrawBuffers(1, db);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "FBO not complete\n");
        exit(1);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

/* ---------- GLSL sources ---------- */
/* Vertex shader (fullscreen) */
static const char *vertex_src =
"#version 330 core\n"
"layout(location=0) in vec2 aPos;\n"
"layout(location=1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main(){ vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

/* Buffer A fragment shader (adapted) */
static const char *bufferA_frag =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel1;\n"
"#define PI 3.1415926535898\n"
"float matid = 0.0;\n"
"float tdist = 0.0;\n"
"vec3 hash(float n){ return fract(sin(vec3(n,n+1.0,n+2.0))*vec3(43758.5453123,22578.1459123,19642.3490423)); }\n"
"float box(vec3 p, vec3 b){ vec3 d = abs(p)-b; return min(max(d.x,max(d.y,d.z)),0.0)+length(max(d,0.0)); }\n"
"float infi_box(vec3 p, vec2 b){ vec2 d = abs(p.xy)-b; return min(max(d.x,d.y),0.0)+length(max(d,0.0)); }\n"
"vec3 path(float p){ return vec3(sin(p*0.05)*cos(p*0.025)*18.0,0.0,0.0); }\n"
"float infi_cylinder(vec3 p, vec2 h){ p.yz=p.zy; float d = abs(length(p.xz)-h.x); return min(d,0.0)+max(d,0.0); }\n"
"float cylinder(vec3 p, vec2 h){ p.yz=p.zy; vec2 d = abs(vec2(length(p.xz),p.y)) - h; return min(max(d.x,d.y),0.0)+length(max(d,0.0)); }\n"
"vec3 map(vec3 pos){ vec3 p = pos - path(pos.z); float d = 2.0 - length(p.xy); float d0 = length(vec3(p.x,-0.5,p.z)-p); float d1 = length(vec3(p.x,1.2,p.z)-p); float d2 = cylinder(vec3(abs(p.x)-1.6,p.y-1.15,mod(p.z,2.0)-1.0), vec2(0.06,0.2)); float d3 = infi_box(vec3(abs(p.x)-1.8,p.y+0.5,p.z), vec2(0.5,0.03)); float d4 = infi_box(vec3(abs(p.x)-1.3,p.y+0.5,p.z), vec2(0.015,0.04)); float d5 = box(vec3(abs(p.x)-1.99,p.y+0.2,mod(p.z,8.0)-4.0), vec3(0.02,0.02,0.02)); matid = 0.0; if(d0 < d){ d=d0; matid=1.0; } if(d1 < d){ d=d1; matid=2.0; } if(d2 < d){ d=d2; matid=3.0; } if(d3 < d){ d=d3; matid=1.0; } if(d4 < d){ d=d4; matid=1.0; } if(d5 < d){ d=d5; matid=4.0; } return vec3(d); }\n"
"vec3 get_normal(vec3 p){ const vec2 e = vec2(0.002,0); return normalize(vec3(map(p+e.xyy).x-map(p-e.xyy).x, map(p+e.yxy).x-map(p-e.yxy).x, map(p+e.yyx).x-map(p-e.yyx).x)); }\n"
"float get_ao(vec3 p, vec3 n){ float r=0.0,w=1.0,d; for(float i=1.0;i<6.1;i++){ d=i/5.0; r+=w*(d-map(p+n*d).x); w*=0.5; } return 1.0-clamp(r,0.0,1.0); }\n"
"float intersect(vec3 ro, vec3 rd){ vec3 res; float t=0.01; for(int i=0;i<128;i++){ vec3 p = ro + rd * t; res = map(p); if(res.x < 0.005 * t || res.x > 20.0) break; t += res.x; tdist = t; } if(res.x > 20.0) t = -1.0; return t; }\n"
"vec4 texcube(sampler2D sam, in vec3 p, in vec3 n){ vec4 x = texture(sam, p.yz); vec4 y = texture(sam, p.zx); vec4 z = texture(sam, p.xy); return x*abs(n.x)+y*abs(n.y)+z*abs(n.z); }\n"
"vec3 lighting(vec3 rd, vec3 ro, vec3 lp0, vec3 pos, vec3 n){ vec3 p = pos - path(pos.z); float r = sqrt(p.x*p.x + p.y*p.y); float a = atan(p.y, p.x); vec2 uv = vec2(p.z*0.1, a*0.1); vec3 mate = vec3(1.0); if(matid < 0.9) mate = (0.35 + 3.5*pow(p.y,5.0)) * texture(iChannel0, uv).xxx; else if(matid < 1.9 || matid < 2.9) mate = 0.5 * texcube(iChannel1, p, n).xxx; else if(matid < 3.9) mate = 10.0 * vec3(0.7,0.8,1.2); else if(matid < 4.9) mate = 10.0 * vec3(1.0,1.0,0.1); if(p.y < 0.5){ mate += (1.0 - smoothstep(0.05,0.06,abs(abs(p.x)-1.1))) * vec3(1.0); mate = mix(mate, vec3(1.0), floor(fract(p.z*0.5)+0.5) * (1.0 - smoothstep(0.04,0.05,abs(p.x)-0.001))); } if(matid > 1.9 && matid < 2.9) mate += 0.5 * smoothstep(0.8,1.5,abs(p.x)); vec3 ld0 = normalize(lp0 - pos); float dif = max(0.0, dot(n, ld0)); float spe = max(0.0, pow(clamp(dot(ld0, reflect(rd, n)), 0.0, 1.0), 20.0)); float ao = get_ao(pos, n); vec3 lin = 4.0 * vec3(0.1,0.5,1.0) * dif * ao * ao; lin += 2.5 * vec3(1.0) * spe; lin = lin * 0.2 * mate; return lin; }\n"
"vec3 shade(vec3 ro, vec3 rd, vec3 l0_pos){ vec3 col = rd; float res = intersect(ro, rd); if(res > -0.5){ vec3 pos = ro + rd * res; vec3 n = get_normal(pos); col = lighting(rd, ro, l0_pos, pos, n); } return col; }\n"
"void mainImage(out vec4 fragColor, in vec2 fragCoord){ vec2 uv = (fragCoord.xy - iResolution.xy * 0.5) / iResolution.xy; uv.x *= iResolution.x / iResolution.y; float velocity = 8.0; float fov = PI / 3.0; vec3 look_at = vec3(0.0, 0.0, iTime * velocity); vec3 ro = look_at + vec3(0.0, 0.0, -0.5); vec3 l0_pos = ro + vec3(0.0, 0.0, 2.0); look_at += path(look_at.z); ro += path(ro.z); l0_pos += path(l0_pos.z); vec3 forward = normalize(look_at - ro); vec3 right = normalize(cross(forward, vec3(0.0,1.0,0.0))); vec3 up = cross(right, forward); vec3 rd = normalize(uv.x * right + uv.y * up + fov * forward); vec3 col = shade(ro, rd, l0_pos); col = mix(col, 0.15 * vec3(0.4,0.75,1.0), 1.0 - exp(-0.002 * tdist * tdist)); fragColor = vec4(col, tdist); }\n"
"void main(){ vec2 fragCoord = gl_FragCoord.xy; vec4 outc; mainImage(outc, fragCoord); FragColor = outc; }\n";

/* Motion blur fragment shader */
static const char *motion_frag =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel2;\n"
"vec2 totex(vec2 p){ p.x = p.x * iResolution.y / iResolution.x + 0.5; p.y += 0.5; return p; }\n"
"vec3 sample_color(vec2 p){ return texture(iChannel2, totex(p)).xyz; }\n"
"void mainImage(out vec4 fragColor, in vec2 fragCoord){ vec2 uv = fragCoord.xy / iResolution.xy; vec2 p = (fragCoord.xy - iResolution.xy * 0.5) / iResolution.yy; if(abs(p.y) > 0.41){ fragColor = vec4(0.0,0.0,0.0,1.0); return; } vec4 fb = texture(iChannel2, uv); float amp = 1.0 / fb.w * 0.1; vec4 noise = texture(iChannel0, (fragCoord + floor(iTime * vec2(12.0,56.0))) / 64.0); vec3 col = vec3(0.0); col += sample_color(p * ((noise.x + 2.0) * amp + 1.0)); col += sample_color(p * ((noise.y + 1.0) * amp + 1.0)); col += sample_color(p * ((noise.z + 0.0) * amp + 1.0)); col += sample_color(p * ((noise.w - 1.0) * amp + 1.0)); col += sample_color(p * ((noise.x - 2.0) * amp + 1.0)); col *= 0.2; col.y *= 1.2; col = pow(clamp(col, 0.0, 1.0), vec3(0.45)); col = mix(col, vec3(dot(col, vec3(0.33))), -0.5); fragColor = vec4(col, 1.0); }\n"
"void main(){ vec2 fragCoord = gl_FragCoord.xy; vec4 outc; mainImage(outc, fragCoord); FragColor = outc; }\n";

/* ---------- Initialization ---------- */
static void init_gl() {
    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        fprintf(stderr, "glewInit failed\n");
        exit(1);
    }
    create_fullscreen_quad();

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_src);
    GLuint fsA = compile_shader(GL_FRAGMENT_SHADER, bufferA_frag);
    progA = link_program(vs, fsA);
    GLuint fsM = compile_shader(GL_FRAGMENT_SHADER, motion_frag);
    progM = link_program(vs, fsM);
    glDeleteShader(fsA);
    glDeleteShader(fsM);
    glDeleteShader(vs);

    texNoise = make_noise_tex(128,128);
    texLookup = make_lookup_tex(256,256);
    create_scene_fbo(WIN_W, WIN_H);

    /* set sampler bindings */
    glUseProgram(progA);
    glUniform1i(glGetUniformLocation(progA, "iChannel0"), 0);
    glUniform1i(glGetUniformLocation(progA, "iChannel1"), 1);
    glUseProgram(progM);
    glUniform1i(glGetUniformLocation(progM, "iChannel0"), 0);
    glUniform1i(glGetUniformLocation(progM, "iChannel2"), 2);
    glUseProgram(0);

    glDisable(GL_DEPTH_TEST);
}

/* ---------- Render loop ---------- */
static void display(void) {
    double now = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
    float iTime = (float)(now - start_time);

    int winw = WIN_W, winh = WIN_H;

    /* 1) Render Buffer A into FBO */
    glBindFramebuffer(GL_FRAMEBUFFER, sceneFBO);
    glViewport(0,0,winw,winh);
    glClearColor(0,0,0,0);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(progA);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texNoise); /* iChannel0 */
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, texLookup); /* iChannel1 */
    glUniform2f(glGetUniformLocation(progA, "iResolution"), (float)winw, (float)winh);
    glUniform1f(glGetUniformLocation(progA, "iTime"), iTime);
    glBindVertexArray(quadVAO);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
    glBindVertexArray(0);
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /* 2) Motion blur pass to screen */
    glViewport(0,0,winw,winh);
    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(progM);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texNoise); /* noise */
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, sceneTex); /* scene as iChannel2 */
    glUniform2f(glGetUniformLocation(progM, "iResolution"), (float)winw, (float)winh);
    glUniform1f(glGetUniformLocation(progM, "iTime"), iTime);
    glBindVertexArray(quadVAO);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
    glBindVertexArray(0);
    glUseProgram(0);

    glutSwapBuffers();
    glutPostRedisplay();
}

/* ---------- Window / input callbacks ---------- */
static void reshape(int w, int h) {
    WIN_W = w; WIN_H = h;
    glViewport(0,0,w,h);
    create_scene_fbo(w,h);
}

static void keyboard(unsigned char key, int x, int y) {
    (void)x; (void)y;
    if (key == 27) { /* ESC */
#if HAVE_FREEGLUT
        /* freeglut supports leaving the main loop cleanly */
        glutLeaveMainLoop();
#else
        /* classic GLUT: exit immediately */
        exit(0);
#endif
    }
}

/* ---------- Main ---------- */
int main(int argc, char **argv) {
    glutInit(&argc, argv);

#if HAVE_FREEGLUT
    /* Request an OpenGL 3.3 core profile if freeglut is available */
    glutInitContextVersion(3,3);
    glutInitContextProfile(GLUT_CORE_PROFILE);
#endif

    glutInitDisplayMode(GLUT_DOUBLE | GLUT_RGBA);
    glutInitWindowSize(WIN_W, WIN_H);
    glutCreateWindow("evilryu + motion blur (GLUT + GLEW)");

    start_time = glutGet(GLUT_ELAPSED_TIME) / 1000.0;

    init_gl();

    glutDisplayFunc(display);
    glutReshapeFunc(reshape);
    glutKeyboardFunc(keyboard);

    /* Enter main loop */
#if HAVE_FREEGLUT
    /* freeglut supports glutMainLoopEvent and glutLeaveMainLoop; use standard main loop */
    glutMainLoop();
#else
    /* classic GLUT: glutMainLoop does not return */
    glutMainLoop();
#endif

    /* Cleanup (not normally reached with GLUT) */
    if (sceneFBO) glDeleteFramebuffers(1, &sceneFBO);
    if (sceneTex) glDeleteTextures(1, &sceneTex);
    if (texNoise) glDeleteTextures(1, &texNoise);
    if (texLookup) glDeleteTextures(1, &texLookup);
    if (quadVAO) glDeleteVertexArrays(1, &quadVAO);
    if (progA) glDeleteProgram(progA);
    if (progM) glDeleteProgram(progM);

    return 0;
}
