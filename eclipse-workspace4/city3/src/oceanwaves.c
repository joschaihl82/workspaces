// main.c
// Build: gcc -o shader_app main.c -lSDL2 -lGLEW -lGL -lm

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <SDL2/SDL.h>
#include <GL/glew.h>

static const char *vertex_shader_src =
"#version 330 core\n"
"layout(location = 0) in vec2 aPos;\n"
"out vec2 vUV;\n"
"void main() {\n"
"    vUV = aPos * 0.5 + 0.5;\n"
"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

/* Fragment shader: each GLSL source line is its own short C string literal.
   This keeps no single C string line extremely long and avoids newline-escaping bugs.
   NOTE: shader expects uniforms iCamPos and iCamLookat (already added).
*/
static const char *fragment_shader_src =
"#version 330 core\n"
"out vec4 FragColor;\n"
"in vec2 vUV;\n"
"uniform vec2 iResolution;\n"
"uniform float iTime;\n"
"uniform vec4 iMouse;\n"
"uniform vec3 iCamPos;\n"
"uniform vec3 iCamLookat;\n"
"uniform float iCamFov;\n"
"\n"
"// ---------------- Config ----------------\n"
"const float frameToRenderHQ = 50.0;\n"
"const float antialiasingSamples = 16.0;\n"
"float localTime = 0.0;\n"
"float seed = 1.0;\n"
"float fade = 1.0;\n"
"vec3 sunDir;\n"
"vec3 sunCol;\n"
"float exposure = 1.0;\n"
"vec3 skyCol, horizonCol;\n"
"float marchCount = 0.0;\n"
"\n"
"// ---- noise functions ----\n"
"float v31(vec3 a) { return a.x + a.y * 37.0 + a.z * 521.0; }\n"
"float v21(vec2 a) { return a.x + a.y * 37.0; }\n"
"float Hash11(float a) { return fract(sin(a)*10403.9); }\n"
"float Hash21(vec2 uv) { float f = uv.x + uv.y * 37.0; return fract(sin(f)*104003.9); }\n"
"vec2 Hash22(vec2 uv) { float f = uv.x + uv.y * 37.0; return fract(cos(f)*vec2(10003.579, 37049.7)); }\n"
"vec2 Hash12(float f) { return fract(cos(f)*vec2(10003.579, 37049.7)); }\n"
"float Hash1d(float u) { return fract(sin(u)*143.9); }\n"
"float Hash2d(vec2 uv) { float f = uv.x + uv.y * 37.0; return fract(sin(f)*104003.9); }\n"
"float Hash3d(vec3 uv) { float f = uv.x + uv.y * 37.0 + uv.z * 521.0; return fract(sin(f)*110003.9); }\n"
"float mixP(float f0, float f1, float a) { return mix(f0, f1, a*a*(3.0-2.0*a)); }\n"
"const vec2 zeroOne = vec2(0.0, 1.0);\n"
"float noise2d(vec2 uv) {\n"
"    vec2 fr = fract(uv.xy);\n"
"    vec2 fl = floor(uv.xy);\n"
"    float h00 = Hash2d(fl);\n"
"    float h10 = Hash2d(fl + zeroOne.yx);\n"
"    float h01 = Hash2d(fl + zeroOne);\n"
"    float h11 = Hash2d(fl + zeroOne.yy);\n"
"    return mixP(mixP(h00, h10, fr.x), mixP(h01, h11, fr.x), fr.y);\n"
"}\n"
"float noise(vec3 uv) {\n"
"    vec3 fr = fract(uv.xyz);\n"
"    vec3 fl = floor(uv.xyz);\n"
"    float h000 = Hash3d(fl);\n"
"    float h100 = Hash3d(fl + zeroOne.yxx);\n"
"    float h010 = Hash3d(fl + zeroOne.xyx);\n"
"    float h110 = Hash3d(fl + zeroOne.yyx);\n"
"    float h001 = Hash3d(fl + zeroOne.xxy);\n"
"    float h101 = Hash3d(fl + zeroOne.yxy);\n"
"    float h011 = Hash3d(fl + zeroOne.xyy);\n"
"    float h111 = Hash3d(fl + zeroOne.yyy);\n"
"    return mixP(\n"
"        mixP(mixP(h000, h100, fr.x), mixP(h010, h110, fr.x), fr.y),\n"
"        mixP(mixP(h001, h101, fr.x), mixP(h011, h111, fr.x), fr.y), fr.z);\n"
"}\n"
"\n"
"const float PI = 3.14159265;\n"
"vec3 saturate(vec3 a) { return clamp(a, 0.0, 1.0); }\n"
"vec2 saturate(vec2 a) { return clamp(a, 0.0, 1.0); }\n"
"float saturate(float a) { return clamp(a, 0.0, 1.0); }\n"
"\n"
"vec3 GetSunColorSmall(vec3 rayDir, vec3 sunDir) {\n"
"    vec3 localRay = normalize(rayDir);\n"
"    float dist = 1.0 - (dot(localRay, sunDir) * 0.5 + 0.5);\n"
"    float sunIntensity = 0.05 / dist;\n"
"    sunIntensity += exp(-dist*150.0)*7000.0;\n"
"    sunIntensity = min(sunIntensity, 40000.0);\n"
"    return sunCol * sunIntensity*0.025;\n"
"}\n"
"\n"
"vec3 GetEnvMap(vec3 rayDir, vec3 sunDir) {\n"
"    vec3 finalColor = mix(horizonCol, skyCol, pow(saturate(rayDir.y), 0.47))*0.95;\n"
"    float n = noise2d(rayDir.xz/rayDir.y*1.0);\n"
"    n += noise2d(rayDir.xz/rayDir.y*2.0)*0.5;\n"
"    n += noise2d(rayDir.xz/rayDir.y*4.0)*0.25;\n"
"    n += noise2d(rayDir.xz/rayDir.y*8.0)*0.125;\n"
"    n = pow(abs(n), 3.0);\n"
"    n = mix(n * 0.2, n, saturate(abs(rayDir.y * 8.0)));\n"
"    finalColor = mix(finalColor, (vec3(1.0)+sunCol*10.0)*0.75*saturate((rayDir.y+0.2)*5.0), saturate(n*0.125));\n"
"    finalColor += GetSunColorSmall(rayDir, sunDir);\n"
"    return finalColor;\n"
"}\n"
"\n"
"vec3 GetEnvMapSkyline(vec3 rayDir, vec3 sunDir, float height) {\n"
"    vec3 finalColor = GetEnvMap(rayDir, sunDir);\n"
"    float radial = atan(rayDir.z, rayDir.x)*4.0;\n"
"    float skyline = floor((sin(5.3456*radial) + sin(1.234*radial)+ sin(2.177*radial))*0.6);\n"
"    radial *= 4.0;\n"
"    skyline += floor((sin(5.0*radial) + sin(1.234*radial)+ sin(2.177*radial))*0.6)*0.1;\n"
"    float mask = saturate((rayDir.y*8.0 - skyline-2.5+height)*24.0);\n"
"    float vert = sign(sin(radial*32.0))*0.5+0.5;\n"
"    float hor = sign(sin(rayDir.y*256.0))*0.5+0.5;\n"
"    mask = saturate(mask + (1.0-hor*vert)*0.05);\n"
"    finalColor = mix(finalColor * vec3(0.1,0.07,0.05), finalColor, mask);\n"
"    return finalColor;\n"
"}\n"
"\n"
"vec2 matmin(vec2 a, vec2 b) { if (a.x < b.x) return a; else return b; }\n"
"\n"
"float sdBox(vec3 p, vec3 radius) {\n"
"  vec3 dist = abs(p) - radius;\n"
"  return min(max(dist.x, max(dist.y, dist.z)), 0.0) + length(max(dist, 0.0));\n"
"}\n"
"float cylCap(vec3 p, float r, float lenRad) {\n"
"    float a = length(p.xy) - r;\n"
"    a = max(a, abs(p.z) - lenRad);\n"
"    return a;\n"
"}\n"
"float smin(float a, float b, float k) { return log2(exp2(k*a)+exp2(k*b))/k; }\n"
"float Repeat(float a, float len) { return mod(a, len) - 0.5 * len; }\n"
"\n"
"vec2 Car(vec3 baseCenter, float unique) {\n"
"    float car = sdBox(baseCenter + vec3(0.0, -0.008, 0.001), vec3(0.01, 0.00225, 0.0275));\n"
"    car = smin(car, sdBox(baseCenter + vec3(0.0, -0.016, 0.008), vec3(0.005, 0.0005, 0.01)), -160.0);\n"
"    vec3 wMirror = baseCenter + vec3(0.0, -0.005, 0.0);\n"
"    wMirror.z = abs(wMirror.z)-0.02;\n"
"    float wheels = cylCap((wMirror).zyx, 0.004, 0.0135);\n"
"    vec2 distAndMat = vec2(wheels, 3.0);\n"
"    distAndMat = matmin(distAndMat, vec2(car, 100000.0 + unique));\n"
"    return distAndMat;\n"
"}\n"
"\n"
"float voxelPad = 0.2;\n"
"vec2 CityBlock(vec3 p, vec2 pint) {\n"
"    vec4 rand;\n"
"    rand.xy = Hash22(pint);\n"
"    rand.zw = Hash22(rand.xy);\n"
"    vec2 rand2 = Hash22(rand.zw);\n"
"    float baseRad = 0.2 + (rand.x) * 0.1;\n"
"    baseRad = floor(baseRad * 20.0+0.5)/20.0;\n"
"    vec3 baseCenter = p - vec3(0.5, 0.0, 0.5);\n"
"    float height = rand.w*rand.z + 0.1;\n"
"    float downtown = saturate(4.0 / length(pint.xy));\n"
"    height *= downtown;\n"
"    height *= 1.5+(baseRad-0.15)*20.0;\n"
"    height += 0.1;\n"
"    height = floor(height*20.0)*0.05;\n"
"    float d = sdBox(baseCenter, vec3(baseRad, height, baseRad));\n"
"    d = min(d, p.y);\n"
"    float height2 = max(0.0, rand.y * 2.0 - 1.0) * downtown;\n"
"    height2 = floor(height2*20.0)*0.05;\n"
"    rand2 = floor(rand2*20.0)*0.05;\n"
"    d = min(d, sdBox(baseCenter - vec3(0.0, height, 0.0), vec3(baseRad, height2 - rand2.y, baseRad*0.4)));\n"
"    d = min(d, sdBox(baseCenter - vec3(0.0, height, 0.0), vec3(baseRad*0.4, height2 - rand2.x, baseRad)));\n"
"    if (rand2.y > 0.25) {\n"
"        d = min(d, sdBox(baseCenter - vec3(0.0, height, 0.0), vec3(baseRad*0.8, height2, baseRad*0.8)));\n"
"        float topWidth = baseRad;\n"
"        if (height2 > 0.0) topWidth = baseRad * 0.8;\n"
"        d = max(d, -sdBox(baseCenter - vec3(0.0, height+height2, 0.0), vec3(topWidth-0.0125, 0.015, topWidth-0.0125)));\n"
"    } else {\n"
"        if (height2 > 0.0) d = min(d, cylCap((baseCenter - vec3(0.0, height, 0.0)).xzy, baseRad*0.8, height2));\n"
"    }\n"
"    d = min(d, sdBox(baseCenter - vec3((rand.x-0.5)*baseRad, height+height2, (rand.y-0.5)*baseRad), vec3(baseRad*0.3*rand.z, 0.1*rand2.y, baseRad*0.3*rand2.x+0.025)));\n"
"    vec3 boxPos = baseCenter - vec3((rand2.x-0.5)*baseRad, height+height2, (rand2.y-0.5)*baseRad);\n"
"    float big = sign(boxPos.x);\n"
"    boxPos.x = abs(boxPos.x)-0.02 - baseRad*0.3*rand.w;\n"
"    d = min(d, sdBox(boxPos, vec3(baseRad*0.3*rand.w, 0.07*rand.y, baseRad*0.2*rand.x + big*0.025)));\n"
"    if (rand.y < 0.04) { d = min(d, length(baseCenter - vec3(0.0, height, 0.0)) - baseRad*0.8); }\n"
"    vec2 distAndMat = vec2(d, 0.0);\n"
"    distAndMat = matmin(distAndMat, vec2(sdBox(baseCenter, vec3(0.35, 0.005, 0.35)), 1.0));\n"
"    return distAndMat;\n"
"}\n"
"\n"
"vec2 DistanceToObject(vec3 p) {\n"
"    vec3 rep = p;\n"
"    rep.xz = fract(p.xz);\n"
"    vec2 distAndMat = CityBlock(rep, floor(p.xz));\n"
"    vec3 p2 = p;\n"
"    rep.xyz = p2;\n"
"    float carTime = localTime*0.2;\n"
"    float crossStreet = 1.0;\n"
"    float repeatDist = 0.25;\n"
"    if (abs(fract(rep.x)-0.5) < 0.35) {\n"
"        p2.x += 0.05;\n"
"        p2.xz = p2.zx * vec2(-1.0,1.0);\n"
"        rep.xz = p2.xz;\n"
"        crossStreet = 0.0;\n"
"        repeatDist = 0.1;\n"
"    }\n"
"    rep.z += floor(p2.x);\n"
"    rep.x = Repeat(p2.x - 0.5, 1.0);\n"
"    rep.z = rep.z*sign(rep.x);\n"
"    rep.x = (rep.x*sign(rep.x))-0.09;\n"
"    rep.z -= carTime * crossStreet;\n"
"    float uniqueID = floor(rep.z/repeatDist);\n"
"    rep.z = Repeat(rep.z, repeatDist);\n"
"    rep.x += (Hash11(uniqueID)*0.075-0.01);\n"
"    float frontBack = Hash11(uniqueID*0.987)*0.18-0.09;\n"
"    frontBack *= sin(localTime*2.0 + uniqueID);\n"
"    rep.z += frontBack * crossStreet;\n"
"    vec2 carDist = Car(rep, uniqueID);\n"
"    distAndMat = matmin(distAndMat, carDist);\n"
"    return distAndMat;\n"
"}\n"
"\n"
"void CalcWindows(vec2 block, vec3 pos, inout vec3 texColor, inout float windowRef, inout vec3 normal) {\n"
"    vec3 hue = vec3(Hash21(block)*0.8, Hash21(block*7.89)*0.4, Hash21(block*37.89)*0.5);\n"
"    texColor += hue*0.4;\n"
"    texColor *= 0.75;\n"
"    float window = 0.0;\n"
"    window = max(window, mix(0.2, 1.0, floor(fract(pos.y*20.0-0.35)*2.0+0.1)));\n"
"    if (pos.y < 0.05) window = 1.0;\n"
"    float winWidth = Hash21(block*4.321)*2.0;\n"
"    if ((winWidth < 1.3) && (winWidth >= 1.0)) winWidth = 1.3;\n"
"    window = max(window, mix(0.2, 1.0, floor(fract(pos.x * 40.0+0.05)*winWidth)));\n"
"    window = max(window, mix(0.2, 1.0, floor(fract(pos.z * 40.0+0.05)*winWidth)));\n"
"    if (window < 0.5) { windowRef += 1.0; }\n"
"    window *= Hash21(block*1.123);\n"
"    texColor *= window;\n"
"    float wave = floor(sin((pos.y*40.0-0.1)*PI)*0.505-0.5)+1.0;\n"
"    normal.y -= max(-1.0, min(1.0, -wave*0.5));\n"
"    float pits = min(1.0, abs(sin((pos.z*80.0)*PI))*4.0)-1.0;\n"
"    normal.z += pits*0.25;\n"
"    pits = min(1.0, abs(sin((pos.x*80.0)*PI))*4.0)-1.0;\n"
"    normal.x += pits*0.25;\n"
"}\n"
"\n"
"vec3 RayTrace(in vec2 fragCoord ) {\n"
"    marchCount = 0.0;\n"
"    sunCol = vec3(258.0, 248.0, 200.0) / 3555.0;\n"
"    sunDir = normalize(vec3(0.93, 1.0, 1.0));\n"
"    horizonCol = vec3(1.0, 0.95, 0.85)*0.9;\n"
"    skyCol = vec3(0.3,0.5,0.95);\n"
"    exposure = 1.0;\n"
"    fade = 1.0;\n"
"    vec3 camPos, camUp, camLookat;\n"
"    vec2 uv = fragCoord.xy/iResolution.xy * 2.0 - 1.0;\n"
"    uv /= 2.0;\n"
"    camUp = vec3(0,1,0);\n"
"    camLookat = iCamLookat;\n"
"    camPos = iCamPos;\n"
"    vec3 camVec = normalize(camLookat - camPos);\n"
"    vec3 sideNorm = normalize(cross(camUp, camVec));\n"
"    vec3 upNorm = cross(camVec, sideNorm);\n"
"    vec3 worldFacing = (camPos + camVec);\n"
"    vec3 worldPix = worldFacing + uv.x * sideNorm * (iResolution.x/iResolution.y) + uv.y * upNorm;\n"
"    vec3 rayVec = normalize(worldPix - camPos);\n"
"\n"
"    vec2 distAndMat;\n"
"    float t = 0.05;\n"
"    const float maxDepth = 45.0;\n"
"    vec3 pos = vec3(0.0);\n"
"    const float smallVal = 0.000625;\n"
"    for (int i = 0; i < 250; i++) {\n"
"        marchCount += 1.0;\n"
"        pos = (camPos + rayVec * t);\n"
"        distAndMat = DistanceToObject(pos);\n"
"        float walk = distAndMat.x;\n"
"        float dx = -fract(pos.x);\n"
"        if (rayVec.x > 0.0) dx = fract(-pos.x);\n"
"        float dz = -fract(pos.z);\n"
"        if (rayVec.z > 0.0) dz = fract(-pos.z);\n"
"        float nearestVoxel = min(fract(dx/rayVec.x), fract(dz/rayVec.z))+voxelPad;\n"
"        nearestVoxel = max(voxelPad, nearestVoxel);\n"
"        walk = min(walk, nearestVoxel);\n"
"        t += walk;\n"
"        if ((t > maxDepth) || (abs(distAndMat.x) < smallVal)) break;\n"
"    }\n"
"    float alpha = -camPos.y / rayVec.y;\n"
"    if ((t > maxDepth) && (rayVec.y < -0.0)) {\n"
"        pos.xz = camPos.xz + rayVec.xz * alpha;\n"
"        pos.y = -0.0;\n"
"        t = alpha;\n"
"        distAndMat.y = 0.0;\n"
"        distAndMat.x = 0.0;\n"
"    }\n"
"    vec3 finalColor = vec3(0.0);\n"
"    if ((t <= maxDepth) || (t == alpha)) {\n"
"        float dist = distAndMat.x;\n"
"        vec3 smallVec = vec3(smallVal, 0, 0);\n"
"        vec3 normalU = vec3(dist - DistanceToObject(pos - smallVec.xyy).x,\n"
"                           dist - DistanceToObject(pos - smallVec.yxy).x,\n"
"                           dist - DistanceToObject(pos - smallVec.yyx).x);\n"
"        vec3 normal = normalize(normalU);\n"
"        float ambientS = 1.0;\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.0125).x*80.0);\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.025).x*40.0);\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.05).x*20.0);\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.1).x*10.0);\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.2).x*5.0);\n"
"        ambientS *= saturate(DistanceToObject(pos + normal * 0.4).x*2.5);\n"
"        float ambient = ambientS;\n"
"        ambient = max(0.025, pow(ambient, 0.5));\n"
"        ambient = saturate(ambient);\n"
"        vec3 ref = reflect(rayVec, normal);\n"
"        float sunShadow = 1.0;\n"
"        float iter = 0.01;\n"
"        vec3 nudgePos = pos + normal*0.002;\n"
"        for (int i = 0; i < 40; i++) {\n"
"            vec3 shadowPos = nudgePos + sunDir * iter;\n"
"            float tempDist = DistanceToObject(shadowPos).x;\n"
"            sunShadow *= saturate(tempDist*150.0);\n"
"            if (tempDist <= 0.0) break;\n"
"            float walk = tempDist;\n"
"            float dx = -fract(shadowPos.x);\n"
"            if (sunDir.x > 0.0) dx = fract(-shadowPos.x);\n"
"            float dz = -fract(shadowPos.z);\n"
"            if (sunDir.z > 0.0) dz = fract(-shadowPos.z);\n"
"            float nearestVoxel = min(fract(dx/sunDir.x), fract(dz/sunDir.z))+smallVal;\n"
"            nearestVoxel = max(0.2, nearestVoxel);\n"
"            walk = min(walk, nearestVoxel);\n"
"            iter += max(0.01, walk);\n"
"            if (iter > 4.5) break;\n"
"        }\n"
"        sunShadow = saturate(sunShadow);\n"
"        float n =0.0;\n"
"        n += noise(pos*32.0);\n"
"        n += noise(pos*64.0);\n"
"        n += noise(pos*128.0);\n"
"        n += noise(pos*256.0);\n"
"        n += noise(pos*512.0);\n"
"        n = mix(0.7, 0.95, n);\n"
"        vec2 block = floor(pos.xz);\n"
"        vec3 texColor = vec3(0.95, 1.0, 1.0);\n"
"        texColor *= 0.8;\n"
"        float windowRef = 0.0;\n"
"        if ((normal.y < 0.1) && (distAndMat.y == 0.0)) {\n"
"            vec3 posdx = dFdx(pos);\n"
"            vec3 posdy = dFdy(pos);\n"
"            vec3 colTotal = vec3(0.0);\n"
"            vec3 colTemp = texColor;\n"
"            vec3 nTemp = vec3(0.0);\n"
"            CalcWindows(block, pos, colTemp, windowRef, nTemp);\n"
"            colTotal = colTemp;\n"
"            colTemp = texColor; CalcWindows(block, pos + posdx * 0.666, colTemp, windowRef, nTemp); colTotal += colTemp;\n"
"            colTemp = texColor; CalcWindows(block, pos + posdx * 0.666 + posdy * 0.666, colTemp, windowRef, nTemp); colTotal += colTemp;\n"
"            colTemp = texColor; CalcWindows(block, pos + posdy * 0.666, colTemp, windowRef, nTemp); colTotal += colTemp;\n"
"            colTemp = texColor; CalcWindows(block, pos + posdx * 0.333 + posdy * 0.333, colTemp, windowRef, nTemp); colTotal += colTemp;\n"
"            texColor = colTotal * 0.2;\n"
"            windowRef *= 0.2;\n"
"            normal = normalize(normal + nTemp * 0.2);\n"
"        } else {\n"
"            float xroad = abs(fract(pos.x+0.5)-0.5);\n"
"            float zroad = abs(fract(pos.z+0.5)-0.5);\n"
"            float road = saturate((min(xroad, zroad)-0.143)*480.0);\n"
"            texColor *= 1.0-normal.y*0.95*Hash21(block*9.87)*road;\n"
"            texColor *= mix(0.1, 1.0, road);\n"
"            float yellowLine = saturate(1.0-(min(xroad, zroad)-0.002)*480.0);\n"
"            yellowLine *= saturate((min(xroad, zroad)-0.0005)*480.0);\n"
"            yellowLine *= saturate((xroad*xroad+zroad*zroad-0.05)*880.0);\n"
"            texColor = mix(texColor, vec3(1.0, 0.8, 0.3), yellowLine);\n"
"            float whiteLine = saturate(1.0-(min(xroad, zroad)-0.06)*480.0);\n"
"            whiteLine *= saturate((min(xroad, zroad)-0.056)*480.0);\n"
"            whiteLine *= saturate((xroad*xroad+zroad*zroad-0.05)*880.0);\n"
"            whiteLine *= saturate(1.0-(fract(zroad*8.0)-0.5)*280.0);\n"
"            whiteLine *= saturate(1.0-(fract(xroad*8.0)-0.5)*280.0);\n"
"            texColor = mix(texColor, vec3(0.5), whiteLine);\n"
"            whiteLine = saturate(1.0-(min(xroad, zroad)-0.11)*480.0);\n"
"            whiteLine *= saturate((min(xroad, zroad)-0.106)*480.0);\n"
"            whiteLine *= saturate((xroad*xroad+zroad*zroad-0.06)*880.0);\n"
"            texColor = mix(texColor, vec3(0.5), whiteLine);\n"
"            float crossWalk = saturate(1.0-(fract(xroad*40.0)-0.5)*280.0);\n"
"            crossWalk *= saturate((zroad-0.15)*880.0);\n"
"            crossWalk *= saturate((-zroad+0.21)*880.0)*(1.0-road);\n"
"            crossWalk *= n*n;\n"
"            texColor = mix(texColor, vec3(0.25), crossWalk);\n"
"            crossWalk = saturate(1.0-(fract(zroad*40.0)-0.5)*280.0);\n"
"            crossWalk *= saturate((xroad-0.15)*880.0);\n"
"            crossWalk *= saturate((-xroad+0.21)*880.0)*(1.0-road);\n"
"            crossWalk *= n*n;\n"
"            texColor = mix(texColor, vec3(0.25), crossWalk);\n"
"            {\n"
"                float sidewalk = 1.0;\n"
"                vec2 blockSize = vec2(100.0);\n"
"                if (pos.y > 0.1) blockSize = vec2(10.0, 50);\n"
"                sidewalk *= saturate(abs(sin(pos.z*blockSize.x)*800.0/blockSize.x));\n"
"                sidewalk *= saturate(abs(sin(pos.x*blockSize.y)*800.0/blockSize.y));\n"
"                sidewalk = saturate(mix(0.7, 1.0, sidewalk));\n"
"                sidewalk = saturate((1.0-road) + sidewalk);\n"
"                texColor *= sidewalk;\n"
"            }\n"
"        }\n"
"        if (distAndMat.y == 3.0) { texColor = vec3(0.05); }\n"
"        texColor *= vec3(1.0)*n*0.05;\n"
"        texColor *= 0.7;\n"
"        texColor = saturate(texColor);\n"
"        float windowMask = 0.0;\n"
"        if (distAndMat.y >= 100.0) {\n"
"            texColor = vec3(Hash11(distAndMat.y)*1.0, Hash11(distAndMat.y*8.765), Hash11(distAndMat.y*17.731))*0.1;\n"
"            texColor = pow(abs(texColor), vec3(0.2));\n"
"            texColor = max(vec3(0.25), texColor);\n"
"            texColor.z = min(texColor.y, texColor.z);\n"
"            texColor *= Hash11(distAndMat.y*0.789) * 0.15;\n"
"            windowMask = saturate( max(0.0, abs(pos.y - 0.0175)*3800.0)-10.0);\n"
"            vec2 dirNorm = abs(normalize(normal.xz));\n"
"            float pillars = saturate(1.0-max(dirNorm.x, dirNorm.y));\n"
"            pillars = pow(max(0.0, pillars-0.15), 0.125);\n"
"            windowMask = max(windowMask, pillars);\n"
"            texColor *= windowMask;\n"
"        }\n"
"        vec3 lightColor = vec3(100.0)*sunCol * saturate(dot(sunDir, normal)) * sunShadow;\n"
"        float ambientAvg = (ambient*3.0 + ambientS) * 0.25;\n"
"        lightColor += (skyCol * saturate(normal.y *0.5+0.5))*pow(ambientAvg, 0.35)*2.5;\n"
"        vec3 shaded = texColor * (lightColor * 0.01 + ambient * 0.25);\n"
"        shaded += GetEnvMap(ref, sunDir) * 0.02 * windowMask;\n"
"        shaded = shaded * fade;\n"
"        shaded = 1.0 - exp(-shaded * exposure);\n"
"        shaded = pow(shaded, vec3(1.0/2.2));\n"
"        finalColor = shaded;\n"
"    } else {\n"
"        vec3 dir = normalize(vec3(vUV - 0.5, 1.0));\n"
"        finalColor = GetEnvMapSkyline(dir, sunDir, 0.0);\n"
"        finalColor = 1.0 - exp(-finalColor * exposure);\n"
"        finalColor = pow(finalColor, vec3(1.0/2.2));\n"
"    }\n"
"    return finalColor;\n"
"}\n"
"\n"
"void mainImage(out vec4 fragColor, in vec2 fragCoord) {\n"
"    localTime = iTime;\n"
"    vec3 col = RayTrace(fragCoord);\n"
"    fragColor = vec4(col, 1.0);\n"
"}\n"
"\n"
"void main() {\n"
"    vec2 fragCoord = vUV * iResolution;\n"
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
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        if (len > 0) {
            char *log = (char*)malloc(len);
            glGetShaderInfoLog(s, len, NULL, log);
            fprintf(stderr, "Shader compile error:\n%s\n", log);
            free(log);
        } else {
            fprintf(stderr, "Shader compile failed with unknown error.\n");
        }
        glDeleteShader(s);
        return 0;
    }
    return s;
}

int main(int argc, char **argv) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window *win = SDL_CreateWindow("Shader App", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (!win) { fprintf(stderr, "CreateWindow failed: %s\n", SDL_GetError()); SDL_Quit(); return 1; }
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if (!ctx) { fprintf(stderr, "GL context failed: %s\n", SDL_GetError()); SDL_DestroyWindow(win); SDL_Quit(); return 1; }
    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) { fprintf(stderr, "glewInit failed\n"); SDL_GL_DeleteContext(ctx); SDL_DestroyWindow(win); SDL_Quit(); return 1; }
    glGetError(); // clear GL_INVALID_ENUM from glew

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_src);
    if (!vs || !fs) { fprintf(stderr, "Shader compile failed\n"); if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); SDL_GL_DeleteContext(ctx); SDL_DestroyWindow(win); SDL_Quit(); return 1; }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "aPos");
    glLinkProgram(prog);
    GLint ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
        if (len > 0) {
            char *log = (char*)malloc(len);
            glGetProgramInfoLog(prog, len, NULL, log);
            fprintf(stderr, "Program link error:\n%s\n", log);
            free(log);
        } else {
            fprintf(stderr, "Program link failed with unknown error.\n");
        }
        glDeleteShader(vs); glDeleteShader(fs); glDeleteProgram(prog);
        SDL_GL_DeleteContext(ctx); SDL_DestroyWindow(win); SDL_Quit();
        return 1;
    }
    glDeleteShader(vs); glDeleteShader(fs);

    float verts[] = { -1.0f,-1.0f,  1.0f,-1.0f,  -1.0f,1.0f,  1.0f,1.0f };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

    GLint uniRes = glGetUniformLocation(prog, "iResolution");
    GLint uniTime = glGetUniformLocation(prog, "iTime");
    GLint uniMouse = glGetUniformLocation(prog, "iMouse");
    GLint uniCamPos = glGetUniformLocation(prog, "iCamPos");
    GLint uniCamLook = glGetUniformLocation(prog, "iCamLookat");
    GLint uniCamFov = glGetUniformLocation(prog, "iCamFov");

    int running = 1;
    Uint64 start = SDL_GetPerformanceCounter();
    int w = 1280, h = 720;
    float mouseX = 0, mouseY = 0, mousePressed = 0;
    SDL_SetRelativeMouseMode(SDL_FALSE);

    // Full flight controls state with 360° mouse rotation
    float camX = 5.0f, camY = 2.0f, camZ = 5.0f;
    // yaw and pitch in radians; allow full wrap-around for both
    float yaw = -135.0f * (3.14159265f/180.0f);
    float pitch = 0.0f;
    float camSpeed = 6.0f; // units per second
    float camSprint = 12.0f;
    float mouseSensitivity = 0.0025f;
    int moveForward = 0, moveBack = 0, moveLeft = 0, moveRight = 0, moveUp = 0, moveDown = 0;
    int sprint = 0;
    int mouseLook = 0;

    Uint64 lastCounter = start;

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
            if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                w = ev.window.data1; h = ev.window.data2;
                glViewport(0,0,w,h);
            }
            if (ev.type == SDL_MOUSEMOTION) {
                mouseX = ev.motion.x; mouseY = h - ev.motion.y;
                if (mouseLook) {
                    // use relative motion for rotation
                    int dx = ev.motion.xrel;
                    int dy = ev.motion.yrel;
                    yaw += -dx * mouseSensitivity;
                    pitch += -dy * mouseSensitivity;
                    // wrap yaw and pitch to keep values bounded but allow full 360 rotation
                    const float TWO_PI = 6.28318530717958647692f;
                    if (yaw > TWO_PI || yaw < -TWO_PI) {
                        yaw = fmodf(yaw, TWO_PI);
                    }
                    if (pitch > TWO_PI || pitch < -TWO_PI) {
                        pitch = fmodf(pitch, TWO_PI);
                    }
                }
            }
            if (ev.type == SDL_MOUSEBUTTONDOWN) {
                if (ev.button.button == SDL_BUTTON_RIGHT) {
                    mouseLook = 1;
                    SDL_SetRelativeMouseMode(SDL_TRUE);
                }
                mousePressed = 1.0f;
            }
            if (ev.type == SDL_MOUSEBUTTONUP) {
                if (ev.button.button == SDL_BUTTON_RIGHT) {
                    mouseLook = 0;
                    SDL_SetRelativeMouseMode(SDL_FALSE);
                }
                mousePressed = 0.0f;
            }
            if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode k = ev.key.keysym.sym;
                if (k == SDLK_ESCAPE) running = 0;
                if (k == SDLK_w || k == SDLK_UP) moveForward = 1;
                if (k == SDLK_s || k == SDLK_DOWN) moveBack = 1;
                if (k == SDLK_a || k == SDLK_LEFT) moveLeft = 1;
                if (k == SDLK_d || k == SDLK_RIGHT) moveRight = 1;
                if (k == SDLK_SPACE) moveUp = 1;
                if (k == SDLK_LCTRL || k == SDLK_RCTRL) moveDown = 1;
                if (k == SDLK_LSHIFT || k == SDLK_RSHIFT) sprint = 1;
                if (k == SDLK_m) { // toggle mouse look
                    mouseLook = !mouseLook;
                    SDL_SetRelativeMouseMode(mouseLook ? SDL_TRUE : SDL_FALSE);
                }
            }
            if (ev.type == SDL_KEYUP) {
                SDL_Keycode k = ev.key.keysym.sym;
                if (k == SDLK_w || k == SDLK_UP) moveForward = 0;
                if (k == SDLK_s || k == SDLK_DOWN) moveBack = 0;
                if (k == SDLK_a || k == SDLK_LEFT) moveLeft = 0;
                if (k == SDLK_d || k == SDLK_RIGHT) moveRight = 0;
                if (k == SDLK_SPACE) moveUp = 0;
                if (k == SDLK_LCTRL || k == SDLK_RCTRL) moveDown = 0;
                if (k == SDLK_LSHIFT || k == SDLK_RSHIFT) sprint = 0;
            }
        }

        Uint64 now = SDL_GetPerformanceCounter();
        double elapsed = (double)(now - start) / (double)SDL_GetPerformanceFrequency();
        double delta = (double)(now - lastCounter) / (double)SDL_GetPerformanceFrequency();
        if (delta < 0.0) delta = 0.0;
        lastCounter = now;

        // compute forward/right/up from yaw/pitch (spherical coordinates)
        float cosPitch = cosf(pitch);
        float sinPitch = sinf(pitch);
        float cosYaw = cosf(yaw);
        float sinYaw = sinf(yaw);
        float forwardX = cosPitch * cosYaw;
        float forwardY = sinPitch;
        float forwardZ = cosPitch * sinYaw;
        // right vector (perpendicular to forward and world up)
        float rightX = -sinYaw;
        float rightY = 0.0f;
        float rightZ = cosYaw;
        // world up
        float upX = 0.0f, upY = 1.0f, upZ = 0.0f;

        float speedNow = sprint ? camSprint : camSpeed;
        float moveAmount = speedNow * (float)delta;

        // movement in local camera space
        if (moveForward) { camX += forwardX * moveAmount; camY += forwardY * moveAmount; camZ += forwardZ * moveAmount; }
        if (moveBack)    { camX -= forwardX * moveAmount; camY -= forwardY * moveAmount; camZ -= forwardZ * moveAmount; }
        if (moveRight)   { camX += rightX * moveAmount; camY += rightY * moveAmount; camZ += rightZ * moveAmount; }
        if (moveLeft)    { camX -= rightX * moveAmount; camY -= rightY * moveAmount; camZ -= rightZ * moveAmount; }
        if (moveUp)      { camX += upX * moveAmount; camY += upY * moveAmount; camZ += upZ * moveAmount; }
        if (moveDown)    { camX -= upX * moveAmount; camY -= upY * moveAmount; camZ -= upZ * moveAmount; }

        glClearColor(0,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(prog);
        if (uniRes >= 0) glUniform2f(uniRes, (float)w, (float)h);
        if (uniTime >= 0) glUniform1f(uniTime, (float)elapsed);
        if (uniMouse >= 0) glUniform4f(uniMouse, mouseX, mouseY, mousePressed ? mouseX : 0.0f, mousePressed ? mouseY : 0.0f);

        // upload camera uniforms
        if (uniCamPos >= 0) glUniform3f(uniCamPos, camX, camY, camZ);
        // compute lookat as cam + forward
        float lookX = camX + forwardX;
        float lookY = camY + forwardY;
        float lookZ = camZ + forwardZ;
        if (uniCamLook >= 0) glUniform3f(uniCamLook, lookX, lookY, lookZ);
        if (uniCamFov >= 0) glUniform1f(uniCamFov, 45.0f);

        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        SDL_GL_SwapWindow(win);
        SDL_Delay(10);
    }

    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(prog);
    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
