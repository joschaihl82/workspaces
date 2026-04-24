// shader.c
// Single-file OpenGL program using GLUT + GLEW that runs the provided fragment shader.
// - Creates procedural fallback textures for iChannel0..3
// - Passes uniforms: iTime, iResolution, iMouse, iFrame
// - Uses a fullscreen triangle to render the shader
//
// Build (Linux example):
//   gcc shader.c -o shader -lGL -lGLEW -lglut -lm
//
// Notes:
// - This file embeds the fragment shader adapted for desktop GL (textureLod/textureGrad replaced with texture).
// - The original shader author and copyright remain with the original author (see embedded header).
// - This program is intended as a technical integration example.

#define GL_GLEXT_PROTOTYPES
#include <GL/glew.h>
#include <GL/glut.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

static int winWidth = 1024;
static int winHeight = 768;

static GLuint program = 0;
static GLuint vao = 0;
static GLuint vbo = 0;
static GLuint tex[4];

static double startTime = 0.0;
static int frameCount = 0;
static int mouseDown = 0;
static float mouseX = 0.0f, mouseY = 0.0f;
static float mouseClickX = 0.0f, mouseClickY = 0.0f;

static const char *vertexShaderSrc =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"out vec2 vUV;\n"
"void main() {\n"
"    vUV = aPos * 0.5 + 0.5;\n" // aPos in [-1,1]
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char *fragmentShaderSrc =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse; // xy = current, zw = click\n"
"uniform int iFrame;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel1;\n"
"uniform sampler2D iChannel2;\n"
"uniform sampler2D iChannel3;\n\n// -----------------------------------------------------------------------------\n// Embedded shader (adapted): Copyright Inigo Quilez, 2014 - https://iquilezles.org/\n// The original GLSL code has been adapted to replace textureLod/textureGrad with texture\n// for compatibility in this example host program.\n// -----------------------------------------------------------------------------\n\n#if HW_PERFORMANCE==0\n#define AA 1\n#else\n#define AA 1   // make this 2 or 3 for antialiasing\n#endif\n//#define HIGH_QUALITY\n#define LOWDETAIL\n\nfloat noise1( in vec3 x )\n{\n    vec3 p = floor(x);\n    vec3 f = fract(x);\n\tf = f*f*(3.0-2.0*f);\n#ifndef HIGH_QUALITY\n\tvec2 uv = (p.xy+vec2(37.0,17.0)*p.z) + f.xy;\n\tvec2 rg = texture( iChannel2, (uv+ 0.5)/256.0 ).yx;\n#else\n\tvec2 uv = (p.xy+vec2(37.0,17.0)*p.z);\n\tvec2 rg1 = texture( iChannel2, (uv+ vec2(0.5,0.5))/256.0 ).yx;\n\tvec2 rg2 = texture( iChannel2, (uv+ vec2(1.5,0.5))/256.0 ).yx;\n\tvec2 rg3 = texture( iChannel2, (uv+ vec2(0.5,1.5))/256.0 ).yx;\n\tvec2 rg4 = texture( iChannel2, (uv+ vec2(1.5,1.5))/256.0 ).yx;\n\tvec2 rg = mix( mix(rg1,rg2,f.x), mix(rg3,rg4,f.x), f.y );\n#endif\t\n\treturn mix( rg.x, rg.y, f.z );\n}\n\n//-----------------------------------------------------------------------------------\nconst mat3 m = mat3( 0.00,  0.80,  0.60,\n                    -0.80,  0.36, -0.48,\n                    -0.60, -0.48,  0.64 );\n\nfloat displacement( vec3 p )\n{\n    float f;\n    f  = 0.5000*noise1( p ); p = m*p*2.02;\n    f += 0.2500*noise1( p ); p = m*p*2.03;\n    f += 0.1250*noise1( p ); p = m*p*2.01;\n\t#ifndef LOWDETAIL\n    f += 0.0625*noise1( p ); \n\t#endif\n    return f;\n}\n\nvec4 texcube( sampler2D sam, in vec3 p, in vec3 n )\n{\n\tvec4 x = texture( sam, p.yz );\n\tvec4 y = texture( sam, p.zx );\n\tvec4 z = texture( sam, p.xy );\n\treturn (x*abs(n.x) + y*abs(n.y) + z*abs(n.z))/(abs(n.x)+abs(n.y)+abs(n.z));\n}\n\nvec4 texcubeGrad( sampler2D sam, in vec3 p, in vec3 n, in vec3 dpdx, in vec3 dpdy )\n{\n\tvec4 x = texture( sam, p.yz );\n\tvec4 y = texture( sam, p.zx );\n\tvec4 z = texture( sam, p.xy );\n\treturn (x*abs(n.x) + y*abs(n.y) + z*abs(n.z))/(abs(n.x)+abs(n.y)+abs(n.z));\n}\n\nvec4 textureGood( sampler2D sam, vec2 uv, float lo )\n{\n    uv = uv*1024.0 - 0.5;\n    vec2 iuv = floor(uv);\n    vec2 f = fract(uv);\n\tvec4 rg1 = texture( sam, (iuv+ vec2(0.5,0.5))/1024.0 );\n\tvec4 rg2 = texture( sam, (iuv+ vec2(1.5,0.5))/1024.0 );\n\tvec4 rg3 = texture( sam, (iuv+ vec2(0.5,1.5))/1024.0 );\n\tvec4 rg4 = texture( sam, (iuv+ vec2(1.5,1.5))/1024.0 );\n\treturn mix( mix(rg1,rg2,f.x), mix(rg3,rg4,f.x), f.y );\n}\n\n//-----------------------------------------------------------------------------------\n\nfloat terrain( in vec2 q )\n{\n\tfloat th = smoothstep( 0.0, 0.7, texture( iChannel0, 0.001*q ).x );\n    float rr = smoothstep( 0.1, 0.5, texture( iChannel1, 2.0*0.03*q ).y );\n\tfloat h = 1.9;\n\t#ifndef LOWDETAIL\n\th += -0.15 + (1.0-0.6*rr)*(1.5-1.0*th) * 0.3*(1.0-texture( iChannel0, 0.04*q*vec2(1.2,0.5) ).x);\n\t#endif\n\th += th*7.0;\n    h += 0.3*rr;\n    return -h;\n}\n\nfloat terrain2( in vec2 q )\n{\n\tfloat th = smoothstep( 0.0, 0.7, textureGood( iChannel0, 0.001*q, 0.0 ).x );\n    float rr = smoothstep( 0.1, 0.5, textureGood( iChannel1, 2.0*0.03*q, 0.0 ).y );\n\tfloat h = 1.9;\n\th += th*7.0;\n    return -h;\n}\n\nvec4 map( in vec3 p )\n{\n\tfloat h = terrain( p.xz );\n\tfloat dis = displacement( 0.25*p*vec3(1.0,4.0,1.0) );\n\tdis *= 3.0;\n\treturn vec4( (dis + p.y-h)*0.25, p.x, h, 0.0 );\n}\n\nvec4 raycast( in vec3 ro, in vec3 rd, in float tmax )\n{\n    float t = 0.1;\n    vec3 res = vec3(0.0);\n    #ifdef HIGH_QUALITY\n    for( int i=0; i<512; i++ )\n    #else\n    for( int i=0; i<256; i++ )\n    #endif\n    {\n\t    vec4 tmp = map( ro+rd*t );\n        res = tmp.ywz;\n        #ifdef HIGH_QUALITY\n        t += tmp.x*0.7;\n        #else\n        t += tmp.x;\n        #endif\n        if( tmp.x<(0.001*t) || t>tmax ) break;\n    }\n\n    return vec4( t, res );\n}\n\nvec3 calcNormal( in vec3 pos, in float t )\n{\n    vec2 eps = vec2( 0.005*t, 0.0 );\n\treturn normalize( vec3(\n           map(pos+eps.xyy).x - map(pos-eps.xyy).x,\n           map(pos+eps.yxy).x - map(pos-eps.yxy).x,\n           map(pos+eps.yyx).x - map(pos-eps.yyx).x ) );\n}\n\nfloat softshadow( in vec3 ro, in vec3 rd, float mint, float k )\n{\n    float res = 1.0;\n    float t = mint;\n    for( int i=0; i<50; i++ )\n    {\n        float h = map(ro + rd*t).x;\n        res = min( res, k*h/t );\n\t\tt += clamp( h, 0.5, 1.0 );\n\t\tif( h<0.001 ) break;\n    }\n    return clamp(res,0.0,1.0);\n}\n\n// Oren-Nayar\nfloat diffuse( in vec3 l, in vec3 n, in vec3 v, float r )\n{\n    float r2 = r*r;\n    float a = 1.0 - 0.5*(r2/(r2+0.57));\n    float b = 0.45*(r2/(r2+0.09));\n    float nl = dot(n, l);\n    float nv = dot(n, v);\n    float ga = dot(v-n*nv,n-n*nl);\n\treturn max(0.0,nl) * (a + b*max(0.0,ga) * sqrt((1.0-nv*nv)*(1.0-nl*nl)) / max(nl, nv));\n}\n\nvec3 cpath( float t )\n{\n\tvec3 pos = vec3( 0.0, 0.0, 95.0 + t );\n\t\n\tfloat a = smoothstep(5.0,30.0,t);\n\tpos.xz += a*150.0 * cos( vec2(5.0,6.0) + 1.0*0.01*t );\n\tpos.xz -= a*150.0 * cos( vec2(5.0,6.0) );\n\tpos.xz += a* 50.0 * cos( vec2(0.0,3.5) + 6.0*0.01*t );\n\tpos.xz -= a* 50.0 * cos( vec2(0.0,3.5) );\n\n\treturn pos;\n}\n\nmat3 setCamera( in vec3 ro, in vec3 ta, float cr )\n{\n\tvec3 cw = normalize(ta-ro);\n\tvec3 cp = vec3(sin(cr), cos(cr),0.0);\n\tvec3 cu = normalize( cross(cw,cp) );\n\tvec3 cv = normalize( cross(cu,cw) );\n    return mat3( cu, cv, cw );\n}\n\n// https://iquilezles.org/articles/filteringrm\nvoid calcDpDxy( in vec3 ro, in vec3 rd, in vec3 rdx, in vec3 rdy, in float t, in vec3 nor, out vec3 dpdx, out vec3 dpdy )\n{\n    dpdx = t*(rdx*dot(rd,nor)/dot(rdx,nor) - rd);\n    dpdy = t*(rdy*dot(rd,nor)/dot(rdy,nor) - rd);\n}\n\n\n#define ZERO min(iFrame,0)\n\nvoid mainImage( out vec4 fragColor, in vec2 fragCoord )\n{\n    vec3 tot = vec3(0.0);\n#if AA>1\n    for( int m=ZERO; m<AA; m++ )\n    for( int n=ZERO; n<AA; n++ )\n    {\n        // pixel coordinates\n        vec2 o = vec2(float(m),float(n)) / float(AA) - 0.5;\n        vec2 p = (2.0*(fragCoord+o)-iResolution.xy)/iResolution.y;\n        float time = iTime - (0.5/30.0)*float(m*AA+n)/float(AA*AA);\n#else    \n        vec2 p = (2.0*fragCoord-iResolution.xy)/iResolution.y;\n        float time = iTime;\n#endif\n\n        vec2 m = vec2(0.0);\n        if( iMouse.z>0.0 ) m = iMouse.xy/iResolution.xy;\n\n        //-----------------------------------------------------\n        // camera\n        //-----------------------------------------------------\n\n        float an = 0.5*(time-5.0);// + 12.0*(m.x-0.5);\n        vec3 ro = cpath( an + 0.0 );\n        vec3 ta = cpath( an + 10.0 *1.0);\n        ta = mix( ro + vec3(0.0,0.0,1.0), ta, smoothstep(5.0,25.0,an) );\n        ro.y = terrain2( ro.xz ) - 0.5;\n        ta.y = ro.y - 0.1;\n        ta.xy += step(0.01,m.x)*(m.xy-0.5)*4.0*vec2(-1.0,1.0);\n        float rl = -0.1*cos(0.05*6.2831*an);\n        float fl = 2.0;\n        // camera to world transform    \n        mat3 cam = setCamera( ro, ta, rl );\n\n        // ray\n        vec3 rd = normalize( cam * vec3(p.xy,fl) );\n\n        // ray differentials\n        vec2 px = (-iResolution.xy+2.0*(fragCoord.xy+vec2(1.0,0.0)))/iResolution.y;\n        vec2 py = (-iResolution.xy+2.0*(fragCoord.xy+vec2(0.0,1.0)))/iResolution.y;\n        vec3 rdx = normalize( cam * vec3(px,fl) );\n        vec3 rdy = normalize( cam * vec3(py,fl) );\n        vec3 drddx = rdx - rd;\n        vec3 drddy = rdy - rd;\n\n\n        //-----------------------------------------------------\n        // render\n        //-----------------------------------------------------\n\n        const vec3 klig = normalize(vec3(-1.0,0.19,0.4));\n\n        float sun = clamp(dot(klig,rd),0.0,1.0 );\n\n        vec3 hor = mix( 1.2*vec3(0.70,1.0,1.0), vec3(1.5,0.5,0.2), 0.25+0.75*sun );\n\n        vec3 col = mix( vec3(0.2,0.6,.9), hor, exp(-(4.0+2.0*(1.0-sun))*max(0.0,rd.y-0.1)) );\n        col *= 0.5;\n        col += 0.8*vec3(1.0,0.8,0.7)*pow(sun,512.0);\n        col += 0.2*vec3(1.0,0.4,0.2)*pow(sun,32.0);\n        col += 0.1*vec3(1.0,0.4,0.2)*pow(sun,4.0);\n\n        vec3 bcol = col;\n\n        // clouds\n        float pt = (1000.0-ro.y)/rd.y; \n        if( pt>0.0 )\n        {\n            vec3 spos = ro + pt*rd;\n            float clo = texture( iChannel0, 0.00006*spos.xz ).x;\n            vec3 cloCol = mix( vec3(0.4,0.5,0.6), vec3(1.3,0.6,0.4), pow(sun,2.0))*(0.5+0.5*clo);\n            col = mix( col, cloCol, 0.5*smoothstep( 0.4, 1.0, clo ) );\n        }\n\n        // raymarch\n        float tmax = 120.0;\n\n        // bounding plane    \n        float bt = (0.0-ro.y)/rd.y; \n        if( bt>0.0 ) tmax = min( tmax, bt );\n\n        vec4 tmat = raycast( ro, rd, tmax);\n        if( tmat.x<tmax )\n        {\n            // geometry\n            vec3 pos = ro + tmat.x*rd;\n            vec3 nor = calcNormal( pos, tmat.x );\n            vec3 ref = reflect( rd, nor );\n            vec3 dposdx = tmat.x*drddx;\n            vec3 dposdy = tmat.x*drddy;\n            calcDpDxy( ro, rd, rdx, rdy, tmat.x, nor, dposdx, dposdy );\n\n            float occ = smoothstep( 0.0, 1.5, pos.y + 11.5 ) * (1.0 - displacement( 0.25*pos*vec3(1.0,4.0,1.0) ));\n\n            // materials\n            vec4 mate = vec4(0.5,0.5,0.5,0.0);\n\n            //if( tmat.z<0.5 )\n            {\n                vec3 bnor;\n                float be = 1.0/1024.0;\n                float bf = 0.4;\n                bnor.x = texcubeGrad( iChannel0, bf*pos+vec3(be,0.0,0.0), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(be,0.0,0.0), nor, bf*dposdx, bf*dposdy ).x;\n                bnor.y = texcubeGrad( iChannel0, bf*pos+vec3(0.0,be,0.0), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(0.0,be,0.0), nor, bf*dposdx, bf*dposdy ).x;\n                bnor.z = texcubeGrad( iChannel0, bf*pos+vec3(0.0,0.0,be), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(0.0,0.0,be), nor, bf*dposdx, bf*dposdy ).x;\n                bnor = normalize(bnor);\n                float amo = 1.0/1024.0; // replaced original small constant to avoid artifacts\n                amo = 0.2  + 0.25*(1.0-smoothstep(0.6,0.7,nor.y) );\n                nor = normalize( nor + amo*(bnor-nor*dot(bnor,nor)) );\n                vec3 te = texcubeGrad( iChannel0, 0.15*pos, nor, 0.15*dposdx, 0.15*dposdy ).xyz;\n\n\n                te = 0.05 + te;\n                mate.xyz = 0.6*te;\n                mate.w = 1.5*(0.5+0.5*te.x);\n                float th = smoothstep( 0.1, 0.4, texcubeGrad( iChannel0, 0.002*pos, nor, 0.002*dposdx, 0.002*dposdy ).x );\n                vec3 dcol = mix( vec3(0.2, 0.3, 0.0), 0.4*vec3(0.65, 0.4, 0.2), 0.2+0.8*th );\n                mate.xyz = mix( mate.xyz, 2.0*dcol, th*smoothstep( 0.0, 1.0, nor.y ) );\n                mate.xyz *= 0.5;\n                float rr = smoothstep( 0.2, 0.4, texcubeGrad( iChannel1, 0.04*pos, nor, 0.04*dposdx, 0.04*dposdy ).y );\n                mate.xyz *= mix( vec3(1.0), 1.5*vec3(0.25,0.24,0.22)*1.5, rr );\n                mate.xyz *= 1.5*pow(texcubeGrad( iChannel3, 8.0*pos, nor, 8.0*dposdx, 8.0*dposdy ).xyz,vec3(0.5));\n                mate = mix( mate, vec4(0.7,0.7,0.7,.0), smoothstep(0.8,0.9,nor.y + nor.x*0.6*te.x*te.x ));\n\n                mate.xyz *= 1.5;\n            }\n\n            vec3 blig = normalize(vec3(-klig.x,0.0,-klig.z));\n            vec3 slig = vec3( 0.0, 1.0, 0.0 );\n\n            // lighting\n            float sky = 0.0;\n            sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n            sky += 0.2*diffuse( normalize(vec3( 3.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n            sky += 0.2*diffuse( normalize(vec3(-3.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n            sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0, 3.0 )), nor, -rd, 1.0 );\n            sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0,-3.0 )), nor, -rd, 1.0 );\n            float dif = diffuse( klig, nor, -rd, 1.0 );\n            float bac = diffuse( blig, nor, -rd, 1.0 );\n            float sha = 0.0; if( dif>0.001 ) sha=softshadow( pos+0.01*nor, klig, 0.005, 64.0 );\n            float spe = mate.w*pow( clamp(dot(reflect(rd,nor),klig),0.0,1.0),2.0)*clamp(dot(nor,klig),0.0,1.0);\n\n            // lights\n            vec3 lin = vec3(0.0);\n            lin += 7.0*dif*vec3(1.20,0.50,0.25)*vec3(sha,sha*0.5+0.5*sha*sha, sha*sha );\n            lin += 1.0*sky*vec3(0.10,0.50,0.70)*occ;\n            lin += 2.0*bac*vec3(0.30,0.15,0.15)*occ;\n            lin += 0.5*vec3(spe)*sha*occ;\n\n            // surface-light interacion\n            col = mate.xyz * lin;\n            col *= 1.4/(1.0+col); // ugly trick\n\n            // fog\n            bcol = 0.7*mix( vec3(0.2,0.5,1.0)*0.82, bcol, 0.15+0.8*sun );\n            col = mix( col, bcol, 1.0-exp(-0.02*tmat.x) );\t\t\n        }\n\n        col += 0.15*vec3(1.0,0.9,0.6)*pow( sun, 6.0 );\n\n        //-----------------------------------------------------\n        // postprocessing\n        //-----------------------------------------------------\n        col *= 1.0 - 0.25*pow(1.0-clamp(dot(cam[2],klig),0.0,1.0),3.0);\n\n\n\n        col = pow( max(col,0.0), vec3(0.45) );\n\n        col *= vec3(1.1,1.0,1.0);\n        col = clamp(col,0.0,1.0);\n        col = col*col*(3.0-2.0*col);\n        col = pow( col, vec3(0.9,1.0,1.0) );\n\n        col = mix( col, vec3(dot(col,vec3(0.333))), 0.4 );\n        col = col*0.5+0.5*col*col*(3.0-2.0*col);\n\n        tot += col;\n#if AA>1\n    }\n    tot /= float(AA*AA);\n#endif\n    \n\t\n\tvec2 q = fragCoord.xy / iResolution.xy;\n\ttot *= 0.3 + 0.7*pow( 16.0*q.x*q.y*(1.0-q.x)*(1.0-q.y), 0.1 );\n\n    tot *= smoothstep(0.0,2.5,iTime);\n\n\tfragColor = vec4( tot, 1.0 );\n}\n\nvoid main() {\n    vec2 fragCoord = vUV * iResolution.xy;\n    mainImage( FragColor, fragCoord );\n}\n";

// Utility: print shader compile/link log
static void printShaderLog(GLuint shader) {
    GLint len = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
    if (len > 1) {
        char *log = (char*)malloc(len);
        glGetShaderInfoLog(shader, len, NULL, log);
        fprintf(stderr, "Shader log:\n%s\n", log);
        free(log);
    }
}
static void printProgramLog(GLuint prog) {
    GLint len = 0;
    glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
    if (len > 1) {
        char *log = (char*)malloc(len);
        glGetProgramInfoLog(prog, len, NULL, log);
        fprintf(stderr, "Program log:\n%s\n", log);
        free(log);
    }
}

static GLuint compileShaderSrc(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        fprintf(stderr, "Shader compile error (type %d)\n", type);
        printShaderLog(s);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint linkProgramFromSrc(const char *vsrc, const char *fsrc) {
    GLuint vs = compileShaderSrc(GL_VERTEX_SHADER, vsrc);
    if (!vs) return 0;
    GLuint fs = compileShaderSrc(GL_FRAGMENT_SHADER, fsrc);
    if (!fs) { glDeleteShader(vs); return 0; }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        fprintf(stderr, "Program link error\n");
        printProgramLog(p);
        glDeleteProgram(p);
        p = 0;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

// Create a simple random noise texture (float RGB)
static void createNoiseTexture(GLuint texId, int w, int h, unsigned int seed) {
    srand(seed);
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    for (int i=0;i<w*h;i++){
        unsigned char v = (unsigned char)(rand() & 0xFF);
        data[4*i+0] = v;
        data[4*i+1] = v;
        data[4*i+2] = v;
        data[4*i+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, texId);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
}

// Create a permutation-like lookup texture (256x256) with pseudo-random values
static void createPermTexture(GLuint texId) {
    const int w = 256, h = 256;
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    srand(12345);
    for (int y=0;y<h;y++){
        for (int x=0;x<w;x++){
            unsigned char a = (unsigned char)((x*37 + y*17) & 0xFF);
            unsigned char b = (unsigned char)((x*17 + y*37) & 0xFF);
            data[4*(y*w+x)+0] = a;
            data[4*(y*w+x)+1] = b;
            data[4*(y*w+x)+2] = (unsigned char)((a^b) & 0xFF);
            data[4*(y*w+x)+3] = 255;
        }
    }
    glBindTexture(GL_TEXTURE_2D, texId);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    free(data);
}

// Create a simple color ramp texture for iChannel3
static void createColorRamp(GLuint texId) {
    const int w = 256, h = 1;
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    for (int x=0;x<w;x++){
        float t = (float)x / (float)(w-1);
        // warm ramp
        unsigned char r = (unsigned char)(255.0f * pow(t, 0.8f));
        unsigned char g = (unsigned char)(200.0f * pow(t, 0.9f));
        unsigned char b = (unsigned char)(180.0f * pow(t, 1.1f));
        data[4*x+0] = r;
        data[4*x+1] = g;
        data[4*x+2] = b;
        data[4*x+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, texId);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    free(data);
}

static void initTextures() {
    glGenTextures(4, tex);
    // iChannel0: clouds/noise
    createNoiseTexture(tex[0], 1024, 1024, (unsigned int)time(NULL));
    // iChannel1: detail/noise
    createNoiseTexture(tex[1], 512, 512, (unsigned int)time(NULL)^0x1234);
    // iChannel2: permutation lookup
    createPermTexture(tex[2]);
    // iChannel3: color ramp / detail
    createColorRamp(tex[3]);
}

static void initGL() {
    glewExperimental = GL_TRUE;
    GLenum err = glewInit();
    if (err != GLEW_OK) {
        fprintf(stderr, "GLEW init error: %s\n", glewGetErrorString(err));
        exit(1);
    }
    program = linkProgramFromSrc(vertexShaderSrc, fragmentShaderSrc);
    if (!program) {
        fprintf(stderr, "Failed to create shader program\n");
        exit(1);
    }

    // fullscreen triangle (two triangles via quad)
    float verts[] = {
        -1.0f, -1.0f,
         3.0f, -1.0f,
        -1.0f,  3.0f
    };
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void*)0);

    initTextures();

    glUseProgram(program);
    // bind samplers to texture units
    glUniform1i(glGetUniformLocation(program, "iChannel0"), 0);
    glUniform1i(glGetUniformLocation(program, "iChannel1"), 1);
    glUniform1i(glGetUniformLocation(program, "iChannel2"), 2);
    glUniform1i(glGetUniformLocation(program, "iChannel3"), 3);
    glUseProgram(0);

    glDisable(GL_DEPTH_TEST);
    glViewport(0,0,winWidth,winHeight);
    startTime = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
}

static void display() {
    double now = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
    float t = (float)(now - startTime);

    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(program);

    // update uniforms
    GLint locRes = glGetUniformLocation(program, "iResolution");
    GLint locTime = glGetUniformLocation(program, "iTime");
    GLint locMouse = glGetUniformLocation(program, "iMouse");
    GLint locFrame = glGetUniformLocation(program, "iFrame");
    glUniform3f(locRes, (float)winWidth, (float)winHeight, 0.0f);
    glUniform1f(locTime, t);
    glUniform4f(locMouse, mouseX, mouseY, mouseDown ? 1.0f : 0.0f, mouseClickX);
    glUniform1i(locFrame, frameCount);

    // bind textures
    for (int i=0;i<4;i++){
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, tex[i]);
    }

    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glutSwapBuffers();
    frameCount++;
}

static void idle() {
    glutPostRedisplay();
}

static void reshape(int w, int h) {
    winWidth = w; winHeight = h;
    glViewport(0,0,w,h);
}

static void mouseFunc(int button, int state, int x, int y) {
    if (button == GLUT_LEFT_BUTTON) {
        if (state == GLUT_DOWN) {
            mouseDown = 1;
            mouseClickX = (float)x;
            mouseClickY = (float)(winHeight - y);
        } else {
            mouseDown = 0;
        }
    }
    mouseX = (float)x;
    mouseY = (float)(winHeight - y);
}

static void motionFunc(int x, int y) {
    mouseX = (float)x;
    mouseY = (float)(winHeight - y);
}

static void keyboard(unsigned char key, int x, int y) {
    if (key == 27 || key == 'q' || key == 'Q') {
        exit(0);
    }
}

int main(int argc, char **argv) {
    glutInit(&argc, argv);
    glutInitDisplayMode(GLUT_DOUBLE | GLUT_RGBA);
    glutInitWindowSize(winWidth, winHeight);
    glutCreateWindow("Amalgamated Shader - shader.c");

    initGL();

    glutDisplayFunc(display);
    glutIdleFunc(idle);
    glutReshapeFunc(reshape);
    glutMouseFunc(mouseFunc);
    glutMotionFunc(motionFunc);
    glutKeyboardFunc(keyboard);

    glutMainLoop();
    return 0;
}
