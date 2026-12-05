// The offscreen terrain pass and host-sky replacement must use the same transmittance.
float terrainFogRange(float distance, float start, float end, bool live) {
    float t = saturate((distance - start) / max(end - start, 0.001));
    // Delay scattering inside the native transition while preserving the selected far endpoint.
    return live ? t * smoothstep(0.0, 1.0, t) : t;
}

float terrainFogOpacity(float range) {
    return 1.0 - exp2(-5.5 * range * range);
}
