#ifndef HORIZON_DUAL_GEOMETRY
#define HORIZON_DUAL_GEOMETRY

float hbViewDepth(float depth, float radius) {
    return radius / (radius - depth * (radius - 1.0));
}

vec3 hbWorldNormal(float word) {
    vec2 oct = hbNormal(word) * 2.0 - 1.0;
    vec3 normal = vec3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    normal.xy -= mix(vec2(-1.0), vec2(1.0), greaterThanEqual(normal.xy,vec2(0.0))) * clamp(-normal.z,0.0,1.0);
    return normalize(normal);
}
#endif
