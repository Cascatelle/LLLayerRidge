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
    ~VoxelStream();

    void startMeshWorkers(const lod::ColorLut& colors, std::function<void()> wake);
    [[nodiscard]] bool meshResultsReady() const;

    void changed(std::span<const lod::v2::NodeKey> keys, const Camera* generatedNear = nullptr,
                 std::span<const std::array<int, 2>> requestedColumns = {},
                 const lod_storage::NodeStore::BoundaryMasks& boundaries = {});
    void prepareSavedLights(std::span<const lod::SubChunkSnapshot* const> sections,
                            const Camera& camera, const lod::ColorLut& colors);

    void reset();
    void invalidateDimension(bool clear);
    bool awaitingClearRemovals() const noexcept { return clearingResidents_; }

    void enableSavedSourceDemand() noexcept { savedSourceDemand_ = true; }
    [[nodiscard]] bool hasSavedSourceDetailMiss() const;

    [[nodiscard]] std::vector<lod::v2::NodeKey> takeSavedSourceMisses(
        const Camera& camera, std::vector<lod::v2::NodeKey>* directLeafMisses = nullptr);

    void restoreSavedSourceMisses(const Camera& camera, std::span<const lod::v2::NodeKey> keys);

    void retryDeferred() noexcept { deferred_.clear(); }

    bool publish(const Camera& camera, const lod::ColorLut& colors);

    std::size_t active() const noexcept { return resident_.size(); }
    bool hasPendingWork() const noexcept { return !pending_.empty() || !retiring_.empty(); }

  private:
    using Key = lod::v2::NodeKey;
    struct MeshWorkers;

    struct Candidate {
        Key key;
        bool outsideView;
        double distanceInCellsSq;
        bool requested{};
        bool committedDemand{};
    };
    struct CandidateOrder {
        bool operator()(const Candidate& a, const Candidate& b) const;
    };
    using Ranked = std::set<Candidate, CandidateOrder>;

    struct RankingView {
        explicit RankingView(const Camera& camera);
        Candidate rank(Key key) const;
        Camera camera;
        double forward, coneScale;
    };
    [[nodiscard]] bool watches(Key key) const noexcept;
    void traceWatched(Key key, std::string_view stage) const;
    void queue(Key key);
    void prioritize(Key key, bool committedDemand = false);
    Candidate rankPending(const RankingView& view, Key key) const;
    bool savedMissBefore(const RankingView& view, Key a, Key b) const;
    void offerSavedMiss(const RankingView& view, Key key);
    void rankWaiting(const Camera& camera);
    void forgetWaiting(const Candidate& candidate);
    std::unique_ptr<MeshWorkers> meshWorkers_;
    std::set<Key> invalidatedMeshes_;
    std::shared_ptr<lod_storage::NodeStore> store_;
    const WorldSessionConfig& config_;
    std::map<Key, std::size_t> resident_;
    std::set<Key> roots_, pending_, retiring_, residentWater_;
    std::set<Key> deferred_, absent_, corrupt_, savedSourceMisses_;
    bool savedSourceDemand_{};
    bool absenceOverflow_{}, singleSlotRefresh_{};
    std::optional<RankingView> rankingView_;
    std::set<Key> unranked_, requested_, committedDemand_, directLeafRequests_;
    Ranked waitingMissing_, waitingRefresh_;
    Camera admissionView_{};
    std::optional<std::array<int, 6>> rootBounds_;
    bool clearingResidents_{};
    std::size_t bytes_{};
};

}
