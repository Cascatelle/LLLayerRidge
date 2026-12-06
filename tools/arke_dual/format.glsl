#ifndef HORIZON_VOXY_FORMAT
#define HORIZON_VOXY_FORMAT
uniform sampler2D colortex17;
uniform sampler2D colortex18;

bool hbActive() {
    vec4 header = texelFetch(colortex17, ivec2(0), 0);
    if (header.r <= 1.0 || header.gba != vec3(0.0)) return false;
    vec4 format = texelFetch(colortex17, ivec2(4,0), 0);
    return format.x == 2.0 && format.y > 1.0 && format.z >= 1.0 && format.w == -4096.0 &&
        format == texelFetch(colortex18, ivec2(4,0), 0) &&
        header == texelFetch(colortex18, ivec2(0), 0);
}

float hbRadius() { return texelFetch(colortex17, ivec2(0), 0).r; }
mat4 hbProjection(mat4 base, float n, float f) {
    base[2][2] = (f+n)/(n-f);
    base[3][2] = (2.0*n*f)/(n-f);
    return base;
}
#endif
