#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace horizon::lod_storage {

struct CacheIdentity {
    std::string label, location;
    std::int64_t seed{};
    int generator{};
};
struct CacheEntry {
    std::string file;
    std::uintmax_t bytes{};
    std::optional<CacheIdentity> owner;
    std::uint64_t world{};
};

class CacheLease {
  public:
    explicit CacheLease(const std::filesystem::path &file);
    ~CacheLease();
    CacheLease(const CacheLease &) = delete;
    CacheLease &operator=(const CacheLease &) = delete;

  private:
    void *handle_{};
};

// Returns the hash embedded in tile payloads, which survives copying a save.
std::uint64_t identifyCache(const std::filesystem::path &, const CacheIdentity &, std::uint64_t defaultWorld);
std::vector<CacheEntry> listCaches(const std::filesystem::path &root);
bool canReuse(const CacheEntry &source, const CacheEntry &target);
void copyCache(const std::filesystem::path &root, const std::string &source, const std::string &target);
void deleteCache(const std::filesystem::path &root, const std::string &file);

} // namespace horizon::lod_storage
