// rocky_amalgamated.c
// Compile: gcc -o rocky_amalgamated rocky_amalgamated.c -lGL -lGLEW -lglut -lm
// Run: ./rocky_amalgamated
// Controls: Left mouse drag to pan; + / - to change mountain height; Esc to quit.

#include <GL/glew.h>
#include <GL/glut.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

#define WIDTH  1024
#define HEIGHT 768

static GLuint programID = 0;
static GLuint vao = 0;
static GLuint texIDs[4];
static int frameCount = 0;
static double startTime;
static int winW = WIDTH, winH = HEIGHT;
static float mouseX = 0.0f, mouseY = 0.0f;
static float mousePressed = 0.0f;
static int mouseDown = 0;
static float mountainScale = 1.0f;
static GLint locMountain = -1;

// Minimal vertex shader (fullscreen quad)
const char *vertexShaderSrc =
"#version 330 core\n"
"layout(location = 0) in vec2 pos;\n"
"out vec2 fragCoord;\n"
"void main() {\n"
"    fragCoord = pos * 0.5 + 0.5;\n" // map [-1,1] -> [0,1]
"    gl_Position = vec4(pos, 0.0, 1.0);\n"
"}\n";

// Fragment shader adapted and modified: adds u_mountainScale and increased amplitudes
const char *fragmentShaderSrc =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 fragCoord;\n"
"uniform vec3 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"uniform int iFrame;\n"
"uniform sampler2D iChannel0;\n"
"uniform sampler2D iChannel1;\n"
"uniform sampler2D iChannel2;\n"
"uniform sampler2D iChannel3;\n"
"uniform float u_mountainScale;\n"
"#define AA 1\n"
"#define LOWDETAIL\n"
"\nfloat noise1( in vec3 x )\n{\n    vec3 p = floor(x);\n    vec3 f = fract(x);\n    f = f*f*(3.0-2.0*f);\n#ifndef HIGH_QUALITY\n    vec2 uv = (p.xy+vec2(37.0,17.0)*p.z) + f.xy;\n    vec2 rg = textureLod( iChannel2, (uv+ 0.5)/256.0, 0.0 ).yx;\n#else\n    vec2 uv = (p.xy+vec2(37.0,17.0)*p.z);\n    vec2 rg1 = textureLod( iChannel2, (uv+ vec2(0.5,0.5))/256.0, 0.0 ).yx;\n    vec2 rg2 = textureLod( iChannel2, (uv+ vec2(1.5,0.5))/256.0, 0.0 ).yx;\n    vec2 rg3 = textureLod( iChannel2, (uv+ vec2(0.5,1.5))/256.0, 0.0 ).yx;\n    vec2 rg4 = textureLod( iChannel2, (uv+ vec2(1.5,1.5))/256.0, 0.0 ).yx;\n    vec2 rg = mix( mix(rg1,rg2,f.x), mix(rg3,rg4,f.x), f.y );\n#endif\n    return mix( rg.x, rg.y, f.z );\n}\n\nconst mat3 m = mat3( 0.00,  0.80,  0.60,\n                    -0.80,  0.36, -0.48,\n                    -0.60, -0.48,  0.64 );\n\nfloat displacement( vec3 p )\n{\n    float f;\n    f  = 0.5000*noise1( p ); p = m*p*2.02;\n    f += 0.2500*noise1( p ); p = m*p*2.03;\n    f += 0.1250*noise1( p ); p = m*p*2.01;\n#ifndef LOWDETAIL\n    f += 0.0625*noise1( p );\n#endif\n    return f;\n}\n\nvec4 texcube( sampler2D sam, in vec3 p, in vec3 n )\n{\n    vec4 x = texture( sam, p.yz );\n    vec4 y = texture( sam, p.zx );\n    vec4 z = texture( sam, p.xy );\n    return (x*abs(n.x) + y*abs(n.y) + z*abs(n.z))/(abs(n.x)+abs(n.y)+abs(n.z));\n}\n\nvec4 texcubeGrad( sampler2D sam, in vec3 p, in vec3 n, in vec3 dpdx, in vec3 dpdy )\n{\n    vec4 x = textureGrad( sam, p.yz, dpdx.yz, dpdy.yz );\n    vec4 y = textureGrad( sam, p.zx, dpdx.zx, dpdy.zx );\n    vec4 z = textureGrad( sam, p.xy, dpdx.xy, dpdy.xy );\n    return (x*abs(n.x) + y*abs(n.y) + z*abs(n.z))/(abs(n.x)+abs(n.y)+abs(n.z));\n}\n\nvec4 textureGood( sampler2D sam, vec2 uv, float lo )\n{\n    uv = uv*1024.0 - 0.5;\n    vec2 iuv = floor(uv);\n    vec2 f = fract(uv);\n    vec4 rg1 = textureLod( sam, (iuv+ vec2(0.5,0.5))/1024.0, lo );\n    vec4 rg2 = textureLod( sam, (iuv+ vec2(1.5,0.5))/1024.0, lo );\n    vec4 rg3 = textureLod( sam, (iuv+ vec2(0.5,1.5))/1024.0, lo );\n    vec4 rg4 = textureLod( sam, (iuv+ vec2(1.5,1.5))/1024.0, lo );\n    return mix( mix(rg1,rg2,f.x), mix(rg3,rg4,f.x), f.y );\n}\n\nfloat terrain( in vec2 q )\n{\n    float th = smoothstep( 0.0, 0.7, textureLod( iChannel0, 0.001*q, 0.0 ).x );\n    float rr = smoothstep( 0.1, 0.5, textureLod( iChannel1, 2.0*0.03*q, 0.0 ).y );\n    float h = 1.9;\n#ifndef LOWDETAIL\n    h += -0.15 + (1.0-0.6*rr)*(1.5-1.0*th) * 0.3*(1.0-textureLod( iChannel0, 0.04*q*vec2(1.2,0.5), 0.0 ).x);\n#endif\n    // increased base amplitude for taller mountains\n    h += th*12.0;\n    h += 0.3*rr;\n    return -h;\n}\n\nfloat terrain2( in vec2 q )\n{\n    float th = smoothstep( 0.0, 0.7, textureGood( iChannel0, 0.001*q, 0.0 ).x );\n    float rr = smoothstep( 0.1, 0.5, textureGood( iChannel1, 2.0*0.03*q, 0.0 ).y );\n    float h = 1.9;\n    h += th*12.0;\n    return -h;\n}\n\nvec4 map( in vec3 p )\n{\n    float h = terrain( p.xz );\n    float dis = displacement( 0.25*p*vec3(1.0,4.0,1.0) );\n    // increased displacement multiplier and apply mountain scale\n    dis *= 5.0 * u_mountainScale;\n    // increase vertical scale (less compression) and apply mountain scale\n    return vec4( (dis + p.y - h)*0.5 * u_mountainScale, p.x, h, 0.0 );\n}\n\nvec4 raycast( in vec3 ro, in vec3 rd, in float tmax )\n{\n    float t = 0.1;\n    vec3 res = vec3(0.0);\n    for( int i=0; i<256; i++ )\n    {\n        vec4 tmp = map( ro+rd*t );\n        res = tmp.ywz;\n        t += tmp.x;\n        if( tmp.x<(0.001*t) || t>tmax ) break;\n    }\n    return vec4( t, res );\n}\n\nvec3 calcNormal( in vec3 pos, in float t )\n{\n    // slightly larger epsilon to stabilize normals when mountains are scaled\n    vec2 eps = vec2( 0.008*t, 0.0 );\n    return normalize( vec3(\n           map(pos+eps.xyy).x - map(pos-eps.xyy).x,\n           map(pos+eps.yxy).x - map(pos-eps.yxy).x,\n           map(pos+eps.yyx).x - map(pos-eps.yyx).x ) );\n}\n\nfloat softshadow( in vec3 ro, in vec3 rd, float mint, float k )\n{\n    float res = 1.0;\n    float t = mint;\n    for( int i=0; i<50; i++ )\n    {\n        float h = map(ro + rd*t).x;\n        res = min( res, k*h/t );\n        t += clamp( h, 0.5, 1.0 );\n        if( h<0.001 ) break;\n    }\n    return clamp(res,0.0,1.0);\n}\n\nfloat diffuse( in vec3 l, in vec3 n, in vec3 v, float r )\n{\n    float r2 = r*r;\n    float a = 1.0 - 0.5*(r2/(r2+0.57));\n    float b = 0.45*(r2/(r2+0.09));\n    float nl = dot(n, l);\n    float nv = dot(n, v);\n    float ga = dot(v-n*nv,n-n*nl);\n    return max(0.0,nl) * (a + b*max(0.0,ga) * sqrt((1.0-nv*nv)*(1.0-nl*nl)) / max(nl, nv));\n}\n\nvec3 cpath( float t )\n{\n    vec3 pos = vec3( 0.0, 0.0, 95.0 + t );\n    float a = smoothstep(5.0,30.0,t);\n    pos.xz += a*150.0 * cos( vec2(5.0,6.0) + 1.0*0.01*t );\n    pos.xz -= a*150.0 * cos( vec2(5.0,6.0) );\n    pos.xz += a* 50.0 * cos( vec2(0.0,3.5) + 6.0*0.01*t );\n    pos.xz -= a* 50.0 * cos( vec2(0.0,3.5) );\n    return pos;\n}\n\nmat3 setCamera( in vec3 ro, in vec3 ta, float cr )\n{\n    vec3 cw = normalize(ta-ro);\n    vec3 cp = vec3(sin(cr), cos(cr),0.0);\n    vec3 cu = normalize( cross(cw,cp) );\n    vec3 cv = normalize( cross(cu,cw) );\n    return mat3( cu, cv, cw );\n}\n\nvoid calcDpDxy( in vec3 ro, in vec3 rd, in vec3 rdx, in vec3 rdy, in float t, in vec3 nor, out vec3 dpdx, out vec3 dpdy )\n{\n    dpdx = t*(rdx*dot(rd,nor)/dot(rdx,nor) - rd);\n    dpdy = t*(rdy*dot(rd,nor)/dot(rdy,nor) - rd);\n}\n\n#define ZERO min(iFrame,0)\n\nvoid mainImage( out vec4 fragColor, in vec2 fragCoord )\n{\n    vec3 tot = vec3(0.0);\n    vec2 p = (2.0*fragCoord - iResolution.xy)/iResolution.y;\n    float time = iTime;\n\n    vec2 m = vec2(0.0);\n    if( iMouse.z>0.0 ) m = iMouse.xy/iResolution.xy;\n\n    float an = 0.5*(time-5.0);\n    vec3 ro = cpath( an + 0.0 );\n    vec3 ta = cpath( an + 10.0 *1.0);\n    ta = mix( ro + vec3(0.0,0.0,1.0), ta, smoothstep(5.0,25.0,an) );\n    ro.y = terrain2( ro.xz ) - 0.5;\n    ta.y = ro.y - 0.1;\n    ta.xy += step(0.01,m.x)*(m.xy-0.5)*4.0*vec2(-1.0,1.0);\n    float rl = -0.1*cos(0.05*6.2831*an);\n    float fl = 2.0;\n    mat3 cam = setCamera( ro, ta, rl );\n\n    vec3 rd = normalize( cam * vec3(p.xy,fl) );\n\n    vec3 rdx = normalize( cam * vec3((2.0*(fragCoord+vec2(1.0,0.0))-iResolution.xy)/iResolution.y,fl) );\n    vec3 rdy = normalize( cam * vec3((2.0*(fragCoord+vec2(0.0,1.0))-iResolution.xy)/iResolution.y,fl) );\n    vec3 drddx = rdx - rd;\n    vec3 drddy = rdy - rd;\n\n    const vec3 klig = normalize(vec3(-1.0,0.19,0.4));\n    float sun = clamp(dot(klig,rd),0.0,1.0 );\n    vec3 hor = mix( 1.2*vec3(0.70,1.0,1.0), vec3(1.5,0.5,0.2), 0.25+0.75*sun );\n    vec3 col = mix( vec3(0.2,0.6,0.9), hor, exp(-(4.0+2.0*(1.0-sun))*max(0.0,rd.y-0.1)) );\n    col *= 0.5;\n    col += 0.8*vec3(1.0,0.8,0.7)*pow(sun,512.0);\n    col += 0.2*vec3(1.0,0.4,0.2)*pow(sun,32.0);\n    col += 0.1*vec3(1.0,0.4,0.2)*pow(sun,4.0);\n    vec3 bcol = col;\n\n    float pt = (1000.0-ro.y)/rd.y;\n    if( pt>0.0 )\n    {\n        vec3 spos = ro + pt*rd;\n        float clo = texture( iChannel0, 0.00006*spos.xz ).x;\n        vec3 cloCol = mix( vec3(0.4,0.5,0.6), vec3(1.3,0.6,0.4), pow(sun,2.0))*(0.5+0.5*clo);\n        col = mix( col, cloCol, 0.5*smoothstep( 0.4, 1.0, clo ) );\n    }\n\n    float tmax = 120.0;\n    float bt = (0.0-ro.y)/rd.y;\n    if( bt>0.0 ) tmax = min( tmax, bt );\n\n    vec4 tmat = raycast( ro, rd, tmax);\n    if( tmat.x<tmax )\n    {\n        vec3 pos = ro + tmat.x*rd;\n        vec3 nor = calcNormal( pos, tmat.x );\n        vec3 ref = reflect( rd, nor );\n        vec3 dposdx = tmat.x*drddx;\n        vec3 dposdy = tmat.x*drddy;\n        calcDpDxy( ro, rd, rdx, rdy, tmat.x, nor, dposdx, dposdy );\n\n        float occ = smoothstep( 0.0, 1.5, pos.y + 11.5 ) * (1.0 - displacement( 0.25*pos*vec3(1.0,4.0,1.0) ));\n        vec4 mate = vec4(0.5,0.5,0.5,0.0);\n\n        vec3 bnor;\n        float be = 1.0/1024.0;\n        float bf = 0.4;\n        bnor.x = texcubeGrad( iChannel0, bf*pos+vec3(be,0.0,0.0), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(be,0.0,0.0), nor, bf*dposdx, bf*dposdy ).x;\n        bnor.y = texcubeGrad( iChannel0, bf*pos+vec3(0.0,be,0.0), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(0.0,be,0.0), nor, bf*dposdx, bf*dposdy ).x;\n        bnor.z = texcubeGrad( iChannel0, bf*pos+vec3(0.0,0.0,be), nor, bf*dposdx, bf*dposdy ).x - texcubeGrad( iChannel0, bf*pos-vec3(0.0,0.0,be), nor, bf*dposdx, bf*dposdy ).x;\n        bnor = normalize(bnor);\n        float amo = 0.2  + 0.25*(1.0-smoothstep(0.6,0.7,nor.y) );\n        nor = normalize( nor + amo*(bnor-nor*dot(bnor,nor)) );\n        vec3 te = texcubeGrad( iChannel0, 0.15*pos, nor, 0.15*dposdx, 0.15*dposdy ).xyz;\n\n        te = 0.05 + te;\n        mate.xyz = 0.6*te;\n        mate.w = 1.5*(0.5+0.5*te.x);\n        float th = smoothstep( 0.1, 0.4, texcubeGrad( iChannel0, 0.002*pos, nor, 0.002*dposdx, 0.002*dposdy ).x );\n        vec3 dcol = mix( vec3(0.2, 0.3, 0.0), 0.4*vec3(0.65, 0.4, 0.2), 0.2+0.8*th );\n        mate.xyz = mix( mate.xyz, 2.0*dcol, th*smoothstep( 0.0, 1.0, nor.y ) );\n        mate.xyz *= 0.5;\n        float rr = smoothstep( 0.2, 0.4, texcubeGrad( iChannel1, 0.04*pos, nor, 0.04*dposdx, 0.04*dposdy ).y );\n        mate.xyz *= mix( vec3(1.0), 1.5*vec3(0.25,0.24,0.22)*1.5, rr );\n        mate.xyz *= 1.5*pow(texcubeGrad( iChannel3, 8.0*pos, nor, 8.0*dposdx, 8.0*dposdy ).xyz,vec3(0.5));\n        mate = mix( mate, vec4(0.7,0.7,0.7,.0), smoothstep(0.8,0.9,nor.y + nor.x*0.6*te.x*te.x ));\n        mate.xyz *= 1.5;\n\n        vec3 blig = normalize(vec3(-klig.x,0.0,-klig.z));\n        float sky = 0.0;\n        sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n        sky += 0.2*diffuse( normalize(vec3( 3.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n        sky += 0.2*diffuse( normalize(vec3(-3.0, 1.0, 0.0 )), nor, -rd, 1.0 );\n        sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0, 3.0 )), nor, -rd, 1.0 );\n        sky += 0.2*diffuse( normalize(vec3( 0.0, 1.0,-3.0 )), nor, -rd, 1.0 );\n        float dif = diffuse( klig, nor, -rd, 1.0 );\n        float bac = diffuse( blig, nor, -rd, 1.0 );\n        float sha = 0.0; if( dif>0.001 ) sha=softshadow( pos+0.01*nor, klig, 0.005, 64.0 );\n        float spe = mate.w*pow( clamp(dot(reflect(rd,nor),klig),0.0,1.0),2.0)*clamp(dot(nor,klig),0.0,1.0);\n\n        vec3 lin = vec3(0.0);\n        lin += 7.0*dif*vec3(1.20,0.50,0.25)*vec3(sha,sha*0.5+0.5*sha*sha, sha*sha );\n        lin += 1.0*sky*vec3(0.10,0.50,0.70)*occ;\n        lin += 2.0*bac*vec3(0.30,0.15,0.15)*occ;\n        lin += 0.5*vec3(spe)*sha*occ;\n\n        col = mate.xyz * lin;\n        col *= 1.4/(1.0+col);\n        bcol = 0.7*mix( vec3(0.2,0.5,1.0)*0.82, bcol, 0.15+0.8*sun );\n        col = mix( col, bcol, 1.0-exp(-0.02*tmat.x) );\n    }\n\n    col += 0.15*vec3(1.0,0.9,0.6)*pow( sun, 6.0 );\n    col *= 1.0 - 0.25*pow(1.0-clamp(dot(cam[2],klig),0.0,1.0),3.0);\n    col = pow( max(col,0.0), vec3(0.45) );\n    col *= vec3(1.1,1.0,1.0);\n    col = clamp(col,0.0,1.0);\n    col = col*col*(3.0-2.0*col);\n    col = pow( col, vec3(0.9,1.0,1.0) );\n    col = mix( col, vec3(dot(col,vec3(0.333))), 0.4 );\n    col = col*0.5+0.5*col*col*(3.0-2.0*col);\n\n    tot += col;\n    vec2 q = fragCoord.xy / iResolution.xy;\n    tot *= 0.3 + 0.7*pow( 16.0*q.x*q.y*(1.0-q.x)*(1.0-q.y), 0.1 );\n    tot *= smoothstep(0.0,2.5,iTime);\n    fragColor = vec4( tot, 1.0 );\n}\n\nvoid main() {\n    mainImage(FragColor, fragCoord * iResolution.xy);\n}\n";

// Utility: compile shader
static GLuint compileShader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if(!ok) {
        char log[8192]; glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "Shader compile error: %s\n", log);
        exit(1);
    }
    return s;
}

static GLuint linkProgram(GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "pos");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if(!ok) {
        char log[8192]; glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "Program link error: %s\n", log);
        exit(1);
    }
    return p;
}

// Create procedural noise texture (RGBA)
static void createNoiseTexture(GLuint tex, int w, int h, unsigned int seed) {
    unsigned char *data = (unsigned char*)malloc(w*h*4);
    srand(seed);
    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            int i = (y*w + x)*4;
            unsigned char v = (unsigned char)(rand()%256);
            data[i+0] = v;
            data[i+1] = (unsigned char)(rand()%256);
            data[i+2] = (unsigned char)(rand()%256);
            data[i+3] = 255;
        }
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D);
    free(data);
}

void initGL() {
    glewExperimental = GL_TRUE;
    if(glewInit() != GLEW_OK) {
        fprintf(stderr,"Failed to init GLEW\n"); exit(1);
    }

    GLuint vs = compileShader(GL_VERTEX_SHADER, vertexShaderSrc);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fragmentShaderSrc);
    programID = linkProgram(vs, fs);
    glDeleteShader(vs); glDeleteShader(fs);

    // fullscreen quad
    float verts[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f
    };
    GLuint vbo;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void*)0);

    // textures
    glGenTextures(4, texIDs);
    createNoiseTexture(texIDs[0], 1024, 1024, 12345);
    createNoiseTexture(texIDs[1], 1024, 1024, 54321);
    createNoiseTexture(texIDs[2], 256, 256, 77777);
    createNoiseTexture(texIDs[3], 512, 512, 99999);

    glUseProgram(programID);
    // bind texture units
    glUniform1i(glGetUniformLocation(programID, "iChannel0"), 0);
    glUniform1i(glGetUniformLocation(programID, "iChannel1"), 1);
    glUniform1i(glGetUniformLocation(programID, "iChannel2"), 2);
    glUniform1i(glGetUniformLocation(programID, "iChannel3"), 3);

    // mountain uniform location
    locMountain = glGetUniformLocation(programID, "u_mountainScale");
    if(locMountain >= 0) glUniform1f(locMountain, mountainScale);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);

    startTime = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
}

void display() {
    double now = glutGet(GLUT_ELAPSED_TIME) / 1000.0;
    float t = (float)(now - startTime);

    glViewport(0,0,winW,winH);
    glClearColor(0.0,0.0,0.0,1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glUseProgram(programID);

    // update uniforms
    GLint locRes = glGetUniformLocation(programID, "iResolution");
    glUniform3f(locRes, (float)winW, (float)winH, 0.0f);
    GLint locTime = glGetUniformLocation(programID, "iTime");
    glUniform1f(locTime, t);
    GLint locFrame = glGetUniformLocation(programID, "iFrame");
    glUniform1i(locFrame, frameCount);
    GLint locMouse = glGetUniformLocation(programID, "iMouse");
    glUniform4f(locMouse, mouseX, mouseY, mousePressed, 0.0f);

    if(locMountain >= 0) glUniform1f(locMountain, mountainScale);

    // bind textures
    for(int i=0;i<4;i++){
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, texIDs[i]);
    }

    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glutSwapBuffers();
    frameCount++;
    glutPostRedisplay();
}

void reshape(int w, int h) {
    winW = w; winH = h;
}

void mouseFunc(int button, int state, int x, int y) {
    if(button == GLUT_LEFT_BUTTON) {
        if(state == GLUT_DOWN) {
            mouseDown = 1;
            mousePressed = 1.0f;
            mouseX = (float)x;
            mouseY = (float)(winH - y);
        } else {
            mouseDown = 0;
            mousePressed = 0.0f;
        }
    }
}

void motionFunc(int x, int y) {
    mouseX = (float)x;
    mouseY = (float)(winH - y);
}

void keyboard(unsigned char key, int x, int y) {
    if(key == 27) exit(0);
    if(key == '+' || key == '=') {
        mountainScale *= 1.1f;
        if(locMountain >= 0) { glUseProgram(programID); glUniform1f(locMountain, mountainScale); }
        printf("mountainScale = %.3f\n", mountainScale);
    }
    if(key == '-' || key == '_') {
        mountainScale /= 1.1f;
        if(locMountain >= 0) { glUseProgram(programID); glUniform1f(locMountain, mountainScale); }
        printf("mountainScale = %.3f\n", mountainScale);
    }
}

int main(int argc, char** argv) {
    glutInit(&argc, argv);
    glutInitDisplayMode(GLUT_DOUBLE | GLUT_RGBA | GLUT_DEPTH);
    glutInitWindowSize(WIDTH, HEIGHT);
    glutCreateWindow("Rocky Mountain - GLSL (amalgamated)");
    initGL();
    glutDisplayFunc(display);
    glutReshapeFunc(reshape);
    glutMouseFunc(mouseFunc);
    glutMotionFunc(motionFunc);
    glutKeyboardFunc(keyboard);
    glutMainLoop();
    return 0;
}
