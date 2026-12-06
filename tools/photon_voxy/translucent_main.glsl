void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec4 native = texelFetch(colortex13,pixel,0);
    fragment_color = native;
    gbuffer_data = vec4(0);
    vec4 bed, front;
    if (texelFetch(depthtex1,pixel,0).r < 1.0 || !hbLayers(pixel,bed,front) || front.w <= 0.0) return;
    float depth0 = texelFetch(depthtex0,pixel,0).r;
    // Photon c1 treats only a layer more than one block behind native translucency as distinct.
    if (depth0 < 1.0 && front.w <= screen_to_view_space_depth(gbufferProjectionInverse, depth0) + 1.0) return;
    uint word = uint(front.z);
    bool water = (word & (2u<<16)) != 0u;
    vec3 rgb = hbRgb(front.x);
    VoxyFragmentParameters p;
    p.sampledColour = vec4(water ? vec3(1) : rgb, float((word>>8)&255u)/255.0);
    p.tinting = vec4(water ? rgb : vec3(1),1);
    p.customId = 10000u + (word&255u);
    p.lightMap = hbLight(front.y);
    p.normal = decode_unit_vector(hbNormal(front.y));
    vec2 uv = gl_FragCoord.xy * view_pixel_size / taau_render_scale;
    vec3 ray = screen_to_view_space(gbufferProjectionInverse,vec3(uv,0.5),true);
    ray /= -ray.z;
    p.positionView = ray * front.w;
    p.thickness = length(ray)*max((bed.w > 0.0 ? bed.w : hbRadius())-front.w,0.0);
    voxy_emitFragment(p);
    // Native voxy.json uses ONE / ONE_MINUS_SRC_ALPHA for colortex13.
    fragment_color = native + fragment_color * (1.0-native.a);
}
