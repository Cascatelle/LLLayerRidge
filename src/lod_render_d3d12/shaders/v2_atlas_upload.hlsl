ByteAddressBuffer packedFaces : register(t0);
#ifdef ATLAS_WIDE
RWTexture2DArray<uint4> atlasMips[160] : register(u0); // 32 pages of five mips
#else
RWTexture2DArray<uint4> atlasMips[5] : register(u0);
#endif

[numthreads(8, 8, 1)]
void CSScatterAtlas(uint3 tid : SV_DispatchThreadID) {
    uint address = tid.z * (341u * 4u);
#ifdef ATLAS_WIDE
    uint pageStart = (tid.z / 2048u) * 5u;
    tid.z %= 2048u;
#else
    uint pageStart = 0u;
#endif
    [unroll] for (uint mip = 0; mip < 5; ++mip) {
        uint width = 16u >> mip;
        if (all(tid.xy < width)) {
            uint rgba = packedFaces.Load(address + (tid.y * width + tid.x) * 4u);
            atlasMips[NonUniformResourceIndex(pageStart + mip)][tid] = (rgba >> uint4(0u, 8u, 16u, 24u)) & 255u;
        }
        address += width * width * 4u;
    }
}
