#include "/include/horizon/sample.glsl"
#include "/include/horizon/geometry.glsl"
#include "/include/horizon/depth.glsl"
#include "/include/horizon/material.glsl"

float hbNativeZ(ivec2 p, sampler2D depth) {
    float z = texelFetch(depth,p,0).r;
    vec4 view = gbufferProjectionInverse * vec4(0,0,z*2.0-1.0,1);
    return -view.z/view.w;
}
void hbVisibleLayers(ivec2 p, out vec4 bed, out vec4 front) {
    hbLayers(p,bed,front);
    if (texelFetch(depthtex1,p,0).r < 1.0) {
        bed = vec4(0);
        if (front.w >= hbNativeZ(p,depthtex1)) front = vec4(0);
    }
    if (texelFetch(depthtex0,p,0).r < 1.0 && front.w <= hbNativeZ(p,depthtex0)+1.0)
        front = vec4(0);
}
vec3 hbViewPosition(ivec2 pixel, float axial) {
    vec2 uv = (vec2(pixel)+0.5)/vec2(textureSize(colortex17,0));
    vec3 ray = (gbufferProjectionInverse*vec4(2.0*uv-1.0,0,1)).xyz;
    return ray*(axial/-ray.z);
}
