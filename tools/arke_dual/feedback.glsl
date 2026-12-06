/* RENDERTARGETS: 21 */
@HB_SETTINGS@#include "/include/horizon/format.glsl"
uniform int frameCounter;
uniform mat4 gbufferModelViewInverse, gbufferProjection;
layout(location=0) out vec4 timing;
void main() {
@HB_MODE@
    if (int(gl_FragCoord.x) == 1) {
        vec3 n = normalize(-gbufferModelViewInverse[2].xyz);
        vec2 oct = n.xy / dot(abs(n),vec3(1));
        if (n.z < 0.0) oct = (1.0-abs(oct.yx)) * mix(vec2(-1),vec2(1),greaterThanEqual(oct,vec2(0)));
        timing = hbActive() ? vec4(oct,gbufferProjection[0][0],gbufferProjection[1][1]) : vec4(0);
        return;
    }
    timing = hbActive() ? vec4(texelFetch(colortex17,ivec2(4,0),0).z, float(frameCounter), mode, -8192.0)
                        : vec4(0.0);
}
