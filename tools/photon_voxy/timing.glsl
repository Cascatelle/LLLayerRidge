/* RENDERTARGETS: 21 */
#include "/include/global.glsl"
#include "/include/horizon/format.glsl"
uniform int frameCounter;
layout(location=0) out vec4 timing;
void main() {
    float mode = 0.0;
#ifdef TAA
#ifdef TAAU
    mode = -taau_render_scale;
#else
    mode = 1.0;
#endif
#endif
    timing = hbActive() ? vec4(texelFetch(colortex17,ivec2(4,0),0).z, float(frameCounter), mode, -8192.0)
                        : vec4(0.0);
}
