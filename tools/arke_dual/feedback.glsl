/* RENDERTARGETS: 21 */
@HB_SETTINGS@#include "/include/horizon/format.glsl"
uniform int frameCounter;
layout(location=0) out vec4 timing;
void main() {
@HB_MODE@
    timing = hbActive() ? vec4(texelFetch(colortex17,ivec2(4,0),0).z, float(frameCounter), mode, -8192.0)
                        : vec4(0.0);
}
