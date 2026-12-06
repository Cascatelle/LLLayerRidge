uniform mat4 gbufferModelViewInverse,gbufferProjection,gbufferProjectionInverse;
uniform vec3 cameraPosition;
uniform sampler2D depthtex0,depthtex1;
#include "/include/horizon/layers.glsl"
/* RENDERTARGETS: 19,20 */
layout(location=0) out float opaqueDepth;
layout(location=1) out float frontDepth;
void main() {
    vec4 bed,front;
    hbVisibleLayers(ivec2(gl_FragCoord.xy),bed,front);
    opaqueDepth = bed.w > 0.0 ? hbDepth(bed.w,hbRadius()) : 1.0;
    frontDepth = front.w > 0.0 ? hbDepth(front.w,hbRadius()) : opaqueDepth;
}
