#pragma once

#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include <chrono>
#include <map>
#include <set>

namespace horizon::lod_engine {

class VoxelStream {
  public:
    VoxelStream(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config);
    void changed(std::span<const lod::v2::NodeKey> keys);
    void reset();
    // True when another batch is ready without waiting for GPU feedback or queue space.
    bool publish(const Camera& camera, const lod::ColorLut& colors);
    std::size_t active() const noexcept { return resident_.size(); }
    bool hasPendingWork() const noexcept { return !pending_.empty() || !retiring_.empty(); }

  private:
    using Key = lod::v2::NodeKey;
    std::shared_ptr<lod_storage::NodeStore> store_;
    const WorldSessionConfig& config_;
    std::map<Key, std::size_t> resident_;
    std::set<Key> roots_, pending_, retiring_;
    std::set<Key> deferred_;
    Camera admissionView_{};
    std::chrono::steady_clock::time_point nextAdmission_{};
    std::optional<std::array<int, 6>> rootBounds_;
    std::size_t bytes_{};
};

} // namespace horizon::lod_engine
