// Program metadata is selected once. Both runtime branches share the same framebuffer.
#if BLOCK_REFLECT_QUALITY >= 2 && RP_MODE >= 1
    #if SHADOW_QUALITY > -1
        /* RENDERTARGETS: 0,5,4,25,24 */
    #else
        /* RENDERTARGETS: 0,5,4,25 */
    #endif
#else
    #if SHADOW_QUALITY > -1
        /* RENDERTARGETS: 0,5,25,24 */
    #else
        /* RENDERTARGETS: 0,5,25 */
    #endif
#endif
