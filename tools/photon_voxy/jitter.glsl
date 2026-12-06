// NDC in the active viewport. Photon applies jitter after scaling for TAAU.
vec2 hbJitter() {
#if defined TAA && defined TAAU
    return taa_offset / taau_render_scale;
#elif defined TAA
    return 0.66 * taa_offset;
#else
    return vec2(0.0);
#endif
}
