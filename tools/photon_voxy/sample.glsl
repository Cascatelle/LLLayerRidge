#ifndef HORIZON_VOXY_SAMPLE
#define HORIZON_VOXY_SAMPLE
#include "/include/horizon/format.glsl"

vec3 hbAxis(int column) {
    vec4 row = texelFetch(colortex17, ivec2(column,0), 0);
    uint s = uint(-1024.0-row.w);
    return row.xyz * vec3((s&1u)!=0u ? -1:1, (s&2u)!=0u ? -1:1, (s&4u)!=0u ? -1:1);
}

// Undo the recorded projection once for both layers, in axial world units.
bool hbLayers(ivec2 pixel, out vec4 bed, out vec4 front) {
    bed = front = vec4(0.0);
    if (!hbActive()) return false;
    ivec2 extent = textureSize(colortex17,0);
    vec2 uv = (vec2(pixel)+0.5) / (vec2(extent)*taau_render_scale);
    vec2 ndc = 2.0*uv-1.0;
#ifdef TAA
#ifdef TAAU
    ndc -= taa_offset / taau_render_scale;
#else
    ndc -= 0.66 * taa_offset;
#endif
#endif
    vec3 viewRay = (gbufferProjectionInverse * vec4(ndc,0,1)).xyz;
    vec3 ray = mat3(gbufferModelViewInverse) * (viewRay / -viewRay.z);
    float axial = dot(ray,hbAxis(3));
    if (axial <= 0.00001) return false;
    uv = 0.5 + 0.5 * vec2(dot(ray,hbAxis(1)),dot(ray,hbAxis(2))) / axial;
    ivec2 p = ivec2(floor(uv*vec2(extent)));
    p.y = extent.y-1-p.y;
    if (any(lessThan(p,ivec2(0))) || any(greaterThanEqual(p,extent)) || (p.y==0 && p.x<5)) return false;
    bed = texelFetch(colortex17,p,0);
    front = texelFetch(colortex18,p,0);
    bed.w /= axial;
    front.w /= axial;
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
