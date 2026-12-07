#include "horizon/lod_storage/tile_codec.hpp"

#include "offline_io/binary.hpp"

#include "zstd_context.hpp"

#include <algorithm>
#include <array>
#include <memory>

namespace horizon::lod_storage {
namespace {

using namespace offline_io;
using namespace lod;

constexpr std::array<std::uint8_t, 4> kMagic{'H', 'B', 'T', '1'};
constexpr std::size_t kSpanBytes = 12;

void require(bool valid, const char* message) {
    if (!valid) {
        throw std::runtime_error(message);
    }
}

void validateTile(const LodTile& tile) {
    require(tile.key.lod <= kMaxLod, "Invalid cached tile LOD");
    require(!tile.sampledSections || (tile.sampledSections->first <= tile.sampledSections->last &&
        tile.sampledSections->first >= -2048 && tile.sampledSections->last <= 2046),
        "Invalid cached tile section range");
    require(!tile.materialPalette.empty() && tile.materialPalette.size() <= kUnknownMaterialId &&
        !tile.biomePalette.empty() && tile.biomePalette.size() <= kUnknownMaterialId,
        "Invalid cached tile palette size");
    require(tile.columnSpanOffset.front() == 0 && tile.columnSpanOffset.back() == tile.spans.size() &&
        std::ranges::is_sorted(tile.columnSpanOffset), "Invalid cached tile offsets");
    for (std::size_t i = 0; i < tile.coverage.size(); ++i) {
        const auto spans = tile.columnSpans(i);
        require(tile.coverage[i] <= ColumnCoverage::Occupied &&
            (tile.coverage[i] != ColumnCoverage::KnownAir || spans.empty()) &&
            (tile.coverage[i] != ColumnCoverage::Occupied || !spans.empty()),
            "Invalid cached tile coverage");
        require(std::ranges::is_sorted(spans, {}, &HeightSpan::y0), "Unsorted cached tile spans");
        for (const auto& span : spans) {
            require(span.y0 < span.y1 && span.materialId < tile.materialPalette.size() &&
                span.biomeId < tile.biomePalette.size() && span.skyLight <= 15 && span.blockLight <= 15 &&
                (span.flags == 1 || span.flags == 2 || span.flags == 4), "Invalid cached tile span");
        }
    }
}

void writePalette(std::vector<std::uint8_t>& dest, const std::vector<std::string>& palette) {
    appendLe(dest, static_cast<std::uint32_t>(palette.size()));
    for (const auto& name : palette) {
        require(dest.size() <= kMaxTileBytes - sizeof(std::uint32_t) &&
            name.size() <= kMaxTileBytes - sizeof(std::uint32_t) - dest.size(),
            "Cached tile palette exceeds size limit");
        appendLe(dest, static_cast<std::uint32_t>(name.size()));
        const auto data = bytes(name);
        dest.insert(dest.end(), data.begin(), data.end());
    }
}

std::vector<std::string> readPalette(Cursor& source) {
    const auto count = source.le<std::uint32_t>();
    require(count != 0 && count <= kUnknownMaterialId && count <= source.remaining() / sizeof(std::uint32_t),
        "Invalid cached tile palette count");
    std::vector<std::string> palette;
    palette.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        palette.emplace_back(stringView(source.take(source.le<std::uint32_t>())));
    }
    return palette;
}

void checkZstd(std::size_t result) {
    if (ZSTD_isError(result) != 0) {
        throw std::runtime_error(std::string("Zstd tile frame: ") + ZSTD_getErrorName(result));
    }
}

} // namespace

EncodedTile TileCodec::encode(const lod::LodTile& tile) {
    require(tile.spans.size() <= (kMaxTileBytes - 8192) / kSpanBytes, "Cached tile has too many spans");
    validateTile(tile);
    std::vector<std::uint8_t> data(kMagic.begin(), kMagic.end());
    appendLe(data, kTileFormatVersion);
    appendLe(data, tile.key.worldHash);
    appendLe(data, tile.key.dimension);
    appendLe(data, tile.key.lod);
    appendLe(data, tile.key.tileX);
    appendLe(data, tile.key.tileZ);
    appendLe(data, tile.worldEpoch);
    appendLe(data, tile.revision);
    appendLe(data, static_cast<std::uint8_t>(tile.sampledSections.has_value()));
    if (tile.sampledSections) {
        appendLe(data, tile.sampledSections->first);
        appendLe(data, tile.sampledSections->last);
    }
    for (const auto coverage : tile.coverage) {
        appendLe(data, static_cast<std::uint8_t>(coverage));
    }
    for (const auto offset : tile.columnSpanOffset) {
        appendLe(data, offset);
    }
    appendLe(data, static_cast<std::uint32_t>(tile.spans.size()));
    for (const auto& span : tile.spans) {
        appendLe(data, span.y0);
        appendLe(data, span.y1);
        appendLe(data, span.materialId);
        appendLe(data, span.biomeId);
        appendLe(data, span.skyLight);
        appendLe(data, span.blockLight);
        appendLe(data, span.flags);
        appendLe(data, span.shape);
    }
    writePalette(data, tile.materialPalette);
    writePalette(data, tile.biomePalette);

    auto* context = detail::compressor();
    require(context != nullptr, "Unable to create Zstd tile compression context");
    checkZstd(ZSTD_CCtx_setParameter(context, ZSTD_c_compressionLevel, ZSTD_CLEVEL_DEFAULT));
    checkZstd(ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1));
    EncodedTile result{std::vector<std::uint8_t>(ZSTD_compressBound(data.size())), data.size()};
    const auto size = ZSTD_compress2(context, result.payload.data(), result.payload.size(),
        data.data(), data.size());
    checkZstd(size);
    result.payload.resize(size);
    return result;
}

lod::LodTile TileCodec::decode(Bytes payload, std::size_t uncompressedBytes) {
    constexpr auto minimum = 46 + lod::kTileColumnCount + sizeof(std::uint32_t) * (lod::kTileColumnCount + 6);
    require(uncompressedBytes >= minimum && uncompressedBytes <= kMaxTileBytes &&
        !payload.empty() && payload.size() <= ZSTD_compressBound(uncompressedBytes),
        "Invalid cached tile frame size");
    require(ZSTD_getFrameContentSize(payload.data(), payload.size()) == uncompressedBytes &&
        ZSTD_findFrameCompressedSize(payload.data(), payload.size()) == payload.size(),
        "Invalid Zstd tile frame size or trailing bytes");
    std::vector<std::uint8_t> decoded(uncompressedBytes);
    const auto size = ZSTD_decompressDCtx(detail::decompressor(), decoded.data(), decoded.size(), payload.data(), payload.size());
    checkZstd(size);
    require(size == decoded.size(), "Wrong decompressed tile size");
    Cursor source(decoded);
    require(std::ranges::equal(source.take(kMagic.size()), kMagic), "Invalid cached tile magic");
    require(source.le<std::uint32_t>() == kTileFormatVersion, "Unsupported cached tile format");
    LodTile tile;
    tile.key = {source.le<std::uint64_t>(), source.le<std::int32_t>(), source.le<std::uint8_t>(),
        source.le<std::int32_t>(), source.le<std::int32_t>()};
    tile.worldEpoch = source.le<std::int64_t>();
    tile.revision = source.le<std::uint64_t>();
    const auto hasRange = source.le<std::uint8_t>();
    require(hasRange <= 1, "Invalid cached tile section marker");
    if (hasRange != 0) {
        tile.sampledSections = SectionRange{source.le<std::int16_t>(), source.le<std::int16_t>()};
    }
    for (auto& coverage : tile.coverage) {
        coverage = static_cast<ColumnCoverage>(source.le<std::uint8_t>());
    }
    for (auto& offset : tile.columnSpanOffset) {
        offset = source.le<std::uint32_t>();
    }
    const auto spanCount = source.le<std::uint32_t>();
    require(spanCount <= source.remaining() / kSpanBytes && spanCount == tile.columnSpanOffset.back(),
        "Invalid cached tile span count");
    tile.spans.reserve(spanCount);
    for (std::uint32_t i = 0; i < spanCount; ++i) {
        tile.spans.push_back({source.le<std::int16_t>(), source.le<std::int16_t>(), source.le<std::uint16_t>(),
            source.le<std::uint16_t>(), source.le<std::uint8_t>(), source.le<std::uint8_t>(),
            source.le<std::uint8_t>(), source.le<std::uint8_t>()});
    }
    tile.materialPalette = readPalette(source);
    tile.biomePalette = readPalette(source);
    require(source.remaining() == 0, "Trailing cached tile bytes");
    validateTile(tile);
    return tile;
}

} // namespace horizon::lod_storage
