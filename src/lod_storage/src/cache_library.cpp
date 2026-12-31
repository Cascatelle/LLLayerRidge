#include "horizon/lod_storage/cache_library.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include "offline_io/sqlite.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <random>
#include <thread>

namespace horizon::lod_storage {
namespace fs = std::filesystem;
using namespace offline_io;
namespace {
bool cacheName(std::string_view name) {
    if (name.ends_with(".sqlite")) name.remove_suffix(7);
    else if (name.ends_with(".mdb")) name.remove_suffix(4);
    else return false;
    if (name.size() != 16 && (name.size() != 33 || name[16] != '-'))
        return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (i == 16)
            continue;
        const char c = name[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
            return false;
    }
    return true;
}

fs::path checkedFile(const fs::path &root, const std::string &name) {
    if (!cacheName(name))
        throw std::runtime_error("Invalid cache filename");
    const auto path = root / name;
    for (const auto &suffix : {L"", L"-wal", L"-shm", L"-journal", L"-lock"}) {
        const auto file = fs::path(path.wstring() + suffix);
        const auto flags = GetFileAttributesW(file.c_str());
        if (flags == INVALID_FILE_ATTRIBUTES) {
            if (!*suffix || GetLastError() != ERROR_FILE_NOT_FOUND)
                throw std::runtime_error("Cache file unavailable");
        } else if (flags & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) {
            throw std::runtime_error("Cache path is not a regular file");
        }
    }
    return path;
}

CacheEntry describe(const fs::path &path, sqlite3 *snapshot = nullptr) {
    CacheEntry entry{};
    entry.file = path.filename().string();
    std::from_chars(entry.file.data(), entry.file.data() + 16, entry.world, 16);
    if (path.extension()==".mdb") {
        entry.bytes=fs::file_size(path);
        entry.owner=NodeStore::probeIdentity(path, entry.world);
        return entry;
    }
    for (const auto &suffix : {L"", L"-wal", L"-shm", L"-journal"}) {
        std::error_code ec;
        const auto size = fs::file_size(fs::path(path.wstring() + suffix), ec);
        if (!ec)
            entry.bytes += size;
    }
    auto own = snapshot ? decltype(openSql(path, SQLITE_OPEN_READONLY)){nullptr, sqlite3_close}
                        : openSql(path, SQLITE_OPEN_READONLY);
    auto *db = snapshot ? snapshot : own.get();
    Statement table(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='cache_identity'");
    if (table.step()) {
        Statement row(db, "SELECT label,location,seed,generator,payload_world FROM cache_identity WHERE id=1");
        if (row.step()) {
            entry.owner = CacheIdentity{std::string(row.text(0)), std::string(row.text(1)), row.integer(2),
                                        static_cast<int>(row.integer(3))};
            entry.world = std::bit_cast<std::uint64_t>(row.integer(4));
        }
    }
    return entry;
}

void writeIdentity(sqlite3 *db, const CacheIdentity &owner, std::uint64_t world) {
    sqlExec(
        db,
        "CREATE TABLE IF NOT EXISTS cache_identity(id INTEGER PRIMARY KEY CHECK(id=1),label TEXT,location TEXT,"
        "seed INTEGER,generator INTEGER,payload_world INTEGER)");
    Statement write(db, "INSERT OR REPLACE INTO cache_identity VALUES(1,?,?,?,?,?)");
    write.text(1, owner.label);
    write.text(2, owner.location);
    write.integer(3, owner.seed);
    write.integer(4, owner.generator);
    write.integer(5, std::bit_cast<std::int64_t>(world));
    write.run();
}

// SQLite publishes a backup only on SQLITE_DONE. A failed or interrupted copy rolls back.
void backup(sqlite3 *from, sqlite3 *to) {
    auto *copy = sqlite3_backup_init(to, "main", from, "main");
    if (!copy)
        sqlError(to, "Start cache copy");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int rc;
    do {
        rc = sqlite3_backup_step(copy, 512);
        if (rc == SQLITE_OK)
            continue;
        if ((rc != SQLITE_BUSY && rc != SQLITE_LOCKED) || std::chrono::steady_clock::now() >= deadline)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (rc != SQLITE_DONE);
    const int finish = sqlite3_backup_finish(copy);
    if (rc != SQLITE_DONE || finish != SQLITE_OK)
        sqlError(to, "Copy cache");
}
} // namespace

CacheLease::CacheLease(const fs::path &file) {
    const auto name = file.wstring() + L".lock";
    handle_ =
        CreateFileW(name.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cache is in use");
}
CacheLease::~CacheLease() {
    CloseHandle(handle_);
}

std::uint64_t identifyCache(const fs::path &path, const CacheIdentity &identity, std::uint64_t defaultWorld) {
    auto db = openSql(path, SQLITE_OPEN_READWRITE);
    Transaction tx(db.get());
    Statement present(db.get(), "SELECT 1 FROM sqlite_master WHERE name='cache_identity' AND type='table'");
    if (present.step()) {
        Statement existing(db.get(), "SELECT payload_world FROM cache_identity WHERE id=1");
        if (existing.step())
            defaultWorld = std::bit_cast<std::uint64_t>(existing.integer(0));
    }
    writeIdentity(db.get(), identity, defaultWorld);
    tx.commit();
    return defaultWorld;
}

std::vector<CacheEntry> listCaches(const fs::path &root) {
    std::vector<CacheEntry> results;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().u8string();
        const std::string file(name.begin(), name.end());
        if (!cacheName(file))
            continue;
        fs::path path;
        try {
            path = checkedFile(root, file);
        } catch (const std::exception &) {
            continue;
        }
        try {
            results.push_back(describe(path));
        } catch (const std::exception &) {
            CacheEntry row{};
            row.file = file;
            std::error_code sizeError;
            const auto size = fs::file_size(path, sizeError);
            if (!sizeError)
                row.bytes = size;
            results.push_back(std::move(row));
        }
    }
    std::ranges::sort(results, {}, &CacheEntry::file);
    return results;
}

bool canReuse(const CacheEntry &source, const CacheEntry &target) {
    if (source.file == target.file || !target.owner || !target.owner->location.starts_with("save/"))
        return false;
    if (!source.owner)
        return source.file.substr(0, 16) == target.file.substr(0, 16);
    return source.owner->location.starts_with("save/") && source.owner->seed == target.owner->seed &&
           source.owner->generator == target.owner->generator;
}

void copyCache(const fs::path &root, const std::string &source, const std::string &target) {
    const auto src = checkedFile(root, source), dst = checkedFile(root, target);
    CacheLease lease(dst);
    const auto targetEntry = describe(dst);
    if (src.extension()!=dst.extension()) throw std::runtime_error("Incompatible cache format");
    if (src.extension()==".mdb") {
        const auto origin=describe(src);
        if (!canReuse(origin,targetEntry)) throw std::runtime_error("Incompatible cache");
        const auto staging=root/(".v2-copy-"+std::to_string(std::random_device{}()));
        if (!fs::create_directory(staging)) throw std::runtime_error("Cannot create staging directory");
        struct Cleanup {
            fs::path directory;
            ~Cleanup() {
                std::error_code ec;
                fs::remove(directory/"copy.mdb-lock",ec);
                fs::remove(directory/"copy.mdb",ec);
                fs::remove(directory/"compact.mdb",ec);
                fs::remove(directory,ec);
            }
        } cleanup{staging};
        const auto file=staging/"copy.mdb";
        if (!NodeStore::probeBackupTo(src, file)) throw std::runtime_error("Empty cache");
        const auto compact = staging / "compact.mdb";
        {
            auto copy = NodeStore::openShared(file);
            copy->identify(*targetEntry.owner, origin.world);
            // Recompact after the identity transaction, which can reserve pages on Windows.
            copy->backupTo(compact);
        }
        fs::remove(fs::path(dst.wstring()+L"-lock"));
        if (!MoveFileExW(compact.c_str(),dst.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("Cannot replace destination cache");
        return;
    }
    auto in = openSql(src, SQLITE_OPEN_READONLY);
    sqlExec(in.get(), "BEGIN"); // Keep the source identity, WAL and tiles in a single snapshot.
    const auto origin = describe(src, in.get());
    if (!canReuse(origin, targetEntry))
        throw std::runtime_error("Incompatible or unknown world");
    Statement world(in.get(), "SELECT world_hash FROM tiles GROUP BY world_hash LIMIT 2");
    if (!world.step() || std::bit_cast<std::uint64_t>(world.integer(0)) != origin.world || world.step())
        throw std::runtime_error("Source cache has no matching terrain");
    Statement version(in.get(), "PRAGMA user_version");
    if (!version.step() || version.integer(0) > 18)
        throw std::runtime_error("Unsupported cache version");
    // An unnamed SQLite temporary database is removed by SQLite even on failure.
    auto staging = openSql(fs::path{}, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    backup(in.get(), staging.get());
    writeIdentity(staging.get(), *targetEntry.owner, origin.world);
    auto out = openSql(dst, SQLITE_OPEN_READWRITE);
    backup(staging.get(), out.get());
}

void deleteCache(const fs::path &root, const std::string &file) {
    const auto target = checkedFile(root, file);
    CacheLease lease(target);
    if (target.extension()==".mdb") {
        fs::remove(fs::path(target.wstring()+L"-lock"));
        if (!DeleteFileW(target.c_str())) throw std::runtime_error("Cache deletion failed");
        return;
    }
    // A live pre-library client has no lease. Switching journal mode requires its WAL readers to leave.
    if (fs::exists(fs::path(target.wstring() + L"-wal")) || fs::exists(fs::path(target.wstring() + L"-journal"))) {
        auto db = openSql(target, SQLITE_OPEN_READWRITE);
        Statement rollback(db.get(), "PRAGMA journal_mode=DELETE");
        if (!rollback.step() || rollback.text(0) != "delete")
            throw std::runtime_error("Cache is in use");
    }
    if (!DeleteFileW(target.c_str()))
        throw std::runtime_error("Cache deletion failed");
}
} // namespace horizon::lod_storage
