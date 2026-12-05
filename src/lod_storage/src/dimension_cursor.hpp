#pragma once

#include "horizon/lod_core/voxel_node.hpp"
#include "offline_io/binary.hpp"
#include <lmdb.h>
#include <cstring>
#include <memory>

namespace horizon::lod_storage::detail {

// Both LMDBs index fixed-size node keys by (world, dimension, LOD, x, y, z).
// A true visitor result erases the current record inside the caller's transaction.
template<class Visitor, class Check>
void visitDimension(MDB_txn* txn, MDB_dbi db, std::uint64_t world, int dimension,
                    std::uint8_t firstLod, Visitor visit, Check check) {
    std::vector<std::uint8_t> prefix;
    offline_io::appendLe(prefix, world);
    offline_io::appendLe(prefix, static_cast<std::int32_t>(dimension));
    const auto scopeBytes = prefix.size();
    prefix.push_back(firstLod);
    MDB_cursor* raw{};
    check(mdb_cursor_open(txn, db, &raw));
    const std::unique_ptr<MDB_cursor, decltype(&mdb_cursor_close)> cursor(raw, mdb_cursor_close);
    MDB_val key{prefix.size(), prefix.data()}, data{};
    for (auto op = MDB_SET_RANGE;; op = MDB_NEXT) {
        const int rc = mdb_cursor_get(raw, &key, &data, op);
        if (rc == MDB_NOTFOUND) break;
        check(rc);
        if (key.mv_size != 25 || std::memcmp(key.mv_data, prefix.data(), scopeBytes) != 0) break;
        const offline_io::Bytes bytes{static_cast<const std::uint8_t*>(key.mv_data), key.mv_size};
        offline_io::Cursor c(bytes.subspan(scopeBytes));
        lod::v2::NodeKey node{world, dimension, c.le<std::uint8_t>(), c.le<std::int32_t>(),
                              c.le<std::int32_t>(), c.le<std::int32_t>()};
        if (visit(node)) check(mdb_cursor_del(raw, 0));
    }
}

} // namespace horizon::lod_storage::detail
