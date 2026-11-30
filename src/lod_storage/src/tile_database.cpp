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
constexpr int kMissingColumns = 16;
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

class BadPayload : public std::runtime_error { using std::runtime_error::runtime_error; };
class UnsupportedPayload : public std::runtime_error { using std::runtime_error::runtime_error; };

LodTile readTile(const Statement& statement) {
    std::int64_t advertisedVersion{};
    try {
        advertisedVersion = statement.integer(5);
        const auto expectedSize = column<std::size_t>(statement, 9);
        auto tile = TileCodec::decode(statement.blob(10), expectedSize);
        const TileKey key{std::bit_cast<std::uint64_t>(statement.integer(0)), column<std::int32_t>(statement, 1),
            levelColumn(statement, 2), column<std::int32_t>(statement, 3), column<std::int32_t>(statement, 4)};
        if (tile.key != key || tile.revision != std::bit_cast<std::uint64_t>(statement.integer(7)) ||
            tile.worldEpoch != statement.integer(8) || coverageSummary(tile) != (statement.integer(6) & ~kMissingColumns)) {
            throw std::runtime_error("SQLite tile metadata does not match the payload");
        }
        return tile;
    } catch (const std::runtime_error& e) {
        // A valid current payload carries its own checked version. Preserve data
        // advertised by a newer writer when this reader cannot decode it.
        if (advertisedVersion > kTileFormatVersion) throw UnsupportedPayload(e.what());
        throw BadPayload(e.what());
    }

}

} // namespace

struct TileDatabase::Impl {
    Impl(const std::filesystem::path& path, DatabaseMode mode)
        : db(openSql(path, mode == DatabaseMode::ReadOnly ? SQLITE_OPEN_READONLY :
              SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)), writable(mode == DatabaseMode::ReadWrite) {
        sqlExec(db.get(), "PRAGMA busy_timeout=5000; PRAGMA temp_store=MEMORY;");
        if (writable) {
            Statement journal(db.get(), "PRAGMA journal_mode=WAL");
            if (!journal.step() || journal.text(0) != (path == ":memory:" ? "memory" : "wal")) {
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
            Transaction upgrade(db.get());
            // Capture pre-1.0 cache keys exactly once, without touching their terrain.
            sqlExec(db.get(), "CREATE TABLE IF NOT EXISTS biome_backfill AS SELECT world_hash,dimension,tile_x,tile_z "
                "FROM tiles WHERE lod=0; CREATE UNIQUE INDEX IF NOT EXISTS pending_biomes "
                "ON biome_backfill(world_hash,dimension,tile_x,tile_z)");
            sqlExec(db.get(),"CREATE TABLE IF NOT EXISTS surface_details (world_hash INTEGER,dimension INTEGER,"
                "tile_x INTEGER,tile_z INTEGER,PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            sqlExec(db.get(), "CREATE TABLE IF NOT EXISTS generated_columns (world_hash INTEGER, dimension INTEGER,"
                "tile_x INTEGER, tile_z INTEGER, mask INTEGER NOT NULL,"
                "PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            Statement version(db.get(), "PRAGMA user_version");
            if (!version.step()) throw std::runtime_error("Missing SQLite schema version");
            const auto previous = version.integer(0);
            version.run();
            if (previous < 12) {
                // Backfill block-state metadata and surfaces omitted by earlier mesh formats.
                sqlExec(db.get(), "INSERT OR IGNORE INTO biome_backfill "
                    "SELECT world_hash,dimension,tile_x,tile_z FROM tiles WHERE lod=0");
            }
            sqlExec(db.get(),"CREATE TABLE IF NOT EXISTS detail_backfill (world_hash INTEGER,dimension INTEGER,"
                "tile_x INTEGER,tile_z INTEGER,PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            sqlExec(db.get(),"CREATE TABLE IF NOT EXISTS beacon_tiles (world_hash INTEGER,dimension INTEGER,"
                "tile_x INTEGER,tile_z INTEGER,PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            if (previous < 15) sqlExec(db.get(),"INSERT OR IGNORE INTO detail_backfill "
                "SELECT world_hash,dimension,tile_x,tile_z FROM tiles WHERE lod=0; PRAGMA user_version=15");
            sqlExec(db.get(),"CREATE TABLE IF NOT EXISTS sky_backfill (world_hash INTEGER, dimension INTEGER,"
                "tile_x INTEGER,tile_z INTEGER,mask INTEGER NOT NULL,"
                "PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            if (previous < 16) sqlExec(db.get(),
                "INSERT OR IGNORE INTO sky_backfill SELECT * FROM generated_columns WHERE dimension=0;"
                "DELETE FROM generated_columns WHERE dimension=0; PRAGMA user_version=16");
            sqlExec(db.get(),"CREATE TABLE IF NOT EXISTS bamboo_tiles (world_hash INTEGER,dimension INTEGER,"
                "tile_x INTEGER,tile_z INTEGER,PRIMARY KEY(world_hash,dimension,tile_x,tile_z)) WITHOUT ROWID");
            if (previous < 17) sqlExec(db.get(),
                "INSERT OR IGNORE INTO detail_backfill SELECT world_hash,dimension,tile_x,tile_z FROM tiles WHERE lod=0;"
                "PRAGMA user_version=17");
            if (previous < 18) sqlExec(db.get(),
                "INSERT OR IGNORE INTO detail_backfill SELECT world_hash,dimension,tile_x,tile_z FROM tiles WHERE lod=0;"
                "PRAGMA user_version=18");
            upgrade.commit();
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
    if (!Statement(impl_->db.get(), "SELECT 1 FROM sqlite_master WHERE type='table' AND name='biome_backfill'").step())
        return {};
    Statement read(impl_->db.get(), "SELECT tile_x,tile_z FROM biome_backfill WHERE world_hash=? AND dimension=?");
    bindWorld(read,world,dim);
    std::vector<TileKey> result;
    while (read.step()) result.push_back({world, dim, 0, column<std::int32_t>(read,0), column<std::int32_t>(read,1)});
    return result;
}

std::vector<TileKey> TileDatabase::pendingTerrainBackfill(std::uint64_t world, std::int32_t dim) const {
    std::lock_guard lock(impl_->mutex);
    Statement read(impl_->db.get(), "SELECT tile_x,tile_z FROM tiles WHERE world_hash=? AND dimension=? AND lod=0 AND (coverage_summary & 16) != 0");
    bindWorld(read, world, dim);
    std::vector<TileKey> result;
    while (read.step()) result.push_back({world, dim, 0, column<std::int32_t>(read,0), column<std::int32_t>(read,1)});
    return result;
}

void TileDatabase::finishBiomeBackfill(std::span<const TileKey> keys, std::span<const TileKey> missingTerrain) {
    if (keys.empty() && missingTerrain.empty()) return;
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
    Statement mark(impl_->db.get(), "UPDATE tiles SET coverage_summary = coverage_summary | 16 "
        "WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=? AND (coverage_summary & 16) = 0");
    for (const auto& key : missingTerrain) {
        bindKey(mark,key);
        mark.run();
        mark.reset();
    }
    transaction.commit();
}

std::vector<TileDatabase::GeneratedCoverage> TileDatabase::generatedCoverage(std::uint64_t world, std::int32_t dimension) const {
    std::lock_guard lock(impl_->mutex);
    if (!Statement(impl_->db.get(), "SELECT 1 FROM sqlite_master WHERE name='generated_columns'").step()) return {};
    Statement read(impl_->db.get(), "SELECT tile_x,tile_z,mask FROM generated_columns WHERE world_hash=? AND dimension=?");
    bindWorld(read,world,dimension);
    std::vector<GeneratedCoverage> result;
    while (read.step()) result.push_back({{world,dimension,0,column<int>(read,0),column<int>(read,1)},column<unsigned>(read,2)});
    return result;
}

static std::vector<TileKey> indexedLeaves(sqlite3* db,std::string_view table,std::uint64_t world,std::int32_t dim) {
    Statement exists(db,"SELECT 1 FROM sqlite_master WHERE type='table' AND name=?");
    exists.text(1,table);
    if (!exists.step()) return {};
    const auto sql = std::string("SELECT tile_x,tile_z FROM ") + std::string(table) + " WHERE world_hash=? AND dimension=?";
    Statement read(db,sql.c_str());
    bindWorld(read,world,dim);
    std::vector<TileKey> keys;
    while (read.step()) keys.push_back({world,dim,0,column<std::int32_t>(read,0),column<std::int32_t>(read,1)});
    return keys;
}

std::vector<TileKey> TileDatabase::surfaceDetails(std::uint64_t world,std::int32_t dim) const {
    std::lock_guard lock(impl_->mutex);
    return indexedLeaves(impl_->db.get(),"surface_details",world,dim);
}

std::vector<TileKey> TileDatabase::beaconTiles(std::uint64_t world,std::int32_t dim) const {
    std::lock_guard lock(impl_->mutex);
    return indexedLeaves(impl_->db.get(),"beacon_tiles",world,dim);
}

std::vector<TileKey> TileDatabase::bambooTiles(std::uint64_t world,std::int32_t dim) const {
    std::lock_guard lock(impl_->mutex);
    return indexedLeaves(impl_->db.get(),"bamboo_tiles",world,dim);
}

static void bindDetailKey(Statement& stmt,const TileKey& key) {
    bindWorld(stmt,key.worldHash,key.dimension);
    stmt.integer(3,key.tileX);
    stmt.integer(4,key.tileZ);
}

std::vector<TileDatabase::SurfaceDetail> TileDatabase::backfillSurfaceDetails(std::uint64_t world, std::int32_t dim, unsigned limit,
                                                                          const lod::ColorLut* resources) {
    std::lock_guard lock(impl_->mutex);
    auto* db = impl_->db.get();
    Transaction batch(db);
    Statement pending(db,"SELECT tile_x,tile_z FROM detail_backfill WHERE world_hash=? AND dimension=? LIMIT ?");
    bindWorld(pending,world,dim);
    pending.integer(3,limit);
    std::vector<SurfaceDetail> entries;
    while (pending.step()) entries.push_back({{world,dim,0,column<int>(pending,0),column<int>(pending,1)},false,false,false,false});
    const auto sql = std::string("SELECT ") + kPayloadColumns +
        " FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=?";
    Statement read(db,sql.c_str());
    Statement add(db,"INSERT OR IGNORE INTO surface_details VALUES(?,?,?,?)");
    Statement erase(db,"DELETE FROM surface_details WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement done(db,"DELETE FROM detail_backfill WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement addBeacon(db,"INSERT OR IGNORE INTO beacon_tiles VALUES(?,?,?,?)");
    Statement removeBeacon(db,"DELETE FROM beacon_tiles WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement shapes(db,"INSERT OR IGNORE INTO biome_backfill(world_hash,dimension,tile_x,tile_z) VALUES(?,?,?,?)");
    Statement addBamboo(db,"INSERT OR IGNORE INTO bamboo_tiles VALUES(?,?,?,?)");
    Statement removeBamboo(db,"DELETE FROM bamboo_tiles WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    for (auto& [key,detail,beacon,needsShapeImport,bamboo] : entries) {
        bindKey(read,key);
        if (read.step()) {
            try {
                const auto tile = readTile(read);
                detail = tile.hasSurfaceDetail(resources);
                beacon = tile.hasBeacon();
                bamboo = tile.hasBamboo();
                if (std::ranges::any_of(tile.materialPalette,lod::isFenceGate)) {
                    needsShapeImport = std::ranges::any_of(tile.spans,[&](const auto& span) {
                        return !span.shape && lod::isFenceGate(tile.materialPalette.at(span.materialId));
                    });
                }
                // Earlier readers discarded crops entirely. Their supporting farmland survives in the old tile.
                needsShapeImport |= std::ranges::find(tile.materialPalette,"minecraft:farmland") != tile.materialPalette.end();
                needsShapeImport |= std::ranges::any_of(tile.spans,[&](const auto& span) {
                    const auto& name=tile.materialPalette.at(span.materialId);
                    return (name=="minecraft:oak_fence" && !lod::hasFenceConnections(span.shape)) ||
                        (name=="minecraft:oak_stairs" && !lod::hasStairCorner(span.shape));
                });
                if (needsShapeImport) { bindDetailKey(shapes,key); shapes.run(); shapes.reset(); }
            }
            catch (const BadPayload&) { /* The normal tile read repairs this row on demand. */ }
            catch (const UnsupportedPayload&) { /* Keep newer payloads intact. */ }
        }
        read.reset();
        auto& beam = beacon ? addBeacon : removeBeacon;
        bindDetailKey(beam,key); beam.run(); beam.reset();
        auto& stalks = bamboo ? addBamboo : removeBamboo;
        bindDetailKey(stalks,key); stalks.run(); stalks.reset();
        auto& update = detail ? add : erase;
        bindDetailKey(update,key);
        update.run();
        update.reset();
        bindDetailKey(done,key);
        done.run();
        done.reset();
    }
    batch.commit();
    return entries;
}

// Old generation receipts predate validation of surface skylight. Reuse the
// healthy chunk bits. The next generation request resamples suspect chunks
// through Bedrock, so this migration never guesses lighting inside buildings.
std::vector<TileDatabase::GeneratedCoverage> TileDatabase::backfillGeneratedSky(std::uint64_t world, unsigned limit) {
    std::lock_guard lock(impl_->mutex);
    auto* db = impl_->db.get();
    Transaction batch(db);
    Statement pending(db,"SELECT tile_x,tile_z,mask FROM sky_backfill WHERE world_hash=? AND dimension=0 LIMIT ?");
    pending.integer(1,std::bit_cast<std::int64_t>(world));
    pending.integer(2,limit);
    std::vector<GeneratedCoverage> rows;
    while (pending.step()) rows.push_back({{world,0,0,column<int>(pending,0),column<int>(pending,1)},column<unsigned>(pending,2)});
    Statement read(db,(std::string("SELECT ")+kPayloadColumns+
        " FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=?").c_str());
    Statement restore(db,"INSERT INTO generated_columns VALUES(?,?,?,?,?) ON CONFLICT DO UPDATE SET mask=mask|excluded.mask");
    Statement done(db,"DELETE FROM sky_backfill WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    for (auto& [key,mask] : rows) {
        bindKey(read,key);
        if (read.step()) {
            try {
                const auto tile = readTile(read);
                for (std::size_t c=0; c<tile.coverage.size() && mask; ++c) {
                    const auto x = (c % lod::kTileCols) / lod::kSectionSize;
                    const auto z = (c / lod::kTileCols) / lod::kSectionSize;
                    const unsigned bit = 1u << (x + 2*z);
                    if (!(mask & bit)) continue;
                    const auto spans = tile.columnSpans(c);
                    if (tile.coverage[c] == lod::ColumnCoverage::Unknown ||
                        (!spans.empty() && std::ranges::max_element(spans,{},&lod::HeightSpan::y1)->skyLight == 0))
                        mask &= ~bit;
                }
            } catch (const BadPayload&) { mask = 0; }
              catch (const UnsupportedPayload&) { mask = 0; }
        } else mask = 0;
        read.reset();
        if (mask) {
            bindDetailKey(restore,key); restore.integer(5,mask); restore.run(); restore.reset();
        }
        bindDetailKey(done,key); done.run(); done.reset();
    }
    batch.commit();
    return rows;
}

void TileDatabase::putBatch(std::span<const LodTile> tiles, std::span<const GeneratedCoverage> generated,
                            const lod::ColorLut* resources) {
    if (tiles.empty() && generated.empty()) {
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
    Statement addDetail(db,"INSERT OR IGNORE INTO surface_details VALUES(?,?,?,?)");
    Statement addBeacon(db,"INSERT OR IGNORE INTO beacon_tiles VALUES(?,?,?,?)");
    Statement removeBeacon(db,"DELETE FROM beacon_tiles WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement removeDetail(db,"DELETE FROM surface_details WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement finishDetail(db,"DELETE FROM detail_backfill WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    Statement addBamboo(db,"INSERT OR IGNORE INTO bamboo_tiles VALUES(?,?,?,?)");
    Statement removeBamboo(db,"DELETE FROM bamboo_tiles WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?");
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const auto& tile = tiles[i];
        bindKey(put, tile.key);
        put.integer(6, kTileFormatVersion);
        put.integer(7, coverageSummary(tile) | (tile.key.lod == 0 && tile.hasMissingColumns() ? kMissingColumns : 0));
        put.integer(8, std::bit_cast<std::int64_t>(tile.revision));
        put.integer(9, tile.worldEpoch);
        put.integer(10, static_cast<std::int64_t>(encoded[i].uncompressedBytes));
        put.blob(11, encoded[i].payload);
        put.run();
        put.reset();
        if (!tile.key.lod) {
            auto& beam = tile.hasBeacon() ? addBeacon : removeBeacon;
            bindDetailKey(beam,tile.key); beam.run(); beam.reset();
            auto& stalks = tile.hasBamboo() ? addBamboo : removeBamboo;
            bindDetailKey(stalks,tile.key); stalks.run(); stalks.reset();
            auto& change = tile.hasSurfaceDetail(resources) ? addDetail : removeDetail;
            bindDetailKey(change,tile.key);
            change.run();
            change.reset();
            bindDetailKey(finishDetail,tile.key);
            finishDetail.run();
            finishDetail.reset();
        }
    }
    if (!generated.empty()) {
        Statement mark(db, "INSERT INTO generated_columns VALUES(?,?,?,?,?) ON CONFLICT DO UPDATE SET mask=mask|excluded.mask");
        for (const auto& [key,mask] : generated) {
            bindWorld(mark,key.worldHash,key.dimension);
            mark.integer(3,key.tileX);
            mark.integer(4,key.tileZ);
            mark.integer(5,mask);
            mark.run();
            mark.reset();
        }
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

std::optional<LodTile> TileDatabase::readRecoverableTile(TileKey key, bool& damaged, bool keepForRepair) {
    damaged = false;
    try { return getTile(key); }
    catch (const UnsupportedPayload&) { return {}; }
    catch (const BadPayload&) { if (!impl_->writable) throw; }
    std::lock_guard lock(impl_->mutex);
    auto* db = impl_->db.get();
    Transaction transaction(db);
    // Verify the same key under the write transaction. A concurrent repair wins.
    try {
        const auto sql = std::string("SELECT ") + kPayloadColumns +
            " FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=?";
        Statement read(db,sql.c_str());
        bindKey(read,key);
        if (read.step()) return readTile(read);
        return std::nullopt;
    } catch (const UnsupportedPayload&) {
        return {};
    } catch (const BadPayload&) {
        damaged = true;
        if (keepForRepair) return {};
        Statement remove(db,"DELETE FROM tiles WHERE world_hash=? AND dimension=? AND lod=? AND tile_x=? AND tile_z=?");
        bindKey(remove,key); remove.run();
        if (!key.lod) {
            for (const char* table : {"generated_columns","sky_backfill","surface_details","beacon_tiles","bamboo_tiles","biome_backfill","detail_backfill"}) {
                const auto sql = std::string("DELETE FROM ") + table +
                    " WHERE world_hash=? AND dimension=? AND tile_x=? AND tile_z=?";
                Statement clean(db,sql.c_str()); bindDetailKey(clean,key); clean.run();
            }
        }
        transaction.commit();
        return {};
    }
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
    if (!std::filesystem::is_regular_file(stagingPath))
        throw std::invalid_argument("Staging database must be an existing file");
    const auto* mainName = sqlite3_db_filename(db,"main");
    if (mainName && *mainName &&
        std::filesystem::equivalent(stagingPath,std::filesystem::path(reinterpret_cast<const char8_t*>(mainName))))
        throw std::invalid_argument("Cannot replace a world from its own cache");
    {
        Statement attach(db, "ATTACH DATABASE ? AS incoming");
        attach.text(1, pathUtf8(stagingPath));
        attach.run();
    }
    try {
        Transaction transaction(db);
        Statement invalidate(db, "DELETE FROM main.generated_columns WHERE world_hash=? AND dimension=?");
        bindWorld(invalidate,worldHash,dimension);
        invalidate.run();
        Statement clearSky(db,"DELETE FROM main.sky_backfill WHERE world_hash=? AND dimension=?");
        bindWorld(clearSky,worldHash,dimension); clearSky.run();
        Statement clearDetails(db,"DELETE FROM main.surface_details WHERE world_hash=? AND dimension=?");
        bindWorld(clearDetails,worldHash,dimension);
        clearDetails.run();
        Statement indexed(db,"SELECT 1 FROM incoming.sqlite_master WHERE type='table' AND name='surface_details'");
        if (indexed.step()) {
            Statement copy(db,"INSERT INTO main.surface_details SELECT * FROM incoming.surface_details WHERE world_hash=? AND dimension=?");
            bindWorld(copy,worldHash,dimension);
            copy.run();
        }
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
        Statement clearPending(db,"DELETE FROM main.detail_backfill WHERE world_hash=? AND dimension=?");
        bindWorld(clearPending,worldHash,dimension);
        clearPending.run();
        Statement clearBeacons(db,"DELETE FROM main.beacon_tiles WHERE world_hash=? AND dimension=?");
        bindWorld(clearBeacons,worldHash,dimension);
        clearBeacons.run();
        Statement beacons(db,"SELECT 1 FROM incoming.sqlite_master WHERE name='beacon_tiles'");
        const bool hasBeacons = beacons.step();
        if (hasBeacons) {
            Statement copy(db,"INSERT INTO main.beacon_tiles SELECT * FROM incoming.beacon_tiles WHERE world_hash=? AND dimension=?");
            bindWorld(copy,worldHash,dimension);
            copy.run();
        }
        Statement migrated(db,"SELECT 1 FROM incoming.sqlite_master WHERE name='detail_backfill'");
        const bool hasQueue = migrated.step();
        Statement clearBamboo(db,"DELETE FROM main.bamboo_tiles WHERE world_hash=? AND dimension=?");
        bindWorld(clearBamboo,worldHash,dimension); clearBamboo.run();
        Statement bamboo(db,"SELECT 1 FROM incoming.sqlite_master WHERE name='bamboo_tiles'");
        const bool hasBambooIndex = bamboo.step();
        if (hasBambooIndex) {
            Statement copy(db,"INSERT INTO main.bamboo_tiles SELECT * FROM incoming.bamboo_tiles WHERE world_hash=? AND dimension=?");
            bindWorld(copy,worldHash,dimension); copy.run();
        }
        Statement incomingVersion(db,"PRAGMA incoming.user_version");
        const bool hasCropIndex = incomingVersion.step() && incomingVersion.integer(0) >= 18;
        Statement queue(db,hasQueue && hasBeacons && hasBambooIndex && hasCropIndex ?
            "INSERT INTO main.detail_backfill SELECT * FROM incoming.detail_backfill WHERE world_hash=? AND dimension=?" :
            "INSERT INTO main.detail_backfill SELECT world_hash,dimension,tile_x,tile_z FROM incoming.tiles WHERE world_hash=? AND dimension=? AND lod=0");
        bindWorld(queue,worldHash,dimension);
        queue.run();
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
