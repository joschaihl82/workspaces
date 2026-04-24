// main.c
// Single-file SDL2 + GLEW + OpenGL program embedding the provided shader.
// Produces a procedural iChannel0 texture (noise) so no stb_image is required.
//
// Compile: gcc main.c -o shader_app -lSDL2 -lGLEW -lGL -lm
// Run: ./shader_app

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <SDL2/SDL.h>
#include <GL/glew.h>

static const char *vertex_shader_src =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"layout(location = 1) in vec2 aTex;\n"
"out vec2 vTex;\n"
"void main() {\n"
"    vTex = aTex;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char *fragment_shader_src =
"#version 330 core\n"
"precision highp float;\n"
"uniform sampler2D iChannel0;\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"in vec2 vTex;\n"
"out vec4 FragColor;\n"
"#define M_PI 3.14159265358979323846\n"
"// #define GOLD\n#define BUMPMAP\n#define MARCHSTEPS 128\n#define MARCHSTEPSREFLECTION 64\n#define SPHERE\n"
"const vec2 dropPosition = vec2(1.05,2.1);\n"
"const vec3 backgroundColor = vec3(0.9,0.5,0.2);\n"
"#define time iTime\n"
"#define stime2 sin(time*2.)\n"
"#define ctime2 cos(time*2.)\n"
"float hash( float n ) { return fract(sin(n)*43758.5453123); }\n"
"float noise( in vec2 x ) {\n"
"    vec2 p = floor(x);\n"
"    vec2 f = fract(x);\n"
"    f = f*f*(3.0-2.0*f);\n"
"    float n = p.x + p.y*157.0;\n"
"    return mix(mix( hash(n+  0.0), hash(n+  1.0),f.x), mix( hash(n+157.0), hash(n+158.0),f.x),f.y);\n"
"}\n"
"const mat2 m2 = mat2( 0.80, -0.60, 0.60, 0.80 );\n"
"float fbm( vec2 p ) {\n"
"    float f = 0.0;\n"
"    f += 0.5000*noise( p ); p = m2*p*2.02;\n"
"    f += 0.2500*noise( p ); p = m2*p*2.03;\n"
"    f += 0.1250*noise( p ); p = m2*p*2.01;\n"
"    f += 0.0625*noise( p );\n"
"    return f/0.9375;\n"
"}\n"
"mat2 rot(const in float a) { return mat2(cos(a),sin(a),-sin(a),cos(a)); }\n"
"float sdBox( in vec3 p, in vec3 b ) { vec3 d = abs(p) - b; return min(max(d.x,max(d.y,d.z)),0.0) + length(max(d,0.0)); }\n"
"float sdSphere( in vec3 p, in float s ) { return length(p)-s; }\n"
"float sdCylinder( in vec3 p, in vec2 h ) { vec2 d = abs(vec2(length(p.xz),p.y)) - h; return min(max(d.x,d.y),0.0) + length(max(d,0.0)); }\n"
"float sdPipe( in vec3 p, in vec3 h ) { return length(h.xy-p.xy) - h.z; }\n"
"float sdPPipe( in vec3 p, in vec3 h ) { return length(h.xy-p.xy) - h.z - 0.02*(max(sin(p.z*20.)-0.8,0.)); }\n"
"float opU( float d2, float d1 ) { return min( d1,d2); }\n"
"float opS( float d2, float d1 ) { return max(-d1,d2); }\n"
"vec2  opU( vec2  d2, vec2  d1 ) { return mix(d1,d2,step(d2.x,d1.x)); }\n"
"vec2  opS( vec2  d2, vec2  d1 ) { return mix(-d1,d2,step(-d1.x,d2.x)); }\n"
"#ifdef SPHERE\nvec3 sP = vec3(0.0);\n#endif\n"
"float xoffset( float z) { return 2.1*sin(z*0.1); }\n"
"vec2 getSectorId( float z ) { float id = floor( (z+6.)/12.); return vec2( id, hash(id) ); }\n"
"vec3 int1, int2;\n"
"float map( vec3 p ) {\n"
"    float zorig = p.z;\n"
"    p = vec3( p.x+xoffset(p.z), p.y-2., mod( p.z + 6., 12. ) - 6.);\n"
"    float x = p.x*2., y = p.y-0.8, z = p.z;\n"
"    float d =  -sdBox( vec3((x+y)*0.7071, (y-x)*0.7071, z), vec3(3.8,3.8,20.) );\n"
"    d = opS( d, sdBox( p, vec3( 2.5, 2., 5.75 ) )  );\n"
"    d = opU( d, sdPPipe( vec3(abs(p.x),p.y,p.z), vec3( 2.2, -1.7, 0.25 ) ) );\n"
"    d = opU( d, sdPipe( vec3(p.x,abs(p.y-0.2),p.z), vec3( 2.4, 1.5, 0.1 ) ) );\n"
"    d = opU( d, sdPipe( vec3(p.x,p.y+0.6*cos(p.z*3.1415926/12.),p.z), vec3( -2.4, 1.8, 0.12 ) ) );\n"
"    d = opU( d, 2.2-p.y );\n"
"    float l = distance( p.xz, dropPosition );\n"
"    p.y += 0.003*sin(40.*l-6.*time)*exp(-4.*l);\n"
"    d = opU( d, p.y+2.03 );\n"
"    d = opU( d,  sdSphere( vec3( p.x, p.y-2.3, p.z*0.3), 0.2) );\n"
"    if( getSectorId(zorig).y > 0.75 ) {\n"
"        d = opS( d,  sdCylinder( vec3(p.x, p.y-9., p.z), vec2(1.5,10.) ) );\n"
"        vec3 pr = vec3( stime2*p.x+ctime2*p.z, p.y-2.4, stime2*p.z-ctime2*p.x);\n"
"        d = opU( d, sdBox( pr, vec3(3.0,0.1,0.1) ) );\n"
"        d = opU( d, sdBox( pr, vec3(0.1,0.1,3.0) ) );\n"
"    }\n"
"#ifdef SPHERE\n    d = opU( d,  sdSphere( vec3( p.x, p.y, zorig)-sP, 0.2) );\n#endif\n"
"    return d;\n"
"}\n"
"float mapMaterial( vec3 p ) {\n"
"    float zorig = p.z;\n"
"    p = vec3( p.x+xoffset(p.z), p.y-2., mod( p.z + 6., 12. ) - 6.);\n"
"    float x = p.x*2., y = p.y-0.8, z = p.z;\n"
"    vec2 d = vec2( -sdBox( vec3((x+y)*0.7071, (y-x)*0.7071, z), vec3(3.8,3.8,20.) ), 5.);\n"
"    d = opS( d, vec2( sdBox( p, vec3( 2.5, 2., 5.75 ) ), 3. ) );\n"
"    d = opU( d, vec2( sdPPipe( vec3(abs(p.x),p.y,p.z), vec3( 2.2, -1.7, 0.25 ) ), 1. ) );\n"
"    d = opU( d, vec2( sdPipe( vec3(p.x,abs(p.y-0.2),p.z), vec3( 2.4, 1.5, 0.1 ) ), 4. ) );\n"
"    d = opU( d, vec2( sdPipe( vec3(p.x,p.y+0.6*cos(p.z*3.1415926/12.),p.z), vec3( -2.4, 1.8, 0.12 ) ), 4. ) );\n"
"    d = opU( d, vec2( 2.2-p.y, 5. ) );\n"
"    d = opU( d, vec2( p.y+2.03, 2. ) );\n"
"    d = opU( d, vec2( sdSphere( vec3( p.x, p.y-2.3, p.z*0.3), 0.2), 6.) );\n"
"    if( getSectorId(zorig).y > 0.75 ) {\n"
"        d = opS( d, vec2( sdCylinder( vec3(p.x, p.y-4., p.z), vec2(1.5,2.) ), 5.) );\n"
"        vec3 pr = vec3( stime2*p.x+ctime2*p.z, p.y-2.4, stime2*p.z-ctime2*p.x);\n"
"        d = opU( d, vec2( sdBox( pr, vec3(3.0,0.1,0.1) ), 4.) );\n"
"        d = opU( d, vec2( sdBox( pr, vec3(0.1,0.1,3.0) ), 4.) );\n"
"    }\n"
"#ifdef SPHERE\n    d = opU( d,  vec2( sdSphere( vec3( p.x, p.y, zorig)-sP, 0.2), 7.) );\n#endif\n"
"    return abs(d.y);\n"
"}\n"
"vec3 calcNormal( in vec3 pos ) {\n"
"    const vec2 e = vec2(1.0,-1.0)*0.005;\n"
"    vec3 n = normalize( e.xyy*map( pos + e.xyy ) + e.yyx*map( pos + e.yyx ) + e.yxy*map( pos + e.yxy ) + e.xxx*map( pos + e.xxx ) );\n"
"#ifdef BUMPMAP\n    vec3 p = pos * 20.;\n    if( abs(pos.x+xoffset(pos.z))>2.48 ) n = normalize( n + 0.1*vec3(0.,fbm(p.yz)-0.5,fbm(p.zy)-0.5));\n#endif\n"
"    return n;\n"
"}\n"
"float intersect( in vec3 ro, in vec3 rd ) {\n"
"    const float maxd = 60.0;\n"
"    const float precis = 0.001;\n"
"    float h = precis*2.0;\n"
"    float t = 0.;\n"
"    int1.z = -1.;\n"
"    for( int i=0; i < MARCHSTEPS; i++ ) {\n"
"        if( h < precis ) { int1 = ro+rd*t; break; }\n"
"        h = map( ro+rd*t );\n"
"        t += h;\n"
"    }\n"
"    if( int1.z < 0. ) return -1.;\n"
"    ro = ro + rd*t;\n"
"    vec3 nor = calcNormal(ro);\n"
"    rd = reflect( rd, nor );\n"
"    ro += 0.1 * nor;\n"
"    t = 0.0;\n"
"    h = precis*2.0;\n"
"    for( int i=0; i < MARCHSTEPSREFLECTION; i++ ) {\n"
"        if( h < precis ) { int2 = ro+rd*t; return 1.; }\n"
"        h = map( ro+rd*t );\n"
"        t += h;\n"
"    }\n"
"    return 0.;\n"
"}\n"
"float softshadow( in vec3 ro, in vec3 rd, in float mint, in float maxt, in float k ) {\n"
"    float res = 1.0;\n"
"    float t = mint;\n"
"    for( int i=0; i<16; i++ ) {\n"
"        if( t>maxt ) break;\n"
"        float h = map( ro + rd*t );\n"
"        res = min( res, k*h/t );\n"
"        t += 0.03 + h;\n"
"    }\n"
"    return clamp( res, 0.0, 1.0 );\n"
"}\n"
"float calcOcc( in vec3 pos, in vec3 nor ) {\n"
"    float totao = 0.0;\n"
"    float sca = 1.0;\n"
"    for( int i=0; i<5; i++ ) {\n"
"        float h = 0.02 + float(i)/4.0;\n"
"        float d = map( pos + h*nor );\n"
"        totao += clamp(h-d,0.0,1.0)*sca;\n"
"        sca *= 0.4;\n"
"    }\n"
"    return clamp( 1.0 - 2.0*totao, 0.0, 1.0 );\n"
"}\n"
"vec4 texcube( sampler2D sam, in vec3 p, in vec3 n ) {\n"
"    vec4 x = texture( sam, p.yz );\n"
"    vec4 y = texture( sam, p.zx );\n"
"    vec4 z = texture( sam, p.xy );\n"
"    return x*abs(n.x) + y*abs(n.y) + z*abs(n.z);\n"
"}\n"
"float calcLightning( in vec3 pos, in vec3 light, in vec3 nor, in float maxDist, in bool shadow ) {\n"
"    float sh = 1.;\n"
"    vec3 lig = ( light-pos );\n"
"    float im = length( lig );\n"
"    lig /= im;\n"
"    if(shadow) sh = softshadow( pos, lig, 1.02, im, 32.0  );\n"
"    sh /= im;\n"
"    sh *= clamp(dot(nor,lig),0.,1.);\n"
"    return sh * (1.-smoothstep(0.,maxDist,im));\n"
"}\n"
"vec3 shade( in vec3 ro, in vec3 pos, in bool shadow, in float m, in float r ) {\n"
"    vec3 light, col = vec3(0.);\n"
"    vec3 nor = calcNormal(pos);\n"
"    vec2 id = getSectorId(pos.z);\n"
"    float occ = calcOcc( pos, nor );\n"
"    float dist, sh = 1., xo = xoffset(pos.z);\n"
"    float rc = hash(id.x+43.);\n"
"    float gc = hash(id.x+153.);\n"
"    vec3 lc = normalize(vec3( max(rc,gc), min(rc,gc), 0.1 ) );\n"
"    if( id.y > 0.75 ) {\n"
"        light = vec3( -xo, 6.5, id*12. );\n"
"        light.xz += vec2( hash(id.x+56423.), hash(id.x+124.) ) - 0.5;\n"
"        sh =  8.;\n"
"        dist = 8.;\n"
"    } else {\n"
"        light = vec3( -xo, 3.9, id*12. );\n"
"        sh = 3.;\n"
"        dist = 5.3;\n"
"        if( hash(id.x+234.) < 0.15 ) lc *= 1.-clamp( 10.*(fbm( vec2(time*10., id.x) )-2.5*id.y), 0., 1.);\n"
"        if( pos.y > 4. ) sh*=0.5;\n"
"    }\n"
"    sh *=  calcLightning( pos, light, nor, dist, shadow );\n"
"    if( m < 6.5 ) col = texcube( iChannel0, pos*0.5, nor ).xyz;\n"
"    if( m == 1. ) col *= 0.05;\n"
"    if( m == 4. && pos.y > 2. ) col *= vec3(0.1,0.,0.);\n"
"    if( m == 4. && pos.y < 2. ) col *= vec3(0.1,0.4,1.2);\n"
"    if( m == 5. ) col *= (1.+0.5*fbm(pos.yz*2.))*vec3(0.2,0.1,0.05);\n"
"    if( m == 2. ) col *= vec3(0.8,0.6,0.4);\n"
"    col *= lc * occ * sh;\n"
"    if( m == 6. ) col = mix( 0.1*col, col*fbm(pos.xz*10.) + 0.8*lc, (1.-smoothstep( 4.15, 4.2,pos.y)) * smoothstep( 0.01, 0.04,abs(mod(pos.z+0.15,0.3)-0.15)) * smoothstep( 0.01, 0.02,abs(pos.x+xo)));\n"
"    col *= clamp(1.-2.*r, 0.65, 1.);\n"
"    col = mix(  0.05*backgroundColor, col, exp( -0.04*distance(pos, ro) ) );\n"
"    return col;\n"
"}\n"
"void mainImage( out vec4 fragColor, in vec2 fragCoord ) {\n"
"    vec2 q = fragCoord.xy / iResolution.xy;\n"
"    vec2 p = -1.0 + 2.0*q;\n"
"    p.x *= iResolution.x / iResolution.y;\n"
"    if (q.y < .12 || q.y >= .88) { fragColor=vec4(0.,0.,0.,1.); return; }\n"
"    float o = 0.2*noise(vec2(time,0.));\n"
"    float z = 2.*time+o;\n"
"    float x = -0.95*xoffset(z);\n"
"    vec3 ro = vec3(x,1.7+0.02*sin(time*1.13*2.*M_PI+o), z-1.);\n"
"    vec3 ta = vec3(x,1.7, z+5.);\n"
"#ifdef SPHERE\n    sP = vec3(sin(time), 1.6*cos(time*0.4), ro.z+9.+6.*sin(time*0.15) );\n#endif\n"
"    if (iMouse.z>=1.) {\n"
"        ta.yz *= rot( -(0.5-iMouse.y/iResolution.y)*0.15 );\n"
"        ta.xz *= rot( -(0.5-iMouse.x/iResolution.x)*0.5 );\n"
"    }\n"
"    vec3 ww = normalize( ta - ro );\n"
"    vec3 uu = normalize( cross(ww,vec3(0.0,1.0,0.0) ) );\n"
"    vec3 vv = normalize( cross(uu,ww));\n"
"    vec3 rd = normalize( -p.x*uu + p.y*vv + 2.2*ww );\n"
"    vec3 col = 0.035*backgroundColor;\n"
"    float ints = intersect(ro ,rd );\n"
"    if(  ints > -0.5 ) {\n"
"        float m = mapMaterial(int1);\n"
"#ifndef GOLD\n"
"        float xo = xoffset(int1.z);\n"
"        vec3 p = vec3( int1.x+xo, int1.y-2., mod( int1.z + 6., 12. ) - 6.);\n"
"        float l = m == 2.?exp(-2.*distance( p.xz, dropPosition )):0.;\n"
"        float r = 0.6 * clamp(2.*(fbm( int1.xz )-0.6+l), 0.0125, 1.)*clamp(2.-int1.y, 0., 1.);\n"
"        if(m == 1.) r = 0.05+0.3 * fbm( int1.xz * 20. );\n"
"        if(m == 7.) r = .8;\n"
"        if(abs(int1.x+xo) > 2.49) {\n"
"            r = fbm(int1.yz*0.5)*0.4*clamp(2.*(fbm( int1.yz*vec2(3.2,24.)+vec2(0.5*time,0.) )-0.5+l), 0.0, 1.)*clamp(0.5*int1.y, 0., 1.);\n"
"        }\n"
"        if(m == 4.) { r = 0.1; }\n"
"#else\n"
"        float r = .8;\n"
"#endif\n"
"        col = shade( ro, int1.xyz, true, m, r );\n"
"        if( ints > 0.5 ) { col += r * shade( int1.xyz, int2.xyz, false, mapMaterial(int2), 0. ); }\n"
"    }\n"
"    col = pow( clamp(col*2.,0.0,1.0), vec3(0.4545) );\n"
"    col *= 1.2*vec3(1.,0.99,0.95);\n"
"    col = clamp(1.06*col-0.03, 0., 1.);\n"
"    fragColor = vec4( col, 1.0 );\n"
"}\n"
"void main() {\n"
"    vec2 fragCoord = gl_FragCoord.xy;\n"
"    vec4 outCol;\n"
"    mainImage(outCol, fragCoord);\n"
"    FragColor = outCol;\n"
"}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        GLint len = 0; glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        char *log = (char*)malloc(len+1); glGetShaderInfoLog(s, len, NULL, log);
        fprintf(stderr, "Shader compile error:\n%s\n", log); free(log);
        glDeleteShader(s); return 0;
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
        GLint len = 0; glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        char *log = (char*)malloc(len+1); glGetProgramInfoLog(p, len, NULL, log);
        fprintf(stderr, "Program link error:\n%s\n", log); free(log);
        glDeleteProgram(p); return 0;
    }
    return p;
}

// Create a procedural RGBA texture (noise + subtle gradient) for iChannel0
static GLuint create_procedural_texture(int w, int h) {
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    if(!data) return 0;
    srand((unsigned)time(NULL));
    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            float nx = (float)x / (float)w;
            float ny = (float)y / (float)h;
            // simple value noise
            float v = 0.0f;
            v += 0.500f * (rand() / (float)RAND_MAX);
            v += 0.250f * (rand() / (float)RAND_MAX);
            v += 0.125f * (rand() / (float)RAND_MAX);
            v = v / (0.5f+0.25f+0.125f);
            // gradient tint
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
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
    return tex;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if(SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError()); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    int width = 1280, height = 720;
    SDL_Window *win = SDL_CreateWindow("ShaderToy - single file", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if(!win) { fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError()); return 1; }
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if(!ctx) { fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError()); return 1; }
    glewExperimental = GL_TRUE;
    GLenum gerr = glewInit();
    if(gerr != GLEW_OK) { fprintf(stderr, "glewInit: %s\n", glewGetErrorString(gerr)); return 1; }
    glGetError(); // clear GL error from glewInit

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_src);
    if(!vs || !fs) return 1;
    GLuint prog = link_program(vs, fs);
    if(!prog) return 1;
    glDeleteShader(vs); glDeleteShader(fs);

    // fullscreen quad
    float verts[] = {
        -1.0f, -1.0f,  0.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 1.0f
    };
    unsigned int idx[] = {0,1,2, 2,3,0};
    GLuint vao, vbo, ebo;
    glGenVertexArrays(1,&vao);
    glGenBuffers(1,&vbo);
    glGenBuffers(1,&ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,4*sizeof(float),(void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,4*sizeof(float),(void*)(2*sizeof(float)));
    glBindVertexArray(0);

    // create procedural texture for iChannel0
    GLuint tex = create_procedural_texture(512,512);

    glUseProgram(prog);
    GLint uni_iResolution = glGetUniformLocation(prog, "iResolution");
    GLint uni_iTime = glGetUniformLocation(prog, "iTime");
    GLint uni_iMouse = glGetUniformLocation(prog, "iMouse");
    GLint uni_iChannel0 = glGetUniformLocation(prog, "iChannel0");
    glUniform1i(uni_iChannel0, 0);

    int running = 1;
    Uint32 start = SDL_GetTicks();
    int mouseDown = 0;
    int mouseX = 0, mouseY = 0, clickX = 0, clickY = 0;

    glDisable(GL_DEPTH_TEST);
    glViewport(0,0,width,height);

    while(running) {
        SDL_Event ev;
        while(SDL_PollEvent(&ev)) {
            if(ev.type == SDL_QUIT) running = 0;
            else if(ev.type == SDL_WINDOWEVENT) {
                if(ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    width = ev.window.data1; height = ev.window.data2;
                    glViewport(0,0,width,height);
                }
            } else if(ev.type == SDL_MOUSEBUTTONDOWN) {
                if(ev.button.button == SDL_BUTTON_LEFT) { mouseDown = 1; clickX = ev.button.x; clickY = height - ev.button.y; }
            } else if(ev.type == SDL_MOUSEBUTTONUP) {
                if(ev.button.button == SDL_BUTTON_LEFT) mouseDown = 0;
            } else if(ev.type == SDL_MOUSEMOTION) {
                mouseX = ev.motion.x; mouseY = height - ev.motion.y;
            } else if(ev.type == SDL_KEYDOWN) {
                if(ev.key.keysym.sym == SDLK_ESCAPE) running = 0;
            }
        }

        float t = (SDL_GetTicks() - start) / 1000.0f;

        glClearColor(0,0,0,1);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(prog);
        glUniform3f(uni_iResolution, (float)width, (float)height, 0.0f);
        glUniform1f(uni_iTime, t);
        float imx = (float)mouseX;
        float imy = (float)mouseY;
        float imz = mouseDown ? 1.0f : 0.0f;
        float imw = (float)clickX;
        float imh = (float)clickY;
        glUniform4f(uni_iMouse, imx, imy, imz, imw);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);

        glBindVertexArray(vao);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        SDL_GL_SwapWindow(win);
        SDL_Delay(1);
    }

    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    glDeleteBuffers(1, &vbo);
    glDeleteBuffers(1, &ebo);
    glDeleteVertexArrays(1, &vao);

    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
