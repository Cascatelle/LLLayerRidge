#pragma once

#include "offline_io/binary.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <memory>
#include <string>

namespace horizon::offline_io {

using Sqlite = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;

[[noreturn]] inline void sqlError(sqlite3* db, const char* operation) {
    throw std::runtime_error(std::string(operation) + ": " + sqlite3_errmsg(db));
}

inline void checkSql(sqlite3* db, int result, const char* operation) {
    if (result != SQLITE_OK) {
        sqlError(db, operation);
    }
}

inline std::string pathUtf8(const std::filesystem::path& path) {
    const auto name = path.u8string();
    return {name.begin(), name.end()};
}

inline Sqlite openSql(const std::filesystem::path& path, int flags) {
    sqlite3* db = nullptr;
    const auto result = sqlite3_open_v2(pathUtf8(path).c_str(), &db, flags, nullptr);
    Sqlite guard(db, sqlite3_close_v2);
    if (!db) {
        throw std::bad_alloc();
    }
    checkSql(db, result, "Open SQLite database");
    return guard;
}

inline void sqlExec(sqlite3* db, const char* sql) {
    checkSql(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr), sql);
}

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db), stmt_(nullptr, sqlite3_finalize) {
        sqlite3_stmt* raw = nullptr;
        const auto result = sqlite3_prepare_v2(db_, sql, -1, &raw, nullptr);
        stmt_.reset(raw);
        checkSql(db_, result, sql);
    }

    void integer(int index, std::int64_t value) {
        checkSql(db_, sqlite3_bind_int64(stmt_.get(), index, value), "Bind SQLite integer");
    }
    void text(int index, std::string_view value) {
        checkSql(db_, sqlite3_bind_text64(stmt_.get(), index, value.data(), value.size(), SQLITE_TRANSIENT,
            SQLITE_UTF8), "Bind SQLite text");
    }
    void blob(int index, Bytes value) {
        const auto result = value.empty() ? sqlite3_bind_zeroblob(stmt_.get(), index, 0)
            : sqlite3_bind_blob64(stmt_.get(), index, value.data(), value.size(), SQLITE_TRANSIENT);
        checkSql(db_, result, "Bind SQLite blob");
    }
    [[nodiscard]] std::int64_t integer(int col) const {
        if (sqlite3_column_type(stmt_.get(), col) != SQLITE_INTEGER) {
            throw std::runtime_error("Expected SQLite integer column");
        }
        return sqlite3_column_int64(stmt_.get(), col);
    }
    [[nodiscard]] bool isNull(int col) const { return sqlite3_column_type(stmt_.get(), col) == SQLITE_NULL; }
    [[nodiscard]] std::string_view text(int col) const {
        const auto* value = sqlite3_column_text(stmt_.get(), col);
        return value ? std::string_view(reinterpret_cast<const char*>(value),
            static_cast<std::size_t>(sqlite3_column_bytes(stmt_.get(), col))) : std::string_view{};
    }
    [[nodiscard]] Bytes blob(int col) const {
        if (sqlite3_column_type(stmt_.get(), col) != SQLITE_BLOB) {
            throw std::runtime_error("Expected SQLite blob column");
        }
        const auto* value = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt_.get(), col));
        const auto size = static_cast<std::size_t>(sqlite3_column_bytes(stmt_.get(), col));
        return size == 0 ? Bytes{} : Bytes{value, size};
    }
    [[nodiscard]] bool step() {
        switch (sqlite3_step(stmt_.get())) {
        case SQLITE_ROW: return true;
        case SQLITE_DONE: return false;
        default: sqlError(db_, "Step SQLite statement");
        }
    }
    void run() {
        if (step()) {
            throw std::runtime_error("Unexpected SQLite result row");
        }
    }
    void reset() {
        checkSql(db_, sqlite3_reset(stmt_.get()), "Reset SQLite statement");
        checkSql(db_, sqlite3_clear_bindings(stmt_.get()), "Clear SQLite bindings");
    }

private:
    sqlite3* db_;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_;
};

class Transaction {
public:
    explicit Transaction(sqlite3* db) : db_(db) { sqlExec(db_, "BEGIN IMMEDIATE"); }
    ~Transaction() {
        if (db_) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    void commit() {
        sqlExec(db_, "COMMIT");
        db_ = nullptr;
    }

private:
    sqlite3* db_;
};

} // namespace horizon::offline_io
