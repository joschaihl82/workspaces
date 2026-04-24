// dry_gorge.c
// Compile: gcc -o dry_gorge dry_gorge.c -lGL -lGLEW -lglut -lm

#include <GL/glew.h>
#include <GL/glut.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

static GLuint program = 0;
static GLuint vao = 0;
static GLuint vbo = 0;
static GLuint tex = 0;
static int winW = 1280, winH = 720;
static double startTime = 0.0;

// Utility: print shader compile log
static void printShaderLog(GLuint shader) {
    GLint len = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
    if (len > 1) {
        char *log = (char*)malloc(len);
        glGetShaderInfoLog(shader, len, NULL, log);
        fprintf(stderr, "%s\n", log);
        free(log);
    }
}
static void printProgramLog(GLuint prog) {
    GLint len = 0;
    glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
    if (len > 1) {
        char *log = (char*)malloc(len);
        glGetProgramInfoLog(prog, len, NULL, log);
        fprintf(stderr, "%s\n", log);
        free(log);
    }
}

// Vertex shader: simple passthrough
const char *vertexShaderSrc =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"layout(location = 1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main() {\n"
"    vUV = aUV;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

// Fragment shader: adapted from the provided Shadertoy code.
// Uniforms: iResolution (vec2), iTime (float), iChannel0 (sampler2D)
const char *fragmentShaderSrc =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform sampler2D iChannel0;\n"
"\n"
"#define FAR 80.0\n"
"\n"
"mat2 r2(in float a){ float c = cos(a), s = sin(a); return mat2(c, s, -s, c); }\n"
"float hash31( vec3 p ){ return fract(sin(dot(p, vec3(157.0, 113.0, 7.0)))*45758.5453); }\n"
"float hash21( vec2 p ){ return fract(sin(dot(p, vec2(41.0, 289.0)))*45758.5453); }\n"
"vec3 hash33(vec3 p){ float n = sin(dot(p, vec3(7.0, 157.0, 113.0))); return fract(vec3(2097152.0, 262144.0, 32768.0)*n); }\n"
"float n3D(vec3 p){ const vec3 s = vec3(7.0, 157.0, 113.0); vec3 ip = floor(p); p -= ip; vec4 h = vec4(0.0, s.yz, s.y + s.z) + dot(ip, s); p = p*p*(3.0 - 2.0*p); h = mix(fract(sin(h)*43758.5453), fract(sin(h + s.x)*43758.5453), p.x); h.xy = mix(h.xz, h.yw, p.y); return mix(h.x, h.y, p.z); }\n"
"float n2D(vec2 p) { vec2 i = floor(p); p -= i; p *= p*(3.0 - p*2.0); return dot(mat2(fract(sin(vec4(0.0, 41.0, 289.0, 330.0) + dot(i, vec2(41.0, 289.0)))*43758.5453))*vec2(1.0 - p.y, p.y), vec2(1.0 - p.x, p.x)); }\n"
"vec3 tex3D( sampler2D t, in vec3 p, in vec3 n ){ n = max(abs(n), 0.001); n /= dot(n, vec3(1.0)); vec3 tx = texture(t, p.yz).xyz; vec3 ty = texture(t, p.zx).xyz; vec3 tz = texture(t, p.xy).xyz; return (tx*tx*n.x + ty*ty*n.y + tz*tz*n.z); }\n"
"vec2 path(in float z){ return vec2(sin(z*0.075)*8.0, cos(z*0.1)*0.75); }\n"
"float smax(float a, float b, float s){ float h = clamp(0.5 + 0.5*(a - b)/s, 0.0, 1.0); return mix(b, a, h) + h*(1.0 - h)*s; }\n"
"float terrain(vec2 p){ p /= 8.0; p += 0.5; float a = 1.0, sum = 0.0, res = 0.0; for (int i=0;i<5;i++){ res += n2D(p)*a; p = mat2(1.0, -0.75, 0.75, 1.0)*p*2.72; sum += a; a *= -0.5/1.7; } return res/sum; }\n"
"float map(vec3 p){ float trSf = terrain(p.xz); p.xy -= path(p.z); vec2 ca = abs(p.xy*vec2(1.0, 0.7) + vec2(0.0, -2.75)); float n = smax(6.0 - mix(length(ca), max(ca.x, ca.y), 0.25), p.y - 1.75, 2.0) + (0.5 - trSf)*4.0; return n; }\n"
"vec3 texBump( sampler2D tx, in vec3 p, in vec3 n, float bf){ const vec2 e = vec2(.001, 0.0); mat3 m = mat3( tex3D(tx, p - e.xyy, n), tex3D(tx, p - e.yxy, n), tex3D(tx, p - e.yyx, n)); vec3 g = vec3(.299, .587, .114)*m; g = (g - dot(tex3D(tx,  p , n), vec3(.299, .587, .114)) )/e.x; g -= n*dot(n, g); return normalize( n + g*bf ); }\n"
"float trace(vec3 ro, vec3 rd){ float t = 0.0, d; for (int i=0;i<160;i++){ d = map(ro + rd*t); if(abs(d)<.001*(t*.025 + 1.0) || t>FAR) break; t += d*.7; } return min(t, FAR); }\n"
"float softShadow(vec3 ro, vec3 n, vec3 lp, float k, float t){ const int maxIterationsShad = 48; ro += n*.0015; vec3 rd = lp - ro; float shade = 1.0; float dist = 0.0; float end = max(length(rd), 0.0001); rd /= end; for (int i=0;i<maxIterationsShad;i++){ float h = map(ro + rd*dist); shade = min(shade, smoothstep(0.0, 1.0, k*h/dist)); dist += clamp(h, 0.02, 0.25); if (h<0.0 || dist > end) break; } return min(max(shade, 0.0) + 0.15, 1.0); }\n"
"vec3 getNormal( in vec3 p ){ vec2 e = vec2(.001, -.001); return normalize(e.xyy*map(p + e.xyy) + e.yyx*map(p + e.yyx) + e.yxy*map(p + e.yxy) + e.xxx*map(p + e.xxx)); }\n"
"float calcAO(in vec3 p, in vec3 nor){ float sca = 1.5, occ = 0.0; for(float i=0.0;i<5.0;i++){ float hr = .01 + i*.5/4.0; float dd = map(nor*hr + p); occ += (hr - dd)*sca; sca *= .7; } return clamp(1.0 - occ, 0.0, 1.0); }\n"
"float fmap(vec3 p){ p *= vec3(1.0, 4.0, 1.0)/400.0; return n3D(p)*0.57 + n3D(p*4.0)*0.28 + n3D(p*8.0)*0.15; }\n"
"vec4 cloudLayers(vec3 ro, vec3 rd, vec3 lp, float far){ rd = (rd + (hash33(rd.zyx)*0.004-0.002)); rd *= (1.0 + fract(sin(dot(vec3(7.0, 157.0, 113.0), rd.zyx))*43758.5453)*0.04-0.02); float ld=0.0, td=0.0, w=0.0; float d=1.0, t=0.0; const float h = .5; vec3 col = vec3(0.0), sp; vec4 d4 = vec4(1.0, 0.0, 0.0, 0.0); vec3 sn = normalize(hash33(rd.yxz)*.03-rd); for (int i=0;i<4;i++){ if(td>1.0 || t>far) break; sp = ro + rd*t; d = fmap(sp); ld = (h - d) * step(d, h); w = (1.0 - td) * ld; td += w*.5 + 1.0/65.0; vec3 ldir = lp-sp; float lDist = max(length(ldir), 0.001); ldir /= lDist; float atten = 100.0/(1.0 + lDist*0.005 + lDist*lDist*0.00005); float diff = max(dot( sn, ldir ), 0.0); float spec = pow(max( dot( reflect(-ldir, sn), -rd ), 0.0 ), 4.0); col += w*(diff + vec3(1.0, .75, .5)*spec + .5)*atten; t += max(d4.x*.5, 0.25)*100.0; } return vec4(col, t); }\n"
"vec3 getSky(in vec3 ro, in vec3 rd, vec3 lp, float t){ float sun = max(dot(rd, normalize(lp - ro)), 0.0); float horiz = pow(1.0-max(rd.y, 0.0), 3.0)*.25; vec3 col = mix(vec3(.25, .5, 1.0)*.8, vec3(.8, .75, .7), sun*.5); col = mix(col, vec3(1.0, .5, .25), horiz); col += 0.25*vec3(1.0, .7, .4)*pow(sun, 5.0); col += 0.25*vec3(1.0, .8, .6)*pow(sun, 64.0); col += 0.15*vec3(1.0, .9, .7)*max(pow(sun, 512.0), .25); col = clamp(col + hash31(rd)*0.04 - 0.02, 0.0, 1.0); float tt = (1000.0 - ro.y)/(rd.y + .2); if(t>=FAR && tt>0.0){ vec4 cl = cloudLayers(ro + rd*tt, rd, lp, FAR*3.0); vec3 clouds = cl.xyz; col = mix( col, vec3(1.0), clouds); } return col; }\n"
"vec3 getObjectColor(vec3 p, vec3 n){ vec3 tx = tex3D(iChannel0, p/8.0, n ); vec3 gr = mix(vec3(1.0), vec3(.8, 1.3, .2), smoothstep(.5, 1.0, n.y)); return mix(tx, tx*gr, smoothstep(.7, 1.0, (n.y))); }\n"
"vec3 doColor(in vec3 ro, in vec3 rd, in vec3 lp, float t){ vec3 sceneCol = vec3(0.0); if(t<FAR){ vec3 sp = ro + rd*t; vec3 sn = getNormal(sp); vec3 tx = sp; sn = texBump(iChannel0, tx/2.0, sn, .15); float sh = softShadow(sp, sn, lp, 16.0, t); float ao = calcAO(sp, sn); sh = (sh + ao*.25)*ao; vec3 ld = lp - sp; float lDist = max(length(ld), 0.001); ld /= lDist; float atten = 3.0/(1.0 + lDist*0.005 + lDist*lDist*0.00005); float diff = max(dot(sn, ld), 0.0); float spec = pow(max( dot( reflect(-ld, sn), -rd ), 0.0 ), 64.0); vec3 objCol = getObjectColor(sp, sn); sceneCol = objCol*(diff + ao*.5 + vec3(1.0, .7, .5)*spec); sceneCol *= atten*sh; } return sceneCol; }\n"
"void main(){ vec2 fragCoord = vUV * iResolution; vec2 uv = (fragCoord - iResolution*0.5)/iResolution.y; vec3 ro = vec3(0.0, 0.0, iTime*5.0); vec3 lk = ro + vec3(0.0, -.04, .25); vec3 lp = ro + vec3(8.0, FAR*.26, FAR*.52)*3.0; ro.xy += path(ro.z); lk.xy += path(lk.z); lp.xy += path(lp.z); float FOV = 3.14159/3.0; vec3 forward = normalize(lk-ro); vec3 right = normalize(vec3(forward.z, 0.0, -forward.x)); vec3 up = cross(forward, right); vec3 rd = normalize(uv.x*right + uv.y*up + forward/FOV); vec2 sw = path(lk.z); rd.xy *= r2(-sw.x/24.0); rd.yz *= r2(-sw.y/16.0); float t = trace(ro, rd); vec3 sky = getSky(ro, rd, lp, t); vec3 sceneColor = doColor(ro, rd, lp, t); float fog = smoothstep(0.0, .95, t/FAR); vec3 fogCol = sky; sceneColor = mix(sceneColor, fogCol, fog); vec2 uv2 = fragCoord/iResolution; sceneColor *= pow(16.0*uv2.x*uv2.y*(1.0 - uv2.x)*(1.0 - uv2.y) , .125)*.75 + .25; FragColor = vec4(sqrt(clamp(sceneColor, 0.0, 1.0)), 1.0); }\n";

// Add after your #includes
static inline float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}


// Create a simple procedural texture (checker + noise) to use as iChannel0
static void createProceduralTexture(int w, int h) {
    unsigned char *data = (unsigned char*)malloc(w*h*3);
    if (!data) return;
    srand((unsigned)time(NULL));
    for (int y=0;y<h;y++){
        for (int x=0;x<w;x++){
            int idx = (y*w + x)*3;
            int cx = (x / 32) % 2;
            int cy = (y / 32) % 2;
            float checker = (cx ^ cy) ? 0.9f : 0.6f;
            // add subtle noise
            float n = ((rand() & 255) / 255.0f) * 0.06f;
            float r = clampf(checker + n + 0.05f, 0.0f, 1.0f);
            float g = clampf(checker + n + 0.02f, 0.0f, 1.0f);
            float b = clampf(checker + n - 0.02f, 0.0f, 1.0f);
            data[idx+0] = (unsigned char)(r * 255.0f);
            data[idx+1] = (unsigned char)(g * 255.0f);
            data[idx+2] = (unsigned char)(b * 255.0f);
        }
    }
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D);
    free(data);
}

// Initialize GL, compile shaders, create quad
static int initGL() {
    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        fprintf(stderr, "Failed to init GLEW\n");
        return 0;
    }

    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(vs, 1, &vertexShaderSrc, NULL);
    glShaderSource(fs, 1, &fragmentShaderSrc, NULL);
    glCompileShader(vs);
    glCompileShader(fs);
    GLint ok = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) { fprintf(stderr, "Vertex shader compile error:\n"); printShaderLog(vs); return 0; }
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) { fprintf(stderr, "Fragment shader compile error:\n"); printShaderLog(fs); return 0; }

    program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "aPos");
    glBindAttribLocation(program, 1, "aUV");
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) { fprintf(stderr, "Program link error:\n"); printProgramLog(program); return 0; }

    glDeleteShader(vs);
    glDeleteShader(fs);

    // Fullscreen quad (two triangles)
    float quad[] = {
        // pos(x,y)   uv(u,v)
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
        -1.0f,  1.0f,  0.0f, 1.0f,
         1.0f,  1.0f,  1.0f, 1.0f
    };

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4*sizeof(float), (void*)(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4*sizeof(float), (void*)(2*sizeof(float)));

    createProceduralTexture(512, 512);

    glUseProgram(program);
    // bind texture unit 0 to sampler iChannel0
    glUniform1i(glGetUniformLocation(program, "iChannel0"), 0);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);

    return 1;
}

static void display(void) {
    double now = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
    float t = (float)(now - startTime);

    glViewport(0, 0, winW, winH);
    glClearColor(0.0, 0.0, 0.0, 1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glUseProgram(program);
    GLint resLoc = glGetUniformLocation(program, "iResolution");
    GLint timeLoc = glGetUniformLocation(program, "iTime");
    glUniform2f(resLoc, (float)winW, (float)winH);
    glUniform1f(timeLoc, t);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);

    glBindVertexArray(vao);
    // draw two triangles as triangle strip
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glutSwapBuffers();
    glutPostRedisplay();
}

static void reshape(int w, int h) {
    winW = w; winH = h;
}

static void keyboard(unsigned char key, int x, int y) {
    (void)x; (void)y;
    if (key == 27 || key == 'q' || key == 'Q') {
        exit(0);
    }
}

int main(int argc, char** argv) {
    glutInit(&argc, argv);
    glutInitDisplayMode(GLUT_DOUBLE | GLUT_RGBA | GLUT_DEPTH);
    glutInitWindowSize(winW, winH);
    glutCreateWindow("Dry Rocky Gorge - GLSL (GLUT + GLEW)");
    startTime = glutGet(GLUT_ELAPSED_TIME) / 1000.0;

    if (!initGL()) {
        fprintf(stderr, "Initialization failed\n");
        return 1;
    }

    glutDisplayFunc(display);
    glutReshapeFunc(reshape);
    glutKeyboardFunc(keyboard);

    glutMainLoop();
    return 0;
}
