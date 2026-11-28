#pragma once

#include "apollo/game/attrsync/attr_sync_manager.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/scene_aoi.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace apollo::script {
class ScriptRuntime;  // forward declaration (bridge implementation stays in
                      // scene.cpp; the header does not pull in the Lua face)
}

namespace apollo::game::world {

using EntityPtr = std::shared_ptr<apollo::game::core::Entity>;

// The six Scene tick phases (attribute-sync terms, concurrency.md table):
//   simulate -> recalc -> aoidecay -> collect -> budget+flush -> persist-batch
// P0-3 landed the skeleton: fixed phase order, per-phase counters observable;
// entity on_update runs in simulate.
enum class SceneTickPhase : std::uint8_t {
    Simulate = 0,
    Recalc,
    AoiDecay,
    Collect,
    BudgetFlush,
    PersistBatch,
};

[[nodiscard]] std::string_view to_string(SceneTickPhase phase);

// Scene (contract §1.1): a logically owned unit of the world -- entity
// container, AOI boundary, geographic data carrier. P0-3 upgraded it into a
// runtime container:
//   - owns the entity set (takes over EntityManager duties, behavior
//     migrated equivalently);
//   - owns the AOI (SceneAoi, isolated by scene);
//   - player enter/leave API (an Avatar is born with scene entry and dies
//     with scene exit);
//   - the six-phase tick skeleton (single writer, authoritative within the
//     scene thread).
class Scene {
public:
    explicit Scene(std::string name = "DefaultScene");
    Scene(std::uint64_t scene_id, std::string name);

    // ---- Identity ----
    [[nodiscard]] std::uint64_t scene_id() const noexcept;
    const std::string& get_name() const { return name_; }

    // ---- Entity set (owned by Scene) ----
    void spawn_entity(EntityPtr entity);
    void despawn_entity(apollo::game::core::EntityId id);
    EntityPtr get_entity(apollo::game::core::EntityId id) const;
    size_t get_entity_count() const { return entities_.size(); }

    // ---- Player enter/leave (Avatar lives and dies with entry;
    // player-object-model §3) ----
    // enter: attach the Avatar to the scene + enqueue it in AOI; repeated
    // entry is rejected (returns false).
    // position is the entry landing point (spawn/door chosen by gameplay
    // rules).
    bool enter(const apollo::game::cell::AvatarPtr& avatar, const SceneAoi::Vec3& position);
    // leave: the Avatar exits the scene (object disposal belongs to the
    // caller/Instance -- in P0-3 WorldApp holds the container and clearing
    // happens in Instance::destroy).
    bool leave(apollo::game::core::PlayerId player_id);
    // Disconnect/idle window (P1-6, lifecycle §2.4): Avatar Active<->Suspended,
    // staying in its scene (AOI retained); when the window fills, the caller
    // removes and destroys it via leave().
    bool suspend_avatar(apollo::game::core::PlayerId player_id);
    bool resume_avatar(apollo::game::core::PlayerId player_id);

    [[nodiscard]] apollo::game::cell::AvatarPtr get_avatar(apollo::game::core::PlayerId player_id) const;
    [[nodiscard]] bool has_avatar(apollo::game::core::PlayerId player_id) const noexcept;
    [[nodiscard]] std::size_t avatar_count() const noexcept;
    [[nodiscard]] const std::vector<apollo::game::core::PlayerId>& avatars() const noexcept;

    // ---- AOI (owned by Scene; isolated by scene_id) ----
    [[nodiscard]] SceneAoi& aoi() noexcept;
    [[nodiscard]] const SceneAoi& aoi() const noexcept;

    // ---- attrsync wiring (attribute-sync §4.1; 2026-10-14 batch) ----
    // attach: register existing entities/avatars and take over the AOI event
    // sink --
    //   Enter/Sync first sight (manager has no (observer, subject) viewer
    //   state) -> build ViewerState + produce a snapshot frame (marker
    //   semantics; payload assembly left to a later batch);
    //   Sync with a cross-grid move while in view -> no protocol trigger;
    //   Leave -> reclaim ViewerState.
    // Snapshot frames are handed to the host via drain_attrsync_frames (the
    // send face is left to P3-2).
    // After attach, spawn_entity/enter register entity ids immediately;
    // detach clears the sink.
    // The sink captures this -- Scene is never copied (World holds it via
    // unique_ptr).
    void attach_attrsync(apollo::game::attrsync::AttrSyncManager& mgr);
    void detach_attrsync();
    [[nodiscard]] bool attrsync_attached() const noexcept;
    // Take the snapshot frames accumulated during the first-sight period
    // (accumulation restarts afterwards)
    [[nodiscard]] std::vector<apollo::game::attrsync::AttrSyncFrame>
    drain_attrsync_frames();

    // ---- ScriptRuntime wiring (scripting-lua §5.1 hook-window host side) ----
    // attach: bridge on the same scaffold as attrsync -- at the end of each
    // tick's Recalc, before Collect, attrsync's write set (HookChange) is
    // converted to a ScriptRuntime::AttrChange snapshot, the hook window runs
    // (whitelist from the contract table, frame budget from Scene config), and
    // revised values are written back through attrsync's regular write path
    // to land in storage + history + sink. Attach order is irrelevant.
    // The pointer is stored by reference only (valid during attach; the sink
    // captures this, Scene is not copied).
    void attach_script(apollo::script::ScriptRuntime& rt);
    void detach_script();
    [[nodiscard]] bool script_attached() const noexcept;
    // §5.2 per-frame hook budget (default 200k, on the order of 0.5 ms; the
    // host calibrates it by measurement).
    void set_attr_hook_frame_budget(std::uint64_t budget) noexcept;
    [[nodiscard]] std::uint64_t attr_hook_frame_budget() const noexcept;

    // ---- §7.1 admin attach execution queue (single-writer discipline) ----
    // Submission face (any thread, queue owns its mutex -- Scene's only
    // cross-thread face, matching the WorldSessionManager cross-thread
    // convention): enqueue returns immediately; it is rejected with false
    // when the queue is full or script is not attached.
    // Execution face: Scene::tick runs a fixed debug point in the first beat
    // in the sandbox (eval_debug semantics fully apply -- budget, throttling,
    // result truncation), results are returned by id; unclaimed results are
    // dropped oldest-first subject to a depth cap.
    struct DebugEvalRequest {
        std::uint64_t id;    // transport correlation for the return path
        std::string source;
    };
    struct DebugEvalResult {
        std::uint64_t id;
        bool ok = false;
        std::string result;  // result string (truncation is ScriptRuntime's job)
    };
    bool enqueue_debug_eval(std::uint64_t id, const std::string& source);
    std::vector<DebugEvalResult> drain_debug_eval_results();
    void set_debug_eval_queue_depth(std::size_t depth) noexcept;
    [[nodiscard]] std::size_t debug_eval_queue_depth() const noexcept;

    // ---- Six tick phases ----
    void update(float delta_time);        // legacy call shim (forwards to tick)
    void tick(double delta_seconds) noexcept;
    [[nodiscard]] std::uint64_t tick_count() const noexcept;
    // Cumulative execution count per phase (observable; normally each phase
    // count == tick_count)
    [[nodiscard]] std::uint64_t phase_count(SceneTickPhase phase) const noexcept;

private:
    void run_phase(SceneTickPhase phase) noexcept;
    void on_aoi_event(const SceneAoi::Event& event) noexcept;
    // Bridge installed when attrsync and script are both in place (entry via
    // attach_script / attach_attrsync).
    void install_attr_hook_bridge();

    std::uint64_t scene_id_ = 0;
    std::string name_;
    std::unordered_map<std::uint64_t, EntityPtr> entities_;
    std::unordered_map<std::uint64_t, apollo::game::cell::AvatarPtr> avatars_;  // key = PlayerId.value()
    std::vector<apollo::game::core::PlayerId> avatar_order_;  // entry order observable
    SceneAoi aoi_;
    apollo::game::attrsync::AttrSyncManager* attrsync_ = nullptr;  // valid during attach
    std::vector<apollo::game::attrsync::AttrSyncFrame> attrsync_outbound_;
    apollo::script::ScriptRuntime* script_ = nullptr;  // valid during attach
    std::uint64_t attr_hook_frame_budget_ = 200000;    // §5.2 per-frame hook budget

    // §7.1 attach execution queue: the sole cross-thread face (submission
    // mutex + request/result deques).
    std::mutex debug_queue_mutex_;
    std::deque<DebugEvalRequest> debug_queue_;
    std::deque<DebugEvalResult> debug_results_;
    std::size_t debug_eval_queue_depth_ = 8;  // default aligned with the eval
                                              // per-tick throttle
    void run_debug_eval_window();             // fixed debug point in the first beat
    std::uint64_t tick_count_ = 0;
    std::uint64_t phase_counts_[6] = {0, 0, 0, 0, 0, 0};
};

} // namespace apollo::game::world
