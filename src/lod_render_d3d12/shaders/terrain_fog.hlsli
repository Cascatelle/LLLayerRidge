
float terrainFogRange(float distance, float start, float end, bool live) {
    float t = saturate((distance - start) / max(end - start, 0.001));

    return live ? t * smoothstep(0.0, 1.0, t) : t;
}

float terrainFogOpacity(float range) {
    return 1.0 - exp2(-5.5 * range * range);
}
