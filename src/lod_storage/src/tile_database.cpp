#include "horizon/lod_storage/tile_database.hpp"

#include "horizon/lod_storage/tile_codec.hpp"
#include "offline_io/sqlite.hpp"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace horizon::lod_storage {
namespace {

using namespace offline_io;
using namespace lod;

constexpr int kHasGeometry = 8;
constexpr auto kPayloadColumns =
    "world_hash, dimension, lod, tile_x, tile_z, format_version, coverage_summary, revision, world_epoch, "
    "uncompressed_bytes, payload";
constexpr auto kSummaryColumn = "coverage_summary & 8";

int coverageSummary(const LodTile& tile) {
    int summary = tile.spans.empty() ? 0 : kHasGeometry;
    for (const auto coverage : tile.coverage) {
        summary |= 1 << static_cast<int>(coverage);
    }
    return summary;
}

void bindWorld(Statement& statement, std::uint64_t worldHash, std::int32_t dimension) {
    statement.integer(1, std::bit_cast<std::int64_t>(worldHash));
    statement.integer(2, dimension);
}

void bindLevel(Statement& statement, std::uint64_t worldHash, std::int32_t dimension, std::uint8_t level) {
    if (level > kMaxLod) {
        throw std::invalid_argument("Unsupported tile LOD");
    }
    bindWorld(statement, worldHash, dimension);
    statement.integer(3, level);
}

void bindKey(Statement& statement, const TileKey& key) {
    bindLevel(statement, key.worldHash, key.dimension, key.lod);
    statement.integer(4, key.tileX);
    statement.integer(5, key.tileZ);
}

template <class T>
T column(const Statement& statement, int index) {
    const auto value = statement.integer(index);
    if (!std::in_range<T>(value)) {
        throw std::runtime_error("SQLite tile metadata is out of range");
    }
    return static_cast<T>(value);
}

std::uint8_t levelColumn(const Statement& statement, int index) {
    const auto level = column<std::uint8_t>(statement, index);
    if (level > kMaxLod) {
        throw std::runtime_error("Unsupported SQLite tile LOD");
    }
    return level;
}

LodTile readTile(const Statement& statement) {
    if (statement.integer(5) != kTileFormatVersion) {
        throw std::runtime_error("Unsupported SQLite tile format version");
    }
    const auto expectedSize = column<std::size_t>(statement, 9);
    auto tile = TileCodec::decode(statement.blob(10), expectedSize);
    const TileKey key{std::bit_cast<std::uint64_t>(statement.integer(0)), column<std::int32_t>(statement, 1),
        levelColumn(statement, 2), column<std::int32_t>(statement, 3), column<std::int32_t>(statement, 4)};
    if (tile.key != key || tile.revision != std::bit_cast<std::uint64_t>(statement.integer(7)) ||
        tile.worldEpoch != statement.integer(8) || coverageSummary(tile) != statement.integer(6)) {
        throw std::runtime_error("SQLite tile metadata does not match the payload");
    }
    return tile;
}

} // namespace

struct TileDatabase::Impl {
    Impl(const std::filesystem::path& path, DatabaseMode mode)
        : db(openSql(path, mode == DatabaseMode::ReadOnly ? SQLITE_OPEN_READONLY :
              SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)), writable(mode == DatabaseMode::ReadWrite) {
        sqlExec(db.get(), "PRAGMA busy_timeout=5000; PRAGMA temp_store=MEMORY;");
        if (writable) {
            Statement journal(db.get(), "PRAGMA journal_mode=WAL");
            if (!journal.step() || journal.text(0) != "wal") {
                throw std::runtime_error("Unable to enable SQLite WAL for the tile cache");
            }
            journal.run();
            sqlExec(db.get(), "PRAGMA synchronous=NORMAL;"
                "CREATE TABLE IF NOT EXISTS tiles ("
                "world_hash INTEGER NOT NULL, dimension INTEGER NOT NULL, lod INTEGER NOT NULL,"
                "tile_x INTEGER NOT NULL, tile_z INTEGER NOT NULL, format_version INTEGER NOT NULL,"
                "coverage_summary INTEGER NOT NULL, revision INTEGER NOT NULL, world_epoch INTEGER NOT NULL,"
                "uncompressed_bytes INTEGER NOT NULL, payload BLOB NOT NULL,"
                "PRIMARY KEY (world_hash, dimension, lod, tile_x, tile_z)) WITHOUT ROWID");
            // Capture pre-1.0 cache keys exactly once, without touching their terrain.
            sqlExec(db.get(), "CREATE TABLE IF NOT EXISTS biome_backfill AS SELECT world_hash,dimension,tile_x,tile_z "
                "FROM tiles WHERE lod=0; CREATE UNIQUE INDEX IF NOT EXISTS pending_biomes "
                "ON biome_backfill(world_hash,dimension,tile_x,tile_z)");
        }
    }

    ~Impl() {
        if (writable) {
            sqlite3_wal_checkpoint_v2(db.get(), "main", SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
        }
    }

    Sqlite db;
    bool writable;
    mutable std::mutex mutex;
};

TileDatabase::TileDatabase(const std::filesystem::path& path, DatabaseMode mode)
    : impl_(std::make_unique<Impl>(path, mode)) {}

TileDatabase::~TileDatabase() = default;

std::vector<TileKey> TileDatabase::pendingBiomeBackfill(std::uint64_t world, std::int32_t dim) const {
    std::lock_guard lock(impl_->mutex);
    Statement read(impl_->db.get(), "SELECT tile_x,tile_z FROM biome_backfill WHERE world_hash=? AND dimension=?");
    bindWorld(read,world,dim);
    std::vector<TileKey> result;
    while (read.step()) result.push_back({world, dim, 0, column<std::int32_t>(read,0), column<std::int32_t>(read,1)});
    return result;
}

void TileDatabase::finishBiomeBackfill(std::span<const TileKey> keys) {
    if (keys.empty()) return;
    std::lock_guard lock(impl_->mutex);
    Transaction transaction(impl_->db.get());
    Statement remove(impl_->db.get(), "DELETE FROM biome_backfill WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    for (const auto& key : keys) {
        bindWorld(remove,key.worldHash,key.dimension);
        remove.integer(3,key.tileX);
        remove.integer(4,key.tileZ);
        remove.run();
        remove.reset();
    }
    transaction.commit();
}

void TileDatabase::putBatch(std::span<const LodTile> tiles) {
    if (tiles.empty()) {
        return;
    }
    std::vector<EncodedTile> encoded;
    encoded.reserve(tiles.size());
    for (const auto& tile : tiles) {
        encoded.push_back(TileCodec::encode(tile));
    }
    std::lock_guard lock(impl_->mutex);
    auto* db = impl_->db.get();
    Transaction transaction(db);
    const auto sql = std::string("INSERT INTO tiles (") + kPayloadColumns + ") VALUES(?,?,?,?,?,?,?,?,?,?,?) "
        "ON CONFLICT(world_hash, dimension, lod, tile_x, tile_z) DO UPDATE SET "
        "format_version=excluded.format_version, coverage_summary=excluded.coverage_summary,"
        "revision=excluded.revision, world_epoch=excluded.world_epoch,"
        "uncompressed_bytes=excluded.uncompressed_bytes, payload=excluded.payload";
    Statement put(db, sql.c_str());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const auto& tile = tiles[i];
        bindKey(put, tile.key);
        put.integer(6, kTileFormatVersion);
        put.integer(7, coverageSummary(tile));
        put.integer(8, std::bit_cast<std::int64_t>(tile.revision));
        put.integer(9, tile.worldEpoch);
        put.integer(10, static_cast<std::int64_t>(encoded[i].uncompressedBytes));
        put.blob(11, encoded[i].payload);
        put.run();
        put.reset();
    }
    transaction.commit();
}

std::optional<LodTile> TileDatabase::getTile(TileKey key) const {
    std::lock_guard lock(impl_->mutex);
    const auto sql = std::string("SELECT ") + kPayloadColumns +
        " FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=?";
    Statement read(impl_->db.get(), sql.c_str());
    bindKey(read, key);
    return read.step() ? std::optional{readTile(read)} : std::nullopt;
}

std::vector<LodTile> TileDatabase::queryRect(std::uint64_t worldHash, std::int32_t dimension, std::uint8_t level,
    std::int32_t minTileX, std::int32_t minTileZ, std::int32_t maxTileX, std::int32_t maxTileZ) const {
    std::lock_guard lock(impl_->mutex);
    const auto sql = std::string("SELECT ") + kPayloadColumns +
        " FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x BETWEEN ? AND ?"
        " AND tile_z BETWEEN ? AND ? ORDER BY tile_x, tile_z";
    Statement read(impl_->db.get(), sql.c_str());
    bindLevel(read, worldHash, dimension, level);
    read.integer(4, minTileX);
    read.integer(5, maxTileX);
    read.integer(6, minTileZ);
    read.integer(7, maxTileZ);
    std::vector<LodTile> tiles;
    while (read.step()) {
        tiles.push_back(readTile(read));
    }
    return tiles;
}

DatabaseStats TileDatabase::stats(std::optional<std::int32_t> dimension) const {
    std::lock_guard lock(impl_->mutex);
    const auto sql = std::string("SELECT lod, COUNT(*), SUM(length(payload)), SUM(uncompressed_bytes) FROM tiles") +
        (dimension ? " WHERE dimension=?" : "") + " GROUP BY lod";
    Statement read(impl_->db.get(), sql.c_str());
    if (dimension) {
        read.integer(1, *dimension);
    }
    DatabaseStats result;
    while (read.step()) {
        const auto count = column<std::uint64_t>(read, 1);
        result.tilesPerLod[levelColumn(read, 0)] = count;
        result.tileCount += count;
        result.compressedBytes += column<std::uint64_t>(read, 2);
        result.uncompressedBytes += column<std::uint64_t>(read, 3);
    }
    return result;
}

std::vector<TileKey> TileDatabase::keys(std::uint64_t worldHash, std::int32_t dimension, std::uint8_t level) const {
    std::lock_guard lock(impl_->mutex);
    Statement read(impl_->db.get(), "SELECT tile_x,tile_z FROM tiles WHERE world_hash=? AND dimension=? AND lod=?");
    bindLevel(read, worldHash, dimension, level);
    std::vector<TileKey> keys;
    while (read.step()) {
        keys.push_back({worldHash, dimension, level, column<std::int32_t>(read, 0), column<std::int32_t>(read, 1)});
    }
    return keys;
}

std::vector<TileBounds> TileDatabase::terrainBounds(std::int32_t dimension) const {
    std::lock_guard lock(impl_->mutex);
    const auto sql = std::string("SELECT world_hash,lod,MIN(tile_x),MIN(tile_z),MAX(tile_x),MAX(tile_z),COUNT(*) "
        "FROM tiles WHERE dimension=? AND ") + kSummaryColumn + " GROUP BY world_hash,lod ORDER BY world_hash,lod";
    Statement read(impl_->db.get(), sql.c_str());
    read.integer(1, dimension);
    std::vector<TileBounds> result;
    while (read.step()) {
        result.push_back({std::bit_cast<std::uint64_t>(read.integer(0)), levelColumn(read, 1),
            column<std::int32_t>(read, 2), column<std::int32_t>(read, 3), column<std::int32_t>(read, 4),
            column<std::int32_t>(read, 5), column<std::uint64_t>(read, 6)});
    }
    return result;
}

std::optional<TileKey> TileDatabase::nearestTerrainTile(std::uint64_t worldHash, std::int32_t dimension,
    std::uint8_t level, std::int32_t tileX, std::int32_t tileZ) const {
    std::lock_guard lock(impl_->mutex);
    const auto sql = std::string("SELECT tile_x,tile_z FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND ")
        + kSummaryColumn + " ORDER BY abs(tile_x - ?) + abs(tile_z - ?), tile_x, tile_z LIMIT 1";
    Statement read(impl_->db.get(), sql.c_str());
    bindKey(read, {worldHash, dimension, level, tileX, tileZ});
    if (!read.step()) {
        return std::nullopt;
    }
    return TileKey{worldHash, dimension, level, column<std::int32_t>(read, 0), column<std::int32_t>(read, 1)};
}

void TileDatabase::replaceWorldFrom(const std::filesystem::path& stagingPath, std::uint64_t worldHash,
    std::int32_t dimension) {
    std::lock_guard lock(impl_->mutex);
    auto* db = impl_->db.get();
    {
        Statement attach(db, "ATTACH DATABASE ? AS incoming");
        attach.text(1, pathUtf8(stagingPath));
        attach.run();
    }
    try {
        Transaction transaction(db);
        Statement clean(db, "DELETE FROM main.biome_backfill WHERE world_hash=? AND dimension=?");
        bindWorld(clean, worldHash, dimension);
        clean.run();
        Statement remove(db, "DELETE FROM main.tiles WHERE world_hash=? AND dimension=?");
        bindWorld(remove, worldHash, dimension);
        remove.run();
        const auto sql = std::string("INSERT INTO main.tiles (") + kPayloadColumns + ") SELECT " + kPayloadColumns +
            " FROM incoming.tiles WHERE world_hash=? AND dimension=?";
        Statement insert(db, sql.c_str());
        bindWorld(insert, worldHash, dimension);
        insert.run();
        transaction.commit();
    } catch (...) {
        sqlite3_exec(db, "DETACH DATABASE incoming", nullptr, nullptr, nullptr);
        throw;
    }
    sqlExec(db, "DETACH DATABASE incoming");
}

struct AsyncTileStore::Impl {
    Impl(std::filesystem::path file, std::size_t capacity) : path(std::move(file)), queue(capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("Async tile queue capacity must be positive");
        }
        worker = std::thread([this] { write(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        worker.join();
    }

    void write() noexcept {
        try {
            TileDatabase db(path);
            std::vector<LodTile> batch;
            batch.reserve(std::min<std::size_t>(queue.size(), 8));
            for (;;) {
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [this] { return queued != 0 || stopping; });
                    if (queued == 0 && stopping) {
                        return;
                    }
                    const auto count = std::min(queued, batch.capacity());
                    for (std::size_t i = 0; i < count; ++i) {
                        batch.push_back(std::move(*queue[head]));
                        queue[head].reset();
                        head = (head + 1) % queue.size();
                    }
                    queued -= count;
                }
                db.putBatch(batch);
                const auto count = batch.size();
                batch.clear();
                {
                    std::lock_guard lock(mutex);
                    outstanding -= count;
                }
                drained.notify_all();
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                failure = std::current_exception();
            }
            drained.notify_all();
        }
    }

    std::filesystem::path path;
    std::vector<std::optional<LodTile>> queue;
    std::mutex mutex;
    std::condition_variable changed;
    std::condition_variable drained;
    std::size_t head{}, queued{}, outstanding{};
    std::exception_ptr failure;
    bool stopping{};
    std::thread worker;
};

AsyncTileStore::AsyncTileStore(std::filesystem::path path, std::size_t capacity)
    : impl_(std::make_unique<Impl>(std::move(path), capacity)) {}

AsyncTileStore::~AsyncTileStore() = default;

bool AsyncTileStore::tryEnqueue(LodTile&& tile) {
    std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock || impl_->failure || impl_->stopping || impl_->outstanding == impl_->queue.size()) {
        return false;
    }
    const auto tail = (impl_->head + impl_->queued) % impl_->queue.size();
    impl_->queue[tail].emplace(std::move(tile));
    ++impl_->queued;
    ++impl_->outstanding;
    lock.unlock();
    impl_->changed.notify_one();
    return true;
}

void AsyncTileStore::flush() {
    std::unique_lock lock(impl_->mutex);
    impl_->drained.wait(lock, [this] { return impl_->outstanding == 0 || impl_->failure; });
    if (impl_->failure) {
        std::rethrow_exception(impl_->failure);
    }
}

} // namespace horizon::lod_storage
