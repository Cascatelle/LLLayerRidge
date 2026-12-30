// D3D12 DispatchMesh：单轴 < 64K，三轴乘积 <= 2^22。小批次保持一维，
// 大批次每行 1024 组，最多 4096 行。最后一行的空组不读取绘制数据。
static const uint kMeshRow = 1024u;
static const uint kMeshAxisMax = 65535u;
static const uint kQuadsPerGroup = 32u;
static const uint kSpansPerAsGroup = 32u;

// 与渲染器的 kDrawCountBytes/kDispatchStride 同步：计数区后接 {x, y, z, 有效区间数}。
static const uint kDrawBins = 8u;
static const uint kDispatchSize = 16u;
static const uint kSpanCountOffset = 12u;

uint meshDispatchOffset(uint bin) {
    return kDrawBins * 4u + bin * kDispatchSize;
}

uint3 meshGrid(uint groups) {
    return groups <= kMeshAxisMax ? uint3(groups, 1, 1) : uint3(kMeshRow, (groups + kMeshRow - 1u) / kMeshRow, 1);
}

uint meshGroupIndex(uint3 gid) {
    return gid.x + gid.y * kMeshRow;
}

uint meshGroupSize(uint count, uint first) {
    return first < count ? min(kQuadsPerGroup, count - first) : 0u;
}
