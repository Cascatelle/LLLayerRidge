    float mode = 0.0;
#ifdef TAA
#ifdef TAAU
    mode = -taau_render_scale;
#else
    mode = 1.0;
#endif
#endif
