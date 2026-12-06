/* RENDERTARGETS: 1,19,20 */
#include "/include/global.glsl"
uniform sampler2D colortex1;
uniform sampler2D depthtex1;
uniform mat4 gbufferProjection;
uniform mat4 gbufferProjectionInverse;
uniform mat4 gbufferModelViewInverse;
uniform vec2 taa_offset;
uniform vec3 cameraPosition;
#include "/include/horizon/sample.glsl"
#include "/include/utility/encoding.glsl"
layout(location=0) out vec4 gbuffer;
layout(location=1) out float opaqueDepth;
layout(location=2) out float translucentDepth;

float hbDepth(float z, float radius) {
    // Near = 1 for the virtual camera. Only the native depth consumers need this conversion.
    return min(0.99999994, radius/(radius-1.0)*(1.0-1.0/max(z,1.0)));
}
void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    gbuffer = texelFetch(colortex1,pixel,0);
    opaqueDepth = translucentDepth = 1.0;
    if (texelFetch(depthtex1,pixel,0).r < 1.0) return;
    vec4 bed, front;
    if (!hbLayers(pixel,bed,front)) return;
    float radius = max(2.0, hbRadius());
    if (bed.w > 0.0) {
        vec3 color = hbRgb(bed.x);
        float mask = float(uint(bed.z)&255u)/255.0;
        gbuffer = vec4(pack_unorm_2x8(color.rg),pack_unorm_2x8(color.b,mask),
                       pack_unorm_2x8(hbNormal(bed.y)),pack_unorm_2x8(hbLight(bed.y)));
        opaqueDepth = hbDepth(bed.w,radius);
    }
    translucentDepth = front.w > 0.0 ? hbDepth(front.w,radius) : opaqueDepth;
}
