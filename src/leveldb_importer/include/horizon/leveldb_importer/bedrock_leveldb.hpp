#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>

namespace horizon::leveldb_importer {

struct SubChunkKey {
    std::int32_t chunkX{};
    std::int32_t chunkZ{};
    std::int32_t dimension{};
    std::int8_t subChunkY{};

    std::uint8_t tag{47};
    bool operator==(const SubChunkKey&) const = default;
};

struct RawSubChunkRecord {
    SubChunkKey key;
    std::uint64_t sequence{};
    std::span<const std::uint8_t> payload; // Valid for the duration of the callback.
    bool completeWal{true};
};

struct LevelDbStats {
    std::uint64_t sstables{}, walFiles{};
    std::uint64_t rawBlocks{}, snappyBlocks{}, zlibBlocks{}, zlibRawBlocks{};
    std::uint64_t records{}, filtered{}, tombstones{}, incompleteWalTails{};
    std::uint64_t dataBlocks{}, bloomRejectedBlocks{}, restartSeeks{}, walBytesRead{};
};

[[nodiscard]] std::optional<SubChunkKey> parseSubChunkKey(std::span<const std::uint8_t> key);

class BedrockLevelDb {
public:
    explicit BedrockLevelDb(std::filesystem::path dbDirectory);
    using Visitor = std::function<bool(const RawSubChunkRecord&)>;
    using Filter = std::function<bool(const SubChunkKey&)>;
    enum class ScanOrder { Key, Tile };

    // Returning false stops enumeration. A nonempty prefix list limits the scan to those
    // columns; exactDimension also enables user-key Bloom probes for narrow requests.
    [[nodiscard]] LevelDbStats forEachSubChunk(
        const Visitor& visit, const Filter& filter = {}, std::stop_token stop = {},
        std::span<const std::uint64_t> sortedChunkPrefixes = {}, const Visitor& biomeVisitor = {},
        ScanOrder order = ScanOrder::Key, std::optional<std::int32_t> exactDimension = {}) const;

private:
    std::filesystem::path directory_;
};

} // namespace horizon::leveldb_importer
