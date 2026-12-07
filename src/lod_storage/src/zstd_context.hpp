#pragma once

#include <memory>
#include <zstd.h>

namespace horizon::lod_storage::detail {
inline ZSTD_CCtx* compressor() {
    thread_local const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx{ZSTD_createCCtx(), ZSTD_freeCCtx};
    if (!ctx) throw std::bad_alloc{};
    return ctx.get();
}
inline ZSTD_DCtx* decompressor() {
    thread_local const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx{ZSTD_createDCtx(), ZSTD_freeDCtx};
    if (!ctx) throw std::bad_alloc{};
    return ctx.get();
}
}
