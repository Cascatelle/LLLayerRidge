#pragma once

#include "horizon/lod_engine/lod_engine.hpp"
#include "horizon/lod_storage/node_store.hpp"
#include <chrono>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace horizon::lod_engine {

/**
 * @brief Turns resident voxel pages into delivered meshes for one session.
 * @details Every member runs on the engine thread; the nested MeshWorkers keeps its own mutex and threads.
 */
class VoxelStream {
  public:
    VoxelStream(std::shared_ptr<lod_storage::NodeStore> store, const WorldSessionConfig& config);
    ~VoxelStream();
    /// @brief Starts the worker pool. @param wake is called when new results may be ready.
    void startMeshWorkers(const lod::ColorLut& colors, std::function<void()> wake);
    [[nodiscard]] bool meshResultsReady() const;

    /**
     * @brief Notifies committed or edited pages.
     * @param generatedNear Camera of a generation commit; drives proactive fine-page preparation.
     * @param requestedColumns (chunkX, chunkZ) columns a single-column job asked for; only their LOD<=2 pages
     * are prioritised.
     */
    void changed(std::span<const lod::v2::NodeKey> keys, const Camera* generatedNear = nullptr,
                 std::span<const std::array<int, 2>> requestedColumns = {},
                 const lod_storage::NodeStore::BoundaryMasks& boundaries = {});
    void prepareSavedLights(std::span<const lod::SubChunkSnapshot* const> sections,
                            const Camera& camera, const lod::ColorLut& colors);

    void reset();
    void invalidateDimension(bool clear);
    bool awaitingClearRemovals() const noexcept { return clearingResidents_; }
    /// @brief Allows reporting pages that the saved data cannot supply. Only valid for readable saves.
    void enableSavedSourceDemand() noexcept { savedSourceDemand_ = true; }
    [[nodiscard]] bool hasSavedSourceDetailMiss() const;

    /**
     * @brief Removes and returns the queued saved-data misses, best first.
     * @param directLeafMisses When set, receives the LOD0 pages that the renderer asked for directly; those are
     * the only ones allowed to justify a host generation request.
     */
    [[nodiscard]] std::vector<lod::v2::NodeKey> takeSavedSourceMisses(
        const Camera& camera, std::vector<lod::v2::NodeKey>* directLeafMisses = nullptr);
    /// @brief Returns misses whose read could not start or failed, so a failed read does not lose them.
    void restoreSavedSourceMisses(const Camera& camera, std::span<const lod::v2::NodeKey> keys);

    void retryDeferred() noexcept { deferred_.clear(); }
    /// @brief Runs one scheduling step. @return true when more work is ready without waiting for GPU feedback.
    bool publish(const Camera& camera, const lod::ColorLut& colors);

    std::size_t active() const noexcept { return resident_.size(); }
    bool hasPendingWork() const noexcept { return pendingCount_ != 0 || !retiring_.empty(); }

  private:
    friend struct VoxelStreamTestAccess;
    using Key = lod::v2::NodeKey;
    struct MeshWorkers;
    /// Scheduling entry; committedDemand marks an explicit single-column page.
    struct Candidate {
        Key key;
        bool outsideView;
        double distanceInCellsSq;
        bool requested{};
        bool committedDemand{};
        bool focusCenter{};
    };
    struct CandidateOrder {
        bool operator()(const Candidate& a, const Candidate& b) const;
    };
    using Ranked = std::vector<Candidate>;
    enum Flag : std::uint8_t { Pending = 1, Requested = 2, Committed = 4 };
    struct NodeState {
        static constexpr std::size_t noPosition = SIZE_MAX;
        std::size_t position{noPosition};
        std::uint8_t flags{};
        bool refresh{};
    };
    bool hasFlag(Key key, Flag flag) const;
    bool mark(Key key, Flag flag);
    void unmark(Key key, Flag flag);
    [[nodiscard]] Ranked::iterator findWaiting(Ranked& waiting, Key key);
    void addWaiting(Candidate candidate, bool refresh);
    void eraseWaiting(Ranked& waiting, Ranked::iterator position);
    /// Camera-derived view cone, cached until the view direction changes noticeably.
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
    void descendScopedFocus(const RankingView& view, Key seed, std::size_t& budget, bool& newFocusedDemand);
    Candidate rankPending(const RankingView& view, Key key) const;
    static bool savedMissBefore(const Candidate& a, const Candidate& b);
    void rebuildSavedHeap(const RankingView& view);
    void offerSavedMiss(const RankingView& view, Key key);
    void rankWaiting(const Camera& camera);
    void forgetWaiting(Key key);
    void trimMisses(const Camera& camera);
    using KeySet = std::unordered_set<Key, lod::v2::NodeKeyHash>;
    std::unique_ptr<MeshWorkers> meshWorkers_;
    KeySet invalidatedMeshes_;
    std::shared_ptr<lod_storage::NodeStore> store_;
    const WorldSessionConfig& config_;
    std::unordered_map<Key, std::size_t, lod::v2::NodeKeyHash> resident_; ///< Key to resident bytes.
    KeySet roots_, retiring_, residentWater_;
    std::unordered_map<Key, NodeState, lod::v2::NodeKeyHash> states_;
    std::size_t pendingCount_{}, committedCount_{};
    KeySet deferred_, absent_, corrupt_, savedSourceMisses_;
    bool savedSourceDemand_{};
    bool absenceOverflow_{}, singleSlotRefresh_{};
    std::optional<RankingView> rankingView_;
    KeySet unranked_, directLeafRequests_, scopedDescended_;
    Ranked waitingMissing_, waitingRefresh_, dispatchScratch_;
    Ranked savedMissHeap_;
    std::optional<Camera> savedMissView_;
    bool priorityRequeue_{}, victimWindowTruncated_{};
    std::vector<Candidate> victimCache_;
    std::optional<Camera> victimView_;
    Camera admissionView_{};
    std::optional<std::array<int, 6>> rootBounds_; ///< x0, x1, y0, y1, z0, z1 in LOD9 cells.
    bool clearingResidents_{};
    std::size_t bytes_{};
};

} // namespace horizon::lod_engine
