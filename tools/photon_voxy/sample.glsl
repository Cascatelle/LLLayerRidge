#ifndef HORIZON_VOXY_SAMPLE
#define HORIZON_VOXY_SAMPLE
#include "/include/horizon/format.glsl"

vec3 hbAxis(int column) {
    vec4 row = texelFetch(colortex17, ivec2(column,0), 0);
    uint s = uint(-1024.0-row.w);
    return row.xyz * vec3((s&1u)!=0u ? -1:1, (s&2u)!=0u ? -1:1, (s&4u)!=0u ? -1:1);
}

// NDC in the active viewport. Photon applies jitter after scaling for TAAU.
vec2 hbJitter() {
#if defined TAA && defined TAAU
    return taa_offset / taau_render_scale;
#elif defined TAA
    return 0.66 * taa_offset;
#else
    return vec2(0.0);
#endif
}
bool hbValidPixel(ivec2 p, ivec2 extent, int headerWidth) {
    return all(greaterThanEqual(p,ivec2(0))) && all(lessThan(p,extent)) && !(p.y==0 && p.x<headerWidth);
}
ivec2 hbProject(vec3 point, vec3 axisX, vec3 axisY, float w, ivec2 extent, float scale) {
    vec2 uv = 0.5 + 0.5 * vec2(dot(point,axisX),dot(point,axisY)) / w;
    ivec2 p = ivec2(floor(uv * scale * vec2(extent)));
    p.y = extent.y-1-p.y;
    return p;
}

bool hbLayers(ivec2 pixel, out vec4 bed, out vec4 front) {
    bed = front = vec4(0.0);
    if (!hbActive()) return false;
    ivec2 extent = textureSize(colortex17,0);
    vec4 raster = extent.x >= 7 ? texelFetch(colortex17,ivec2(5,0),0) : vec4(0);
    bool extended = raster.w == -4097.0 && raster.x > 0.0 && raster.x <= 1.0;
    int headerWidth = extended ? 7 : 5;
    vec3 x = hbAxis(1), y = hbAxis(2), w = hbAxis(3);
    mat3 toWorld = mat3(gbufferModelViewInverse);
    vec2 jitter = hbJitter();
    vec3 eyeDelta = extended ? cameraPosition - texelFetch(colortex17,ivec2(6,0),0).xyz : vec3(0);
    // Compare projected basis vectors in pixels. This includes FOV, lens shift,
    // roll and the jitter actually rasterized; a stale clock cannot unlock direct fetch.
    vec3 expectedX = toWorld * vec3(gbufferProjection[0][0],gbufferProjection[1][0],gbufferProjection[2][0]-jitter.x);
    vec3 expectedY = toWorld * vec3(gbufferProjection[0][1],gbufferProjection[1][1],gbufferProjection[2][1]-jitter.y);
    bool direct = extended && abs(raster.x - taau_render_scale) < 1e-6 &&
        length(eyeDelta) < 0.0001 && length(x-expectedX)*extent.x < 0.01 &&
        length(y-expectedY)*extent.y < 0.01 && length(w+toWorld[2])*max(extent.x,extent.y) < 0.01;
    if (direct) {
        ivec2 p = ivec2(pixel.x, extent.y-1-pixel.y);
        if (!hbValidPixel(p,extent,headerWidth)) return false;
        bed = texelFetch(colortex17,p,0);
        front = texelFetch(colortex18,p,0);
    } else {
        vec2 ndc = 2.0*(vec2(pixel)+0.5)/(vec2(extent)*taau_render_scale)-1.0-jitter;
        vec3 viewRay = (gbufferProjectionInverse * vec4(ndc,0,1)).xyz;
        vec3 ray = toWorld * (viewRay / -viewRay.z);
        float axial = dot(ray,w);
        if (axial <= 0.00001) return false;
        float scale = extended ? raster.x : 1.0;
        ivec2 p = hbProject(ray,x,y,axial,extent,scale);
        if (!hbValidPixel(p,extent,headerWidth)) return false;
        bed = texelFetch(colortex17,p,0);
        front = texelFetch(colortex18,p,0);
        float offset = dot(eyeDelta,w);
        if (dot(eyeDelta,eyeDelta) > 1e-8) {
            if (bed.w > 0.0) {
                ivec2 b = hbProject(eyeDelta + ray*((bed.w-offset)/axial),x,y,bed.w,extent,scale);
                bed = hbValidPixel(b,extent,headerWidth) ? texelFetch(colortex17,b,0) : vec4(0);
            }
            if (front.w > 0.0) {
                ivec2 f = hbProject(eyeDelta + ray*((front.w-offset)/axial),x,y,front.w,extent,scale);
                front = hbValidPixel(f,extent,headerWidth) ? texelFetch(colortex18,f,0) : vec4(0);
            }
        }
        if (bed.w > 0.0) bed.w = (bed.w-offset)/axial;
        if (front.w > 0.0) front.w = (front.w-offset)/axial;
    }
    if (front.w <= 0.0 || (bed.w > 0.0 && front.w >= bed.w)) front = vec4(0.0);
    return bed.w > 0.0 || front.w > 0.0;
}
vec3 hbRgb(float word) {
    uint u = uint(word);
    return vec3(u&255u,(u>>8)&255u,(u>>16)&255u)/255.0;
}
vec2 hbLight(float word) {
    uint u = uint(word);
    return vec2((u>>20)&15u,(u>>16)&15u)/15.0;
}
vec2 hbNormal(float word) {
    uint u = uint(word);
    return vec2(u&255u,(u>>8)&255u)/255.0;
}
#endif
