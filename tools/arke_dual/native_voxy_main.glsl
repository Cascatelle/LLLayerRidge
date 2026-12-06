#include "/include/horizon/layers.glsl"
#include "/include/horizon/custom_id.glsl"
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    @COPY_TARGETS@
    vec4 bed,front;
    hbVisibleLayers(p,bed,front);
#ifdef HB_TRANSLUCENT
    vec4 layer = front;
#else
    vec4 layer = bed;
#endif
    if (layer.w <= 0.0) return;
    uint word = uint(layer.z);
    uint id = word & 255u;
    float coverage = float((word >> 8u) & 255u)/255.0;
    VoxyFragmentParameters sampleData;
    sampleData.position = hbViewPosition(p,layer.w);
    sampleData.normal = mat3(gbufferModelView)*hbWorldNormal(layer.y);
    sampleData.lightMap = hbLight(layer.y)/1.06667 + 0.03125;
    sampleData.tinting = vec4(1.0);
    sampleData.customId = hbCustomId(id);
    sampleData.sampledColour = vec4(hbRgb(layer.x),1.0);
    sampleData.thickness = 0.0;
#ifdef HB_TRANSLUCENT
    bool water = (word & (2u << 16u)) != 0u;
    if (water) sampleData.customId = hbCustomId(1u);
    // Projected float depths can coincide well before these linear Z values do.
    float backZ = bed.w;
    if (backZ <= 0.0 && texelFetch(depthtex1,p,0).r < 1.0)
        backZ = hbNativeZ(p,depthtex1);
    sampleData.thickness = max(0.0,(backZ > 0.0 ? backZ : max(hbRadius(),layer.w))-layer.w)
                           * length(sampleData.position)/layer.w;
    sampleData.sampledColour.a = coverage;
    if (water) {
        // Native water treats the grayscale tile and its biome tint separately.
        // Preserve their RGB24 product, including the wave tile's brightness.
        vec3 rgb = sampleData.sampledColour.rgb;
        float value = max(rgb.r,max(rgb.g,rgb.b));
        sampleData.sampledColour.rgb = vec3(value);
        sampleData.tinting.rgb = rgb/max(value,1.0/255.0);
    }
#else
    sampleData.sampledColour.rgb *= pow(1.0 - 0.58*coverage,1.0/2.2);
#endif
    voxy_emitFragment(sampleData);
    @BLEND_OUTPUT@
}
