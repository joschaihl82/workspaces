// main.c
// Single-file SDL2 + GLEW + OpenGL program embedding the raymarch shader.
// Optimized with render-to-FBO scaling and runtime quality presets.
// Pure C (no C++ features).
//
// Compile (Linux/macOS):
//   gcc main.c -o shader_app -lSDL2 -lGLEW -lGL -lm
//
// Controls:
//   1 = High quality, 2 = Medium (default), 3 = Low quality
//   Esc = quit

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <SDL2/SDL.h>
#include <GL/glew.h>

/* Vertex shader (simple fullscreen quad) */
static const char *vertex_shader_src =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"layout(location = 1) in vec2 aTex;\n"
"out vec2 vTex;\n"
"void main() {\n"
"    vTex = aTex;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

/* Shader header format (only the macros are formatted) */
static const char *fragment_header_fmt =
"#version 330 core\n"
"precision highp float;\n"
"uniform sampler2D iChannel0;\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"in vec2 vTex;\n"
"out vec4 FragColor;\n"
"#define M_PI 3.14159265358979323846\n"
"#define MARCHSTEPS %d\n"
"#define MARCHSTEPSREFLECTION %d\n"
"#define SHADOW_STEPS %d\n"
"#define OCC_STEPS %d\n"
"#define PRECIS %f\n"
"#define BUMPMAP\n"
"#define SPHERE\n"
"#define time iTime\n"
"#define stime2 sin(time*2.)\n"
"#define ctime2 cos(time*2.)\n";

/* Shader body (no printf-format tokens) */
static const char *fragment_body =
"const vec2 dropPosition = vec2(1.05,2.1);\n"
"const vec3 backgroundColor = vec3(0.9,0.5,0.2);\n"
"float hash( float n ) { return fract(sin(n)*43758.5453123); }\n"
"float noise( in vec2 x ) { vec2 p = floor(x); vec2 f = fract(x); f = f*f*(3.0-2.0*f); float n = p.x + p.y*157.0; return mix(mix( hash(n+0.0), hash(n+1.0), f.x), mix(hash(n+157.0), hash(n+158.0), f.x), f.y); }\n"
"const mat2 m2 = mat2(0.80, -0.60, 0.60, 0.80);\n"
"float fbm( vec2 p ) { float f=0.; f+=0.5*noise(p); p=m2*p*2.02; f+=0.25*noise(p); p=m2*p*2.03; f+=0.125*noise(p); p=m2*p*2.01; f+=0.0625*noise(p); return f/0.9375; }\n"
"mat2 rot(const in float a){ return mat2(cos(a),sin(a),-sin(a),cos(a)); }\n"
"float sdBox(in vec3 p, in vec3 b){ vec3 d = abs(p)-b; return min(max(d.x,max(d.y,d.z)),0.0)+length(max(d,0.0)); }\n"
"float sdSphere(in vec3 p, in float s){ return length(p)-s; }\n"
"float sdCylinder(in vec3 p, in vec2 h){ vec2 d = abs(vec2(length(p.xz),p.y)) - h; return min(max(d.x,d.y),0.0)+length(max(d,0.0)); }\n"
"float sdPipe(in vec3 p, in vec3 h){ return length(h.xy-p.xy) - h.z; }\n"
"float sdPPipe(in vec3 p, in vec3 h){ return length(h.xy-p.xy) - h.z - 0.02*(max(sin(p.z*20.)-0.8,0.)); }\n"
"float opU(float d2,float d1){ return min(d1,d2); }\n"
"float opS(float d2,float d1){ return max(-d1,d2); }\n"
"vec2 opU(vec2 d2, vec2 d1){ return mix(d1,d2,step(d2.x,d1.x)); }\n"
"vec2 opS(vec2 d2, vec2 d1){ return mix(-d1,d2,step(-d1.x,d2.x)); }\n"
"#ifdef SPHERE\nvec3 sP = vec3(0.0);\n#endif\n"
"float xoffset(float z){ return 2.1*sin(z*0.1); }\n"
"vec2 getSectorId(float z){ float id = floor((z+6.)/12.); return vec2(id, hash(id)); }\n"
"vec3 int1, int2;\n"
"float map(vec3 p){ float zorig=p.z; p=vec3(p.x+xoffset(p.z), p.y-2., mod(p.z+6.,12.)-6.); float x=p.x*2., y=p.y-0.8, z=p.z; float d=-sdBox(vec3((x+y)*0.7071,(y-x)*0.7071,z), vec3(3.8,3.8,20.)); d=opS(d, sdBox(p, vec3(2.5,2.,5.75))); d=opU(d, sdPPipe(vec3(abs(p.x),p.y,p.z), vec3(2.2,-1.7,0.25))); d=opU(d, sdPipe(vec3(p.x,abs(p.y-0.2),p.z), vec3(2.4,1.5,0.1))); d=opU(d, sdPipe(vec3(p.x,p.y+0.6*cos(p.z*3.1415926/12.),p.z), vec3(-2.4,1.8,0.12))); d=opU(d, 2.2-p.y); float l = distance(p.xz, dropPosition); p.y += 0.003*sin(40.*l-6.*time)*exp(-4.*l); d=opU(d, p.y+2.03); d=opU(d, sdSphere(vec3(p.x,p.y-2.3,p.z*0.3),0.2)); if(getSectorId(zorig).y>0.75){ d=opS(d, sdCylinder(vec3(p.x,p.y-9.,p.z), vec2(1.5,10.))); vec3 pr = vec3(stime2*p.x+ctime2*p.z, p.y-2.4, stime2*p.z-ctime2*p.x); d=opU(d, sdBox(pr, vec3(3.0,0.1,0.1))); d=opU(d, sdBox(pr, vec3(0.1,0.1,3.0))); } #ifdef SPHERE d = opU(d, sdSphere(vec3(p.x,p.y,zorig)-sP,0.2)); #endif return d; }\n"
"float mapMaterial(vec3 p){ float zorig=p.z; p=vec3(p.x+xoffset(p.z), p.y-2., mod(p.z+6.,12.)-6.); float x=p.x*2., y=p.y-0.8, z=p.z; vec2 d = vec2(-sdBox(vec3((x+y)*0.7071,(y-x)*0.7071,z), vec3(3.8,3.8,20.)), 5.); d = opS(d, vec2(sdBox(p, vec3(2.5,2.,5.75)),3.)); d = opU(d, vec2(sdPPipe(vec3(abs(p.x),p.y,p.z), vec3(2.2,-1.7,0.25)),1.)); d = opU(d, vec2(sdPipe(vec3(p.x,abs(p.y-0.2),p.z), vec3(2.4,1.5,0.1)),4.)); d = opU(d, vec2(sdPipe(vec3(p.x,p.y+0.6*cos(p.z*3.1415926/12.),p.z), vec3(-2.4,1.8,0.12)),4.)); d = opU(d, vec2(2.2-p.y,5.)); d = opU(d, vec2(p.y+2.03,2.)); d = opU(d, vec2(sdSphere(vec3(p.x,p.y-2.3,p.z*0.3),0.2),6.)); if(getSectorId(zorig).y>0.75){ d = opS(d, vec2(sdCylinder(vec3(p.x,p.y-4.,p.z), vec2(1.5,2.)),5.)); vec3 pr = vec3(stime2*p.x+ctime2*p.z, p.y-2.4, stime2*p.z-ctime2*p.x); d = opU(d, vec2(sdBox(pr, vec3(3.0,0.1,0.1)),4.)); d = opU(d, vec2(sdBox(pr, vec3(0.1,0.1,3.0)),4.)); } #ifdef SPHERE d = opU(d, vec2(sdSphere(vec3(p.x,p.y,zorig)-sP,0.2),7.)); #endif return abs(d.y); }\n"
"vec3 calcNormal(in vec3 pos){ const vec2 e = vec2(1.0,-1.0)*0.006; vec3 n = normalize(e.xyy*map(pos+e.xyy) + e.yyx*map(pos+e.yyx) + e.yxy*map(pos+e.yxy) + e.xxx*map(pos+e.xxx)); #ifdef BUMPMAP vec3 p = pos*20.; if(abs(pos.x+xoffset(pos.z))>2.48) n = normalize(n + 0.08*vec3(0., fbm(p.yz)-0.5, fbm(p.zy)-0.5)); #endif return n; }\n"
"float intersect(in vec3 ro, in vec3 rd){ const float maxd = 60.0; const float precis = PRECIS; float h = precis*2.0; float t = 0.; int1.z = -1.; for(int i=0;i<MARCHSTEPS;i++){ if(h<precis){ int1 = ro+rd*t; break; } h = map(ro+rd*t); t += h; if(t>maxd) break; } if(int1.z<0.) return -1.; ro = ro + rd*t; vec3 nor = calcNormal(ro); rd = reflect(rd, nor); ro += 0.1*nor; t = 0.; h = precis*2.0; for(int i=0;i<MARCHSTEPSREFLECTION;i++){ if(h<precis){ int2 = ro+rd*t; return 1.; } h = map(ro+rd*t); t += h; if(t>maxd) break; } return 0.; }\n"
"float softshadow(in vec3 ro, in vec3 rd, in float mint, in float maxt, in float k){ float res=1.; float t=mint; for(int i=0;i<SHADOW_STEPS;i++){ if(t>maxt) break; float h = map(ro+rd*t); res = min(res, k*h/t); t += 0.05 + h; } return clamp(res,0.,1.); }\n"
"float calcOcc(in vec3 pos, in vec3 nor){ float totao=0.; float sca=1.; for(int i=0;i<OCC_STEPS;i++){ float h = 0.02 + float(i)/4.0; float d = map(pos + h*nor); totao += clamp(h-d,0.,1.)*sca; sca *= 0.4; } return clamp(1.0 - 2.0*totao, 0., 1.); }\n"
"vec4 texcube(sampler2D sam, in vec3 p, in vec3 n){ vec4 x = texture(sam, p.yz); vec4 y = texture(sam, p.zx); vec4 z = texture(sam, p.xy); return x*abs(n.x) + y*abs(n.y) + z*abs(n.z); }\n"
"float calcLightning(in vec3 pos, in vec3 light, in vec3 nor, in float maxDist, in bool shadow){ float sh=1.; vec3 lig = (light-pos); float im = length(lig); lig /= im; if(shadow) sh = softshadow(pos, lig, 1.02, im, 24.0); sh /= im; sh *= clamp(dot(nor,lig),0.,1.); return sh * (1.-smoothstep(0.,maxDist,im)); }\n"
"vec3 shade(in vec3 ro, in vec3 pos, in bool shadow, in float m, in float r){ vec3 light, col = vec3(0.); vec3 nor = calcNormal(pos); vec2 id = getSectorId(pos.z); float occ = calcOcc(pos,nor); float dist, sh=1., xo = xoffset(pos.z); float rc = hash(id.x+43.); float gc = hash(id.x+153.); vec3 lc = normalize(vec3(max(rc,gc), min(rc,gc), 0.1)); if(id.y>0.75){ light = vec3(-xo,6.5,id*12.); light.xz += vec2(hash(id.x+56423.), hash(id.x+124.)) - 0.5; sh = 8.; dist = 8.; } else { light = vec3(-xo,3.9,id*12.); sh = 3.; dist = 5.3; if(hash(id.x+234.)<0.15) lc *= 1.-clamp(10.*(fbm(vec2(time*10., id.x)) - 2.5*id.y), 0., 1.); if(pos.y>4.) sh *= 0.5; } sh *= calcLightning(pos, light, nor, dist, shadow); if(m < 6.5) col = texcube(iChannel0, pos*0.5, nor).xyz; if(m==1.) col *= 0.05; if(m==4. && pos.y>2.) col *= vec3(0.1,0.,0.); if(m==4. && pos.y<2.) col *= vec3(0.1,0.4,1.2); if(m==5.) col *= (1.+0.5*fbm(pos.yz*2.))*vec3(0.2,0.1,0.05); if(m==2.) col *= vec3(0.8,0.6,0.4); col *= lc * occ * sh; if(m==6.) col = mix(0.1*col, col*fbm(pos.xz*10.) + 0.8*lc, (1.-smoothstep(4.15,4.2,pos.y)) * smoothstep(0.01,0.04,abs(mod(pos.z+0.15,0.3)-0.15)) * smoothstep(0.01,0.02,abs(pos.x+xo))); col *= clamp(1.-2.*r, 0.65, 1.); col = mix(0.05*backgroundColor, col, exp(-0.04*distance(pos, ro))); return col; }\n"
"void mainImage(out vec4 fragColor, in vec2 fragCoord){ vec2 q = fragCoord.xy / iResolution.xy; vec2 p = -1.0 + 2.0*q; p.x *= iResolution.x / iResolution.y; if(q.y < .12 || q.y >= .88){ fragColor = vec4(0.,0.,0.,1.); return; } float o = 0.2*noise(vec2(time,0.)); float z = 2.*time + o; float x = -0.95*xoffset(z); vec3 ro = vec3(x,1.7+0.02*sin(time*1.13*2.*M_PI+o), z-1.); vec3 ta = vec3(x,1.7, z+5.); #ifdef SPHERE sP = vec3(sin(time), 1.6*cos(time*0.4), ro.z+9.+6.*sin(time*0.15)); #endif if(iMouse.z>=1.){ ta.yz *= rot(-(0.5-iMouse.y/iResolution.y)*0.15); ta.xz *= rot(-(0.5-iMouse.x/iResolution.x)*0.5); } vec3 ww = normalize(ta-ro); vec3 uu = normalize(cross(ww, vec3(0.0,1.0,0.0))); vec3 vv = normalize(cross(uu, ww)); vec3 rd = normalize(-p.x*uu + p.y*vv + 2.2*ww); vec3 col = 0.035*backgroundColor; float ints = intersect(ro, rd); if(ints > -0.5){ float m = mapMaterial(int1); float xo = xoffset(int1.z); vec3 pp = vec3(int1.x+xo, int1.y-2., mod(int1.z+6.,12.)-6.); float l = m==2.?exp(-2.*distance(pp.xz, dropPosition)):0.; float r = 0.6 * clamp(2.*(fbm(int1.xz)-0.6+l), 0.0125, 1.) * clamp(2.-int1.y, 0., 1.); if(m==1.) r = 0.05 + 0.3 * fbm(int1.xz * 20.); if(m==7.) r = .8; if(abs(int1.x+xo) > 2.49){ r = fbm(int1.yz*0.5)*0.4*clamp(2.*(fbm(int1.yz*vec2(3.2,24.)+vec2(0.5*time,0.)) - 0.5 + l), 0.0, 1.) * clamp(0.5*int1.y, 0., 1.); } if(m==4.) r = 0.1; col = shade(ro, int1, true, m, r); if(ints > 0.5) col += r * shade(int1, int2, false, mapMaterial(int2), 0.); } col = pow(clamp(col*2.,0.,1.), vec3(0.4545)); col *= 1.2*vec3(1.,0.99,0.95); col = clamp(1.06*col-0.03, 0., 1.); fragColor = vec4(col, 1.0); }\n"
"void main(){ vec2 fragCoord = gl_FragCoord.xy; vec4 outCol; mainImage(outCol, fragCoord); FragColor = outCol; }\n";

/* ---------- Globals for program state (C-style) ---------- */
static char *frag_src = NULL;
static size_t frag_cap = 0;
static GLuint prog = 0, vs = 0, fs = 0;
static GLuint vao = 0, vbo = 0, ebo = 0;
static GLuint tex = 0;
static GLuint fbo = 0, fbo_tex = 0;
static int quality = 2; /* 1=high,2=medium,3=low */
static int renderScalePercent = 75;

/* Presets */
static int preset_high_vals[4]   = {96, 48, 12, 4};
static int preset_medium_vals[4] = {64, 32, 8, 3};
static int preset_low_vals[4]    = {40, 20, 6, 2};
static float precis_high = 0.0009f;
static float precis_med  = 0.0015f;
static float precis_low  = 0.0025f;

/* Utility: compile shader and link program */
static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        GLint len = 0; glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        if(len > 0) {
            char *log = (char*)malloc(len+1);
            glGetShaderInfoLog(s, len, NULL, log);
            fprintf(stderr, "Shader compile error:\n%s\n", log);
            free(log);
        } else {
            fprintf(stderr, "Shader compile failed (no log)\n");
        }
        glDeleteShader(s);
        return 0;
    }
    return s;
}
static GLuint link_program(GLuint vs_, GLuint fs_) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs_);
    glAttachShader(p, fs_);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if(!ok) {
        GLint len = 0; glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        if(len > 0) {
            char *log = (char*)malloc(len+1);
            glGetProgramInfoLog(p, len, NULL, log);
            fprintf(stderr, "Program link error:\n%s\n", log);
            free(log);
        } else {
            fprintf(stderr, "Program link failed (no log)\n");
        }
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

/* Procedural texture generator (small, mipmapped) */
static GLuint create_procedural_texture(int w, int h) {
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    if(!data) return 0;
    srand((unsigned)time(NULL));
    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            float nx = (float)x / (float)w;
            float ny = (float)y / (float)h;
            float v = 0.0f;
            v += 0.5f * (rand() / (float)RAND_MAX);
            v += 0.25f * (rand() / (float)RAND_MAX);
            v += 0.125f * (rand() / (float)RAND_MAX);
            v = v / (0.5f+0.25f+0.125f);
            float r = 0.6f * v + 0.4f * nx;
            float g = 0.6f * v + 0.4f * ny;
            float b = 0.6f * v + 0.4f * (1.0f-nx);
            int idx = (y*w + x)*4;
            data[idx+0] = (unsigned char)(fminf(1.0f, fmaxf(0.0f, r)) * 255.0f);
            data[idx+1] = (unsigned char)(fminf(1.0f, fmaxf(0.0f, g)) * 255.0f);
            data[idx+2] = (unsigned char)(fminf(1.0f, fmaxf(0.0f, b)) * 255.0f);
            data[idx+3] = 255;
        }
    }
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
    return t;
}

/* Resize FBO texture to scaled size */
static void resize_fbo_texture(int fbo_tex_id, int window_w, int window_h, int scalePercent) {
    int rw = (window_w * scalePercent) / 100;
    int rh = (window_h * scalePercent) / 100;
    if(rw < 16) rw = 16; if(rh < 16) rh = 16;
    glBindTexture(GL_TEXTURE_2D, fbo_tex_id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, rw, rh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

/* Rebuild fragment shader and program according to quality preset */
static void rebuild_program(void) {
    int march, marchRef, shadowSteps, occSteps;
    float precis;
    if(quality == 1) { march = preset_high_vals[0]; marchRef = preset_high_vals[1]; shadowSteps = preset_high_vals[2]; occSteps = preset_high_vals[3]; precis = precis_high; renderScalePercent = 100; }
    else if(quality == 3) { march = preset_low_vals[0]; marchRef = preset_low_vals[1]; shadowSteps = preset_low_vals[2]; occSteps = preset_low_vals[3]; precis = precis_low; renderScalePercent = 50; }
    else { march = preset_medium_vals[0]; marchRef = preset_medium_vals[1]; shadowSteps = preset_medium_vals[2]; occSteps = preset_medium_vals[3]; precis = precis_med; renderScalePercent = 75; }

    /* allocate frag_src if needed */
    if(!frag_src) {
        frag_cap = 400000;
        frag_src = (char*)malloc(frag_cap);
        if(!frag_src) { fprintf(stderr, "Out of memory for shader source\n"); exit(1); }
    }

    /* build header then append body (avoid printf parsing of body) */
    int header_len = snprintf(frag_src, frag_cap, fragment_header_fmt, march, marchRef, shadowSteps, occSteps, precis);
    if(header_len < 0 || (size_t)header_len >= frag_cap) { fprintf(stderr, "Shader header formatting failed\n"); return; }
    /* append body safely */
    if(strlen(fragment_body) + (size_t)header_len + 1 > frag_cap) { fprintf(stderr, "Shader too large\n"); return; }
    memcpy(frag_src + header_len, fragment_body, strlen(fragment_body) + 1);

    /* compile/link */
    if(vs) { glDeleteShader(vs); vs = 0; }
    if(fs) { glDeleteShader(fs); fs = 0; }
    if(prog) { glDeleteProgram(prog); prog = 0; }

    vs = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
    fs = compile_shader(GL_FRAGMENT_SHADER, frag_src);
    if(!vs || !fs) {
        fprintf(stderr, "Shader compile failed\n");
        return;
    }
    prog = link_program(vs, fs);
    if(!prog) {
        fprintf(stderr, "Program link failed\n");
        return;
    }

    glUseProgram(prog);
    GLint loc = glGetUniformLocation(prog, "iChannel0");
    if(loc >= 0) glUniform1i(loc, 0);
}

/* Create fullscreen quad VAO/VBO */
static void create_fullscreen_quad(void) {
    float verts[] = {
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 1.0f
    };
    unsigned int idx[] = {0,1,2, 2,3,0};
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
    glBindVertexArray(0);
}

/* Initialize FBO and texture */
static void init_fbo(int window_w, int window_h) {
    if(!fbo) glGenFramebuffers(1, &fbo);
    if(!fbo_tex) glGenTextures(1, &fbo_tex);
    resize_fbo_texture(fbo_tex, window_w, window_h, renderScalePercent);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if(status != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "FBO incomplete: 0x%x\n", status);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

/* ---------- Main ---------- */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if(SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError()); return 1; }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);

    int window_w = 1280, window_h = 720;
    SDL_Window *win = SDL_CreateWindow("ShaderToy - optimized (C)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, window_w, window_h, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if(!win) { fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError()); return 1; }

    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if(!ctx) { fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError()); return 1; }

    glewExperimental = GL_TRUE;
    GLenum gerr = glewInit();
    if(gerr != GLEW_OK) { fprintf(stderr, "glewInit: %s\n", glewGetErrorString(gerr)); return 1; }
    glGetError(); /* clear possible GL error from glewInit */

    /* build program */
    rebuild_program();

    /* create quad */
    create_fullscreen_quad();

    /* procedural texture */
    tex = create_procedural_texture(256, 256);

    /* init fbo */
    init_fbo(window_w, window_h);

    glDisable(GL_DEPTH_TEST);

    /* uniform locations (will be updated after rebuild) */
    GLint uni_iResolution = -1, uni_iTime = -1, uni_iMouse = -1;
    if(prog) {
        uni_iResolution = glGetUniformLocation(prog, "iResolution");
        uni_iTime = glGetUniformLocation(prog, "iTime");
        uni_iMouse = glGetUniformLocation(prog, "iMouse");
    }

    int running = 1;
    Uint32 start = SDL_GetTicks();
    int mouseDown = 0;
    int mouseX = 0, mouseY = 0, clickX = 0, clickY = 0;
    int win_w = window_w, win_h = window_h;

    while(running) {
        SDL_Event ev;
        while(SDL_PollEvent(&ev)) {
            if(ev.type == SDL_QUIT) running = 0;
            else if(ev.type == SDL_WINDOWEVENT) {
                if(ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    win_w = ev.window.data1; win_h = ev.window.data2;
                    glViewport(0, 0, win_w, win_h);
                    /* resize fbo texture according to current renderScalePercent */
                    resize_fbo_texture(fbo_tex, win_w, win_h, renderScalePercent);
                }
            } else if(ev.type == SDL_MOUSEBUTTONDOWN) {
                if(ev.button.button == SDL_BUTTON_LEFT) { mouseDown = 1; clickX = ev.button.x; clickY = win_h - ev.button.y; }
            } else if(ev.type == SDL_MOUSEBUTTONUP) {
                if(ev.button.button == SDL_BUTTON_LEFT) mouseDown = 0;
            } else if(ev.type == SDL_MOUSEMOTION) {
                mouseX = ev.motion.x; mouseY = win_h - ev.motion.y;
            } else if(ev.type == SDL_KEYDOWN) {
                if(ev.key.keysym.sym == SDLK_ESCAPE) running = 0;
                else if(ev.key.keysym.sym == SDLK_1) { quality = 1; rebuild_program(); init_fbo(win_w, win_h); uni_iResolution = glGetUniformLocation(prog, "iResolution"); uni_iTime = glGetUniformLocation(prog, "iTime"); uni_iMouse = glGetUniformLocation(prog, "iMouse"); }
                else if(ev.key.keysym.sym == SDLK_2) { quality = 2; rebuild_program(); init_fbo(win_w, win_h); uni_iResolution = glGetUniformLocation(prog, "iResolution"); uni_iTime = glGetUniformLocation(prog, "iTime"); uni_iMouse = glGetUniformLocation(prog, "iMouse"); }
                else if(ev.key.keysym.sym == SDLK_3) { quality = 3; rebuild_program(); init_fbo(win_w, win_h); uni_iResolution = glGetUniformLocation(prog, "iResolution"); uni_iTime = glGetUniformLocation(prog, "iTime"); uni_iMouse = glGetUniformLocation(prog, "iMouse"); }
            }
        }

        float t = (SDL_GetTicks() - start) / 1000.0f;

        /* Render to FBO at reduced resolution */
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        /* query fbo texture size */
        int fbo_w = 0, fbo_h = 0;
        glBindTexture(GL_TEXTURE_2D, fbo_tex);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &fbo_w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &fbo_h);
        if(fbo_w == 0 || fbo_h == 0) { fbo_w = win_w; fbo_h = win_h; }
        glViewport(0, 0, fbo_w, fbo_h);

        glClearColor(0,0,0,1);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(prog);
        if(uni_iResolution >= 0) glUniform3f(uni_iResolution, (float)fbo_w, (float)fbo_h, 0.0f);
        if(uni_iTime >= 0) glUniform1f(uni_iTime, t);
        if(uni_iMouse >= 0) glUniform4f(uni_iMouse, (float)mouseX, (float)mouseY, mouseDown ? 1.0f : 0.0f, (float)clickX);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        /* Blit / draw FBO texture to default framebuffer (window) */
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, win_w, win_h);
        glClear(GL_COLOR_BUFFER_BIT);

        /* Reuse same program but set iResolution to window size for final pass */
        if(uni_iResolution >= 0) glUniform3f(uni_iResolution, (float)win_w, (float)win_h, 0.0f);
        if(uni_iTime >= 0) glUniform1f(uni_iTime, t);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, fbo_tex);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        SDL_GL_SwapWindow(win);
        SDL_Delay(1);
    }

    /* cleanup */
    if(prog) glDeleteProgram(prog);
    if(vs) glDeleteShader(vs);
    if(fs) glDeleteShader(fs);
    if(tex) glDeleteTextures(1, &tex);
    if(fbo_tex) glDeleteTextures(1, &fbo_tex);
    if(fbo) glDeleteFramebuffers(1, &fbo);
    if(vbo) glDeleteBuffers(1, &vbo);
    if(ebo) glDeleteBuffers(1, &ebo);
    if(vao) glDeleteVertexArrays(1, &vao);
    if(frag_src) free(frag_src);

    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
