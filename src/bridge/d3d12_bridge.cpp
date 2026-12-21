#include "d3d12_bridge.hpp"
#include <dxgi1_6.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include "../graphics/calibration_d3d12.hpp"
#include "../graphics/cloud_merge.hpp"
#include "../graphics/d3d12_command_list9.hpp"
#include "../graphics/metadata_batch_cache.hpp"
#include "../graphics/native_device_identity.hpp"
#include "../graphics/pfd_copy_proof.hpp"
#include "../graphics/pfd_submission_proof.hpp"
#include "../graphics/query_scope.hpp"
#include "../graphics/render_target_shapes.hpp"
#include "../graphics/taxi_button_routes.hpp"
#include "../graphics/write_budget.hpp"
#include "../hooks/render_boundary_observer.hpp"
#include "../shared/bounded_lock.hpp"
#include "../shared/conflicting_addons.hpp"
#include "../shared/hook_timing.hpp"
#include "../shared/lock_hold_stats.hpp"
#include "native_hooks.hpp"
#include "reset_endpoint_probe.hpp"
#include "root_layout.hpp"

namespace taxi_camera::standalone {
namespace {
namespace boundary = engine_hook::render_boundary;
namespace queue_hook = engine_hook::queue_submit;
namespace runtime = scene_runtime;
constexpr GUID LifetimeId{0x986208c6, 0x68b9, 0x450d, {0x86, 0x0c, 0xac, 0x85, 0x60, 0x07, 0x88, 0x01}};
// Retirements per kind, each counted after alive turns false, so the worker's
// sweep in discover_pfds can skip the maps of a kind in which nothing retired.
enum class Retired : unsigned { resources, lists, roots, count };
void note_retired(Retired kind) noexcept;
struct Metadata {
  std::atomic<bool> alive{true};
  std::uint64_t id{};
  virtual void retire() noexcept { alive.store(false); }
  virtual ~Metadata() = default;
};
void defer_handoff_retirement(std::uint64_t key, std::uint64_t handle) noexcept;
struct Resource : Metadata {
  ID3D12Resource* native{};
  std::uint64_t key{};
  D3D12_RESOURCE_DESC desc{};
  // Matches some catalog profile's display, or is a panel texture admitted for
  // aircraft discovery. Only these feed PFD inventory, so only these count
  // draws: shared scene targets would otherwise have every recording thread
  // increment the same counter on every draw.
  bool display_shape{};
  std::atomic<std::uint64_t> draws{};
  std::atomic<std::uint64_t> submission_activity{};
  // Last insertable state left by a closed list, or all-bits when unknown.
  // content_serial advances when that list wrote. covered_serial catches up
  // only when a copy is planned, so a quiet Execute can cover the instrument
  // once instead of on every submission.
  static constexpr UINT kSettledStateUnknown = ~UINT{0};
  std::atomic<UINT> settled_state{kSettledStateUnknown};
  std::atomic<std::uint64_t> content_serial{1};
  std::atomic<std::uint64_t> covered_serial{0};
  std::array<UINT, 4> typed_rtv_refs{};
  void retire() noexcept override {
    alive.store(false, std::memory_order_release);
    runtime::manager().unregister_source_candidate(key, native, id);
    // The last Release runs on whichever thread drops it, inside the runtime's
    // own destruction path. Wait within budget, then let the worker finish it.
    const auto handle = reinterpret_cast<std::uint64_t>(native);
    if (!scene_handoff().try_unregister_resource(key, handle, wait_budget::lifecycle_us))
      defer_handoff_retirement(key, handle);
    note_retired(Retired::resources);
  }
};
struct Root : Metadata {
  PfdRootLayout layout;
  void retire() noexcept override {
    Metadata::retire();
    note_retired(Retired::roots);
  }
};
struct View {
  std::shared_ptr<Resource> resource;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  UINT mip{};
  SIZE_T rtv{};
  // A late bind identifies the resource, not the opaque application's format.
  // Output to such a view uses an explicit bridge-owned typed descriptor.
  bool recovered{};
};
void clear_live_bind(ID3D12GraphicsCommandList* native) noexcept;
struct List : Metadata {
  // Hot scalars written on Reset/ClearState/Targets stay grouped before large subobjects.
  ID3D12GraphicsCommandList* native{};
  std::atomic<std::uint64_t> recording{1};
  std::atomic<std::uint64_t> observation_epoch{};
  std::atomic<std::uint64_t> closed_recording{};
  // Sides this recording stamped itself (Close or RT exit). A shadow is never
  // saved after such a list in the same Execute: the camera is under it.
  std::atomic<unsigned> stamped_sides{};
  std::uint32_t manager_slot = SceneCaptureManager::NoListSlot;
  UINT count{};
  UINT raw_rtv_count{};
  DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN;
  bool depth_known = true;
  bool ready = false;
  bool closing = false;
  bool pfd_dirty = false, pfd_transition = false;
  bool has_tracked_target = false;
  bool targets_dirty = false;
  bool pending_pfds_dirty = false;
  bool raw_om_known = false, raw_has_dsv = false;
  std::array<bool, MaxDisplaySides> pending_rt{};
  ID3D12DescriptorHeap* snapshot_rtvs{};
  ID3D12DescriptorHeap* snapshot_dsvs{};
  // Camera weather: target 0 of the latest bind when it is a camera output (any
  // barrier forgets it), the value before the current bind, and three
  // bridge-owned RTVs for the redirected cloud merge (cloud_merge.hpp).
  ID3D12DescriptorHeap* cloud_rtvs{};
  View cloud_scene{}, cloud_previous{};
  std::array<View, 8> targets{};
  std::array<View, MaxDisplaySides> pending_pfds{};
  std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> raw_rtvs{};
  D3D12_CPU_DESCRIPTOR_HANDLE raw_dsv{};
  PfdCopyProof copy_proof;
  QueryScope queries;
  PfdGraphicsState graphics;
  PfdSubmissionProof submission_proof;
  ~List() override {
    if (snapshot_rtvs)
      snapshot_rtvs->Release();
    if (snapshot_dsvs)
      snapshot_dsvs->Release();
    if (cloud_rtvs)
      cloud_rtvs->Release();
  }
  void retire() noexcept override {
    alive.store(false, std::memory_order_release);
    clear_live_bind(native);
    boundary::unregister_list(native, id);
    runtime::manager().destroy_command_list(native, id);
    note_retired(Retired::lists);
  }
};
inline void clear_targets(List& l) noexcept {
  if (l.targets_dirty) {
    for (auto& target : l.targets)
      target = {};
    l.targets_dirty = false;
    l.has_tracked_target = false;
  }
  l.count = 0;
}
inline void clear_pending_pfds(List& l) noexcept {
  if (l.pending_pfds_dirty) {
    for (auto& pending : l.pending_pfds)
      pending = {};
    l.pending_pfds_dirty = false;
  }
  l.pending_rt = {};
}
inline void clear_cloud_views(List& l) noexcept {
  if (l.cloud_scene.resource)
    l.cloud_scene = {};
  if (l.cloud_previous.resource)
    l.cloud_previous = {};
}
inline void clear_raw_om(List& l) noexcept {
  if (l.raw_rtv_count) {
    for (UINT i = 0; i < l.raw_rtv_count && i < l.raw_rtvs.size(); ++i)
      l.raw_rtvs[i] = {};
    l.raw_rtv_count = 0;
  }
  if (l.raw_has_dsv) {
    l.raw_dsv = {};
    l.raw_has_dsv = false;
  }
}
class Lifetime final : public IUnknown {
 public:
  explicit Lifetime(std::shared_ptr<Metadata> p) : value_(std::move(p)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown))
      return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --references_;
    if (!n) {
      value_->retire();
      delete this;
    }
    return n;
  }

 private:
  std::atomic<ULONG> references_{1};
  std::shared_ptr<Metadata> value_;
};
struct DeferredSourceCandidate {
  ID3D12Resource* native{};
  std::uint64_t id{};
  source_state::Model initial{};
};
struct DeferredHandoffRetirement {
  std::uint64_t key{}, handle{};
};
// A display settlement whose Close could not take the registry lock in budget.
// Replayed in Close order by the next lock holder before any cover is planned.
struct DeferredSettlement {
  PfdSubmissionProof::Settlement row{};
};
// Bounded shared acquisition of an SRW lock through BoundedLock.
struct SharedSrw {
  SRWLOCK* lock;
  bool try_lock() noexcept { return TryAcquireSRWLockShared(lock) != FALSE; }
  void unlock() noexcept { ReleaseSRWLockShared(lock); }
};
// Read-mostly mirror of a registry map for simulator-thread lookups. Every
// writer already holds the registry lock and changes a shard under its
// exclusive SRW lock, so registry holders may still read the maps themselves.
// Readers take one shard shared within the per-command budget and never the
// registry lock; the 2026-09-26 lock trace showed 3.5-6k list and ~5k resource
// lookups per second taking it. A miss, a retired entry or a busy shard is not
// evidence: callers fall back to the registry map.
template <class Key, class Item>
class RegistryIndex {
 public:
  std::shared_ptr<Item> find(Key key) const noexcept {
    auto& shard = shard_for(key);
    SharedSrw shared{&shard.lock};
    const BoundedLock bounded(shared, wait_budget::recording_us, nullptr, hook_timing::index_lock);
    if (!bounded)
      return {};
    const auto it = shard.map.find(key);
    return it != shard.map.end() && it->second->alive.load(std::memory_order_acquire) ? it->second : nullptr;
  }
  template <class F>
  bool inspect(Key key, F&& fn) const noexcept {
    auto& shard = shard_for(key);
    SharedSrw shared{&shard.lock};
    const BoundedLock bounded(shared, wait_budget::recording_us, nullptr, hook_timing::index_lock);
    if (!bounded)
      return false;
    const auto it = shard.map.find(key);
    if (it == shard.map.end() || !it->second->alive.load(std::memory_order_acquire))
      return false;
    fn(*it->second);
    return true;
  }
  // Registry lock held.
  void assign(Key key, const std::shared_ptr<Item>& item) {
    auto& shard = shard_for(key);
    AcquireSRWLockExclusive(&shard.lock);
    try {
      shard.map[key] = item;
    } catch (...) {
      shard.map.erase(key);  // No stale mirror entry; lookups use the registry.
    }
    ReleaseSRWLockExclusive(&shard.lock);
  }
  // Registry lock held. Removes the entry only if it still names this item.
  void erase(Key key, const Item* item) noexcept {
    auto& shard = shard_for(key);
    AcquireSRWLockExclusive(&shard.lock);
    if (const auto it = shard.map.find(key); it != shard.map.end() && it->second.get() == item)
      shard.map.erase(it);
    ReleaseSRWLockExclusive(&shard.lock);
  }
  // Registry lock held.
  void erase_retired() noexcept {
    for (auto& shard : shards_) {
      AcquireSRWLockExclusive(&shard.lock);
      std::erase_if(shard.map, [](const auto& entry) { return !entry.second->alive.load(std::memory_order_acquire); });
      ReleaseSRWLockExclusive(&shard.lock);
    }
  }

 private:
  struct alignas(64) Shard {
    mutable SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<Key, std::shared_ptr<Item>> map;
  };
  Shard& shard_for(Key key) const noexcept {
    const auto hash = (reinterpret_cast<std::uintptr_t>(key) >> 4) * 0x9e3779b97f4a7c15ull;
    return shards_[(hash >> 60) & 15];
  }
  mutable std::array<Shard, 16> shards_;
};
// Read-mostly sharded mirror of Registry::rtvs for simulator-thread lookups.
// Every writer holds Registry::mutex and updates a shard under its exclusive
// SRW lock. On allocation failure during assign(), incomplete_ forces readers
// to fall back to Registry::mutex until clear() rebuilds the mirror.
class RtvIndex {
 public:
  enum class Lookup : std::uint8_t { miss, hit, contended };
  Lookup find(SIZE_T handle, View& out) const noexcept {
    if (incomplete_.load(std::memory_order_acquire))
      return Lookup::contended;
    auto& shard = shard_for(handle);
    SharedSrw shared{&shard.lock};
    const BoundedLock bounded(shared, wait_budget::recording_us, nullptr, hook_timing::index_lock);
    if (!bounded)
      return Lookup::contended;
    const auto it = shard.map.find(handle);
    if (it == shard.map.end())
      return Lookup::miss;
    out = it->second;
    return Lookup::hit;
  }
  void assign(SIZE_T handle, const View& view) noexcept {
    auto& shard = shard_for(handle);
    AcquireSRWLockExclusive(&shard.lock);
    try {
      shard.map[handle] = view;
    } catch (...) {
      shard.map.erase(handle);
      incomplete_.store(true, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&shard.lock);
  }
  void erase(SIZE_T handle) noexcept {
    auto& shard = shard_for(handle);
    AcquireSRWLockExclusive(&shard.lock);
    shard.map.erase(handle);
    ReleaseSRWLockExclusive(&shard.lock);
  }
  void clear() noexcept {
    for (auto& shard : shards_) {
      AcquireSRWLockExclusive(&shard.lock);
      shard.map.clear();
      ReleaseSRWLockExclusive(&shard.lock);
    }
    incomplete_.store(false, std::memory_order_release);
  }
  void erase_recovered() noexcept {
    for (auto& shard : shards_) {
      AcquireSRWLockExclusive(&shard.lock);
      std::erase_if(shard.map, [](const auto& entry) { return entry.second.recovered; });
      ReleaseSRWLockExclusive(&shard.lock);
    }
  }
  void erase_retired() noexcept {
    for (auto& shard : shards_) {
      AcquireSRWLockExclusive(&shard.lock);
      std::erase_if(shard.map, [](const auto& entry) { return !entry.second.resource || !entry.second.resource->alive; });
      ReleaseSRWLockExclusive(&shard.lock);
    }
  }

 private:
  struct alignas(64) Shard {
    mutable SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<SIZE_T, View> map;
  };
  Shard& shard_for(SIZE_T handle) const noexcept {
    const auto hash = (static_cast<std::uint64_t>(handle) >> 3) * 0x9e3779b97f4a7c15ull;
    return shards_[(hash >> 60) & 15];
  }
  mutable std::array<Shard, 16> shards_;
  std::atomic<bool> incomplete_{false};
};
struct Registry {
  std::recursive_mutex mutex;
  // Only demand transitions and publication of a real Reset/new-list proof
  // take this lock. Ordinary setters and metadata callbacks never take it.
  std::mutex observation_mutex;
  // Read by every hook call, so kept off the lock words above, which every
  // acquisition on any thread writes.
  alignas(64) std::atomic<std::uint64_t> observation_epoch{1};  // Odd: observing; even: idle.
  std::atomic<std::uint64_t> session_recording_floor{};
  std::atomic<bool> diagnostics_enabled{};
  std::atomic<std::uint64_t> list_lookup_calls{}, list_cache_hits{}, list_registry_lookups{};
  // Always counted: list lookups the per-thread cache could not serve, each of
  // which takes the registry lock. On its own line; misses come from every thread.
  alignas(64) std::atomic<std::uint64_t> list_misses{};
  alignas(64) std::atomic<std::uint64_t> idle_state_bypasses{}, idle_callback_bypasses{}, observation_invalidations{};
  // Simulator threads wait on the locks above only within wait_budget. These
  // count the expired waits per site; the worker drains the deferred rings.
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(ContentionSite::count)> contention{};
  DeferredRing<DeferredSourceCandidate, 64> deferred_sources;
  DeferredRing<DeferredHandoffRetirement, 256> deferred_handoff;
  std::atomic<std::uint64_t> deferred_lifecycle{};
  // Per kind: retirements (any thread, rare), and the count discover_pfds
  // last loaded before sweeping (registry lock held).
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(Retired::count)> retired{};
  std::array<std::uint64_t, static_cast<unsigned>(Retired::count)> swept{};
  // A descriptor hook skipped its bookkeeping, so an RTV/DSV entry may name a
  // resource the descriptor no longer references. No PFD write may trust the
  // view maps until discover_pfds clears them and live backfill relearns.
  std::atomic<bool> views_stale{};
  // Settlements a Close could not record within budget. The rows are replayed
  // in push order by the next registry lock holder (a later Close, the next
  // plan_display_submission, or the worker), so settled_state always reflects
  // the last closed list by the time an Execute plans a carried cover, and a
  // skip alone never refuses the PR 68 arm-to-first-stamp cover. Only ring
  // overflow (rows lost) sets settlement_stale; discover_pfds then forgets
  // every settled state without advancing covered_serial, so the next
  // observed Close re-arms the cover instead of waiting for a new write.
  DeferredRing<DeferredSettlement, 64> deferred_settlements;
  std::atomic<bool> settlement_stale{};
  std::atomic<std::uint64_t> settlement_skips{}, settlement_replays{}, settlement_stale_events{};
  std::atomic<std::uint64_t> carried_covers{}, carried_refused_stale{};
  // Registration/observation failures are rare and self-limiting; a sustained
  // rate means a hook is retrying the same failure on every command. Halt
  // admission and disarm for the rest of the process instead of spinning.
  static constexpr std::uint64_t FailureStormPerSecond = 100;
  std::atomic<std::uint64_t> failure_window_ms{}, failure_window_count{}, failure_rate_peak{};
  std::atomic<bool> admission_halted{};
  // Watchdog gate. False makes every hook idle and every PFD plan not_ready.
  // armed, device, key and ready are read by every hook call; the counters
  // around them are written from every thread, so each group has its own line.
  alignas(64) std::atomic<bool> armed{true};
  alignas(64) std::atomic<std::uint64_t> frame_pulse{};  // Every Close on every thread.
  alignas(64) ID3D12Device* device{};
  std::uint64_t key{}, next_id = 0;
  UINT rtv_stride{}, dsv_stride{};
  std::atomic<bool> ready{};
  alignas(64) std::atomic<std::uint64_t> failures{}, draws{}, clear_states{};
  // PassBegin reports that reached the manager's global path: the pass bound
  // no RTV, or bound RTVs the bridge could not resolve to tracked resources.
  std::atomic<std::uint64_t> pass_no_targets{}, pass_unresolved_targets{};
  // Camera weather (cloud_merge.hpp): camera cloud merges sent into the camera
  // output, and those that could not be. cloud_scene_seen is set when a list
  // first holds a camera output as its cloud_scene; until then barriers skip
  // the list lookup that forgets it.
  std::atomic<std::uint64_t> cloud_merge_redirects{}, cloud_merge_refusals{};
  std::atomic<bool> cloud_scene_seen{};
  // Recordings invalidated on the next hit after a contended find_list miss,
  // and lists admitted mid-recording (unobserved, awaiting their Reset).
  std::atomic<std::uint64_t> contended_invalidations{}, unobserved_admissions{};
  std::atomic<const char*> error{"not_started"};
  // The latest refused command-list registration: the step and its reason.
  std::atomic<const char*> list_refused_by{"none"}, list_refusal_reason{"none"};
  std::atomic<std::uint32_t> boundary_chained{}, boundary_pending{};
  std::atomic<std::uint64_t> boundary_accepted{};
  std::unordered_map<ID3D12Resource*, std::shared_ptr<Resource>> resources;
  std::unordered_map<ID3D12RootSignature*, std::shared_ptr<Root>> roots;
  std::unordered_map<ID3D12GraphicsCommandList*, std::shared_ptr<List>> lists;
  // Mirrors of lists and resources for lookups without the registry lock.
  // Written only beside the maps above, under the registry lock.
  RegistryIndex<ID3D12GraphicsCommandList*, List> list_index;
  RegistryIndex<ID3D12Resource*, Resource> resource_index;
  std::unordered_map<SIZE_T, View> rtvs;
  RtvIndex rtv_index;
  std::unordered_map<SIZE_T, DXGI_FORMAT> dsvs;
  TaxiButtonRoutes routes;
  const profiles::AircraftProfile* profile = &profiles::A380;
  unsigned active_mask{}, calibration_mask{};
  // Active sides still inside their minimum PLEASE WAIT time.
  unsigned waiting_mask{};
  // Active sides showing the door camera page.
  unsigned door_mask{};
  std::array<std::shared_ptr<Resource>, MaxDisplaySides> selected_resources{};
  std::array<std::atomic<ID3D12Resource*>, MaxDisplaySides> selected_native{};
  std::array<std::atomic<std::uint64_t>, MaxDisplaySides> selected_ids{};
  std::atomic<unsigned> selected_mask{};
  // True when a quiet Execute (no display slots used in the batch) must still
  // enter plan_display_submission under r.mutex (snapshot, shadow transition or
  // restore, or an uncovered selected display).
  alignas(64) std::atomic<bool> planner_needs_quiet_batches{true};
  std::atomic<std::uint64_t> queue_patch_generation{1};
  std::array<std::uint64_t, MaxDisplaySides> queue_patch_targets{};
  unsigned queue_patch_camera{}, queue_patch_calibration{}, queue_patch_waiting{}, queue_patch_door{};
  // Pointer, not id: a set-up aircraft keeps its id across layouts.
  const profiles::AircraftProfile* queue_patch_profile{};
  std::atomic<std::uint64_t> queue_patch_plans{};
  // Display snapshot (PFD routing). Guarded by mutex; the submission planner
  // reads it under its try-lock. The pool raises snapshot_completed to the
  // serial of each readback whose covering fence has passed.
  struct DisplaySnapshot {
    std::shared_ptr<Resource> target;
    ID3D12Resource* buffer{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    bool bgra{};
    std::uint64_t serial{}, requested_ms{}, planned_ms{};
    // Copies planned for this serial. A replan can overlap an earlier copy
    // into the same buffer, so only the latest plan's completion
    // ((serial << 8) | plans) means the buffer is final.
    std::uint64_t plans{};
  } snapshot;
  std::uint64_t snapshot_serials{};
  // Display identity research: call stacks of display-shaped texture
  // creations, written under the registry lock, read by the control thread.
  std::array<DisplayCreationRecord, 32> display_creations{};
  // Display identity research: distinct (source ID << 32 | destination ID)
  // copies between two tracked display textures, set from recording hooks.
  std::array<std::atomic<std::uint64_t>, 64> display_feeds{};
  std::atomic<std::uint64_t> display_feed_next{};
  std::array<std::uint64_t, MaxDisplaySides> named_targets{};  // Guarded by mutex.
  // Last snapshot failure step and HRESULT/Win32 code, for bridge.log.
  std::atomic<const char*> snapshot_failure{""};
  std::atomic<long> snapshot_failure_code{};
  std::uint64_t display_creation_count{};
  std::atomic<std::uint64_t> snapshot_completed{}, snapshot_plans{};
  // Display shadow, per camera side: the panel's own pixels under the side's
  // camera area. Some instruments (FlyByWire A380X) repaint only what changed
  // and assume the texture still holds what they drew; the last camera picture
  // would stay where they draw nothing. While a side's camera runs on queue
  // copies only (queue), every Execute that draws the display gets the shadow
  // copied back just before the instrument's first write, and the area saved
  // again just before the camera copy, so the shadow follows the instrument.
  // When the camera stops (restoring), the shadow goes back before the
  // instrument's next write. direct stamps as before and leaves the shadow as
  // it was (Close-time stamps land inside the instrument's own list, where
  // nothing can be saved before them): a camera that starts before the worker
  // has a buffer for its area, or whose queue copies fall behind. Guarded by
  // mutex; the planner reads it under its try-lock, Close-time delivery under
  // its bounded lock.
  enum class ShadowMode : std::uint8_t { off, queue, direct, restoring };
  struct DisplayShadow {
    ShadowMode mode = ShadowMode::off;
    std::shared_ptr<Resource> target;
    D3D12_RECT area{};
    // Owned DEFAULT-heap buffer, COMMON between packets, at footprint (the
    // area's size and typed format). The worker creates it for each routed
    // side before its camera starts, and releases it; recorded packets hold
    // their own references.
    ID3D12Resource* buffer{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    // The queue of the first save. Copies on another queue are not ordered
    // with this shadow's, so they neither save nor restore it. retake_queue:
    // the instrument wrote the display on that other queue and missed the
    // shadow; a camera copy there may take the shadow again (a baseline),
    // once every shadow copy on the old queue has completed. retake_ms is the
    // first such miss, retake_seen_ms the latest. A copy dropped there never
    // completes, so when the misses go on past kShadowConfirmMs the side goes
    // to direct stamps; when they stop that long, the retake is forgotten.
    ID3D12CommandQueue *queue{}, *retake_queue{};
    // saved: a save into buffer was planned. confirmed: one has completed, so
    // buffer holds panel pixels. clean: in planned order, the area holds panel
    // pixels (no camera copy since the start or the last restore).
    bool saved{}, confirmed{}, clean{}, fallback{};
    // Serials of this side's shadow copies. shadow_completed[side] rises to
    // each one whose covering fence has passed, shadow_dropped[side] to each
    // one that will not run; handled_drop is the last drop acted on. Both are
    // raised before the next plan on the submitting thread.
    std::uint64_t serial{}, first_save_serial{}, restore_serial{}, handled_drop{};
    std::uint64_t started_ms{}, planned_ms{}, uncovered_ms{}, retake_ms{}, retake_seen_ms{};
    // The display dirty_id may still hold this side's camera: a camera copy or
    // stamp was planned, and no restore has completed since. A camera that
    // starts on it is not clean: its first save is a baseline.
    bool dirty{};
    std::uint64_t dirty_id{};
  };
  std::array<DisplayShadow, MaxDisplaySides> shadows{};
  std::array<std::atomic<std::uint64_t>, MaxDisplaySides> shadow_completed{}, shadow_dropped{};
  // Saves and restores planned (entry: before the instrument's first write
  // while the camera runs), instrument writes the shadow missed, Close-time
  // camera writes held for it, sides that fell back to direct stamps, and
  // saves taken while the area may hold a camera picture (baselines).
  std::atomic<std::uint64_t> shadow_saves{}, shadow_entry_restores{}, shadow_restores{}, shadow_lost_writes{}, shadow_held{},
      shadow_fallbacks{}, shadow_baselines{};
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(ShadowLostWrite::count)> shadow_lost_by{};
  // Shadow-carrying copies that did not run, by where they were dropped.
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(pfd_submission::DropSource::count)> shadow_drop_sources{};
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(DisplaySubmissionOutcome::count)> queue_outcomes{};
  std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(PfdSubmissionProof::Refusal::count)> queue_proof_refusals{};
  std::atomic<unsigned> queue_last_proof_flags{};
  std::array<std::atomic<std::uint64_t>, 81> queue_prefix_blockers{};
  std::atomic<std::uint64_t> selected_draws{}, selected_rt_metadata{}, selected_rt_callbacks{}, selected_pending_matches{};
  std::atomic<std::uint64_t> selected_view_resolved{}, selected_view_rejected{}, copy_attempts{}, copy_rejected{};
  std::atomic<const char*> copy_error{"not_attempted"};
  std::array<std::atomic<std::uint64_t>, 32> selected_exit_scopes{};
  std::atomic<std::uint64_t> calibration_clears{};
  std::atomic<std::uint64_t> selected_exit_base{}, selected_exit_nonbase{}, selected_exit_split{};
  std::atomic<std::uint64_t> fallback_attempts{}, fallback_stamps{}, fallback_query_refused{}, fallback_state_refused{};
  std::atomic<std::uint64_t> recording_end_draws{}, shader_deferred{}, close_forward_refused{};
  bool close_forward_verified = false;
  // Bootstrap-time owner of the saved Close forward, for triage when the
  // native endpoint proof fails. Basename only: logs are shared publicly.
  char close_endpoint_module[64]{};
  const char* close_endpoint_location = "unknown";
  bool reset_forward_verified = false;
  char reset_endpoint_module[64]{};
  const char* reset_endpoint_location = "unknown";
  const char* reset_endpoint_kind = "unknown";
  char conflicting_addon[64]{};
  bool device_proxied{};
  std::atomic<std::uint64_t> preferred_copy_attempts{}, preferred_copy_stamps{}, preferred_copy_no_proof{};
  std::atomic<const char*> preferred_copy_reason{"not_attempted"};
  std::atomic<std::uint64_t> dynamic_depth_bias_calls{}, dynamic_strip_cut_calls{};
  std::atomic<std::uint64_t> sample_position_calls{};
  WriteBudget calibration_budget;
  // Late-attach learn-on-use. After this is false, barrier/copy/OM extra work is
  // one relaxed load. Never allocate or lock unless this flag is still set.
  std::atomic<bool> live_backfill{};
  std::uint64_t backfill_started_ms{};
  std::uint64_t backfill_inventory_ms{};
  bool backfill_full_window{};
  // Full classifications the window ran (the seen set and the registry index
  // both missed), those that could not describe or admit the pointer, and
  // classified pointers the seen set had no free slot for. For bridge.log.
  std::atomic<std::uint64_t> backfill_classifications{}, backfill_unclassified{}, backfill_unremembered{};
  // Pointers classified since the window opened, plus every live registry
  // entry when it reopened, so each resource is described once per window
  // rather than on every copy and RT barrier. A pointer without a free slot is
  // classified on every use; 1024 slots never evict and could not hold a
  // flight load's resources, and the copy hook cost 14-21 us per call on
  // Render_Thread through each window (2026-10-04 logs; 0.1-0.4 us after).
  // Fixed size (512 KiB), so memory stays bounded.
  struct SeenResources {
    static constexpr unsigned Bits = 16;
    static constexpr unsigned Capacity = 1u << Bits;
    static constexpr unsigned Probes = 16;
    std::array<std::atomic<ID3D12Resource*>, Capacity> slots{};
    // Fibonacci hashing: the product's top bits depend on every address bit,
    // so neighbouring heap objects spread over the whole table.
    static unsigned slot(ID3D12Resource* p) noexcept {
      return static_cast<unsigned>(((reinterpret_cast<std::uintptr_t>(p) >> 4) * 0x9e3779b97f4a7c15ull) >> (64 - Bits));
    }
    // Marks a forgotten pointer. Never an object address; keeps the probe runs
    // of later pointers intact, and remember never reuses it.
    static ID3D12Resource* forgotten() noexcept { return reinterpret_cast<ID3D12Resource*>(std::uintptr_t{1}); }
    bool contains(ID3D12Resource* p) const noexcept {
      auto i = slot(p);
      for (unsigned n = 0; n < Probes; ++n) {
        const auto value = slots[i].load(std::memory_order_relaxed);
        if (value == p)
          return true;
        if (!value)
          return false;
        i = (i + 1) & (Capacity - 1);
      }
      return false;
    }
    bool remember(ID3D12Resource* p) noexcept {
      auto i = slot(p);
      for (unsigned n = 0; n < Probes; ++n) {
        ID3D12Resource* expected = nullptr;
        if (slots[i].compare_exchange_strong(expected, p, std::memory_order_relaxed) || expected == p)
          return true;
        i = (i + 1) & (Capacity - 1);
      }
      return false;
    }
    // Creation thread only, before the new object at p reaches the
    // application: no thread can be classifying it yet, and the previous
    // object at p was released before it was created, so no correct
    // application is still recording that one. Clears every copy in p's run.
    void forget(ID3D12Resource* p) noexcept {
      auto i = slot(p);
      for (unsigned n = 0; n < Probes; ++n) {
        auto value = slots[i].load(std::memory_order_relaxed);
        if (!value)
          return;
        if (value == p)
          slots[i].compare_exchange_strong(value, forgotten(), std::memory_order_relaxed);
        i = (i + 1) & (Capacity - 1);
      }
    }
  } seen_resources;
  struct LiveBindHint {
    // One slot per in-flight list. A global hint was wiped by Reset/ClearState
    // on any other list, so MSFS association never survived cockpit recording.
    static constexpr unsigned Slots = 64;
    std::mutex mutex;
    std::array<std::atomic<ID3D12GraphicsCommandList*>, Slots> lists{};
    std::array<std::atomic<ID3D12Resource*>, Slots> resources{};
    std::array<std::atomic<unsigned>, Slots> entries{};
    std::array<std::uint64_t, Slots> generations{};
    void note(ID3D12GraphicsCommandList* native, ID3D12Resource* p, std::uint64_t generation = 0) noexcept {
      if (!native)
        return;
      const std::lock_guard lock(mutex);
      int empty = -1;
      for (unsigned i = 0; i < Slots; ++i) {
        const auto owner = lists[i].load(std::memory_order_relaxed);
        if (owner == native) {
          if (entries[i].load(std::memory_order_relaxed) && resources[i].load(std::memory_order_relaxed) == p &&
              generations[i] == generation)
            return;
          resources[i].store(p, std::memory_order_relaxed);
          generations[i] = generation;
          entries[i].store(p && !entries[i].load(std::memory_order_relaxed) ? 1u : 2u, std::memory_order_relaxed);
          return;
        }
        if (!owner && empty < 0)
          empty = static_cast<int>(i);
      }
      if (empty < 0)
        return;
      const auto i = static_cast<unsigned>(empty);
      ID3D12GraphicsCommandList* expected = nullptr;
      if (!lists[i].compare_exchange_strong(expected, native, std::memory_order_relaxed) && expected != native)
        return;
      resources[i].store(p, std::memory_order_relaxed);
      generations[i] = generation;
      entries[i].store(p ? 1u : 2u, std::memory_order_relaxed);
    }
    ID3D12Resource* take(ID3D12GraphicsCommandList* native, std::uint64_t* generation = nullptr) noexcept {
      if (!native)
        return nullptr;
      const std::lock_guard lock(mutex);
      for (unsigned i = 0; i < Slots; ++i) {
        if (lists[i].load(std::memory_order_relaxed) != native)
          continue;
        auto* result = entries[i].load(std::memory_order_relaxed) == 1 ? resources[i].load(std::memory_order_relaxed) : nullptr;
        if (generation)
          *generation = result ? generations[i] : 0;
        entries[i].store(0, std::memory_order_relaxed);
        resources[i].store(nullptr, std::memory_order_relaxed);
        lists[i].store(nullptr, std::memory_order_relaxed);
        return result;
      }
      return nullptr;
    }
    void clear(ID3D12GraphicsCommandList* native) noexcept {
      if (!native)
        return;
      const std::lock_guard lock(mutex);
      for (unsigned i = 0; i < Slots; ++i)
        if (lists[i].load(std::memory_order_relaxed) == native) {
          entries[i].store(0, std::memory_order_relaxed);
          resources[i].store(nullptr, std::memory_order_relaxed);
          lists[i].store(nullptr, std::memory_order_relaxed);
        }
    }
    void clear_all() noexcept {
      const std::lock_guard lock(mutex);
      for (unsigned i = 0; i < Slots; ++i) {
        entries[i].store(0, std::memory_order_relaxed);
        resources[i].store(nullptr, std::memory_order_relaxed);
        lists[i].store(nullptr, std::memory_order_relaxed);
      }
    }
  } live_bind;
  std::array<std::atomic<ID3D12Resource*>, 64> backfill_displays{};
  // Monotonic negative filter: retirement never clears shared bits. False
  // positives take the exact registry lookup; a tracked display cannot vanish.
  static constexpr unsigned DisplayFilterWords = 256;
  static constexpr unsigned DisplayFilterBits = DisplayFilterWords * 64;
  std::array<std::atomic<std::uint64_t>, DisplayFilterWords> display_filter{};
  static std::pair<unsigned, unsigned> display_filter_bits(ID3D12Resource* p) noexcept {
    auto x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    constexpr unsigned mask = DisplayFilterBits - 1;
    return {static_cast<unsigned>(x) & mask, static_cast<unsigned>(x >> 14) & mask};
  }
  void remember_display(ID3D12Resource* p) noexcept {
    const auto [b1, b2] = display_filter_bits(p);
    const auto w1 = b1 / 64, w2 = b2 / 64;
    const auto m1 = 1ull << (b1 % 64), m2 = 1ull << (b2 % 64);
    if (w1 == w2) {
      display_filter[w1].fetch_or(m1 | m2, std::memory_order_release);
    } else {
      display_filter[w1].fetch_or(m1, std::memory_order_release);
      display_filter[w2].fetch_or(m2, std::memory_order_release);
    }
  }
  bool may_be_display(ID3D12Resource* p) const noexcept {
    const auto [b1, b2] = display_filter_bits(p);
    return (display_filter[b1 / 64].load(std::memory_order_acquire) & (1ull << (b1 % 64))) != 0 &&
           (display_filter[b2 / 64].load(std::memory_order_acquire) & (1ull << (b2 % 64))) != 0;
  }
  // The same for RTV handles: two independent SplitMix64 bits are set before
  // any view is stored under its handle in rtvs and never cleared, so a miss
  // proves the handle maps nothing.
  static constexpr unsigned RtvFilterWords = 512;
  static constexpr unsigned RtvFilterBits = RtvFilterWords * 64;
  std::array<std::atomic<std::uint64_t>, RtvFilterWords> rtv_filter{};
  static std::pair<unsigned, unsigned> rtv_filter_bits(SIZE_T handle) noexcept {
    auto x = static_cast<std::uint64_t>(handle);
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    constexpr unsigned mask = RtvFilterBits - 1;
    return {static_cast<unsigned>(x) & mask, static_cast<unsigned>(x >> 15) & mask};
  }
  void remember_rtv(SIZE_T handle) noexcept {
    const auto [b1, b2] = rtv_filter_bits(handle);
    const auto w1 = b1 / 64, w2 = b2 / 64;
    const auto m1 = 1ull << (b1 % 64), m2 = 1ull << (b2 % 64);
    if (w1 == w2) {
      rtv_filter[w1].fetch_or(m1 | m2, std::memory_order_release);
    } else {
      rtv_filter[w1].fetch_or(m1, std::memory_order_release);
      rtv_filter[w2].fetch_or(m2, std::memory_order_release);
    }
  }
  bool may_track_rtv(SIZE_T handle) const noexcept {
    const auto [b1, b2] = rtv_filter_bits(handle);
    return (rtv_filter[b1 / 64].load(std::memory_order_acquire) & (1ull << (b1 % 64))) != 0 &&
           (rtv_filter[b2 / 64].load(std::memory_order_acquire) & (1ull << (b2 % 64))) != 0;
  }
};
void refresh_planner_fast_state(Registry& r) noexcept;
// Hooks call this several times per command, millions of times a second
// across the simulator's threads (2026-10-04 CPU trace: ~9 ms/s of self time
// as an out-of-line guarded static). The inline path is one acquire load.
std::atomic<Registry*> registry_instance{nullptr};
[[gnu::noinline]] Registry& create_registry() {
  static auto* r = new Registry;
  registry_instance.store(r, std::memory_order_release);
  return *r;
}
[[gnu::always_inline]] inline Registry& registry() {
  if (auto* r = registry_instance.load(std::memory_order_acquire))
    return *r;
  return create_registry();
}
void clear_live_bind(ID3D12GraphicsCommandList* native) noexcept {
  registry().live_bind.clear(native);
}
// Release after the caller's alive=false: a sweep whose acquire load sees this
// count also sees that object dead.
void note_retired(Retired kind) noexcept {
  registry().retired[static_cast<unsigned>(kind)].fetch_add(1, std::memory_order_release);
}
void defer_handoff_retirement(std::uint64_t key, std::uint64_t handle) noexcept {
  auto& r = registry();
  r.contention[static_cast<unsigned>(ContentionSite::handoff_lifecycle)].fetch_add(1, std::memory_order_relaxed);
  r.deferred_lifecycle.fetch_add(1, std::memory_order_relaxed);
  r.deferred_handoff.push({key, handle});
}
// How long each source line held the registry, for the bridge log. Nested
// recursive holds are reported separately and overlap their outer hold.
LockHoldStats& registry_lock_holds() noexcept {
  static LockHoldStats stats;
  return stats;
}
// Bounded registry acquisition for simulator threads. The registry is recursive,
// so an owning thread always succeeds; only cross-thread contention can expire.
struct RegistryLock : BoundedLock<std::recursive_mutex> {
  RegistryLock(Registry& r, std::uint32_t budget_us, ContentionSite site, std::uint32_t line = __builtin_LINE()) noexcept
      : BoundedLock(r.mutex, budget_us, &r.contention[static_cast<unsigned>(site)], hook_timing::registry_lock),
        line_(line),
        start_(__rdtsc()) {}
  ~RegistryLock() {
    if (owns_lock()) {
      const auto held = __rdtsc() - start_;
      unlock();
      registry_lock_holds().record(line_, held);
    }
  }
  RegistryLock(const RegistryLock&) = delete;
  RegistryLock& operator=(const RegistryLock&) = delete;

 private:
  std::uint32_t line_;
  std::uint64_t start_;
};
// Blocking registry acquisition for the bridge's own worker threads. A marked
// worker runs above normal while it holds the lock (lock_holder_priority).
struct WorkerRegistryLock {
  explicit WorkerRegistryLock(Registry& r, std::uint32_t line = __builtin_LINE()) : mutex_(r.mutex), line_(line) {
    lock_holder_priority::enter();
    mutex_.lock();
    start_ = __rdtsc();
  }
  ~WorkerRegistryLock() {
    const auto held = __rdtsc() - start_;
    mutex_.unlock();
    lock_holder_priority::leave();
    registry_lock_holds().record(line_, held);
  }
  WorkerRegistryLock(const WorkerRegistryLock&) = delete;
  WorkerRegistryLock& operator=(const WorkerRegistryLock&) = delete;

 private:
  std::recursive_mutex& mutex_;
  std::uint32_t line_;
  std::uint64_t start_ = 0;
};
void count_contention(ContentionSite site) noexcept {
  registry().contention[static_cast<unsigned>(site)].fetch_add(1, std::memory_order_relaxed);
}
bool observation_enabled() noexcept {
  auto& r = registry();
  return (r.observation_epoch.load(std::memory_order_acquire) & 1u) != 0 && r.armed.load(std::memory_order_acquire);
}
bool recording_observed(const List& list) noexcept {
  const auto epoch = registry().observation_epoch.load(std::memory_order_acquire);
  return (epoch & 1u) && list.observation_epoch.load(std::memory_order_acquire) == epoch;
}
bool idle_callback() noexcept {
  auto& r = registry();
  if (observation_enabled())
    return false;
  if (r.diagnostics_enabled.load(std::memory_order_relaxed))
    r.idle_callback_bypasses.fetch_add(1, std::memory_order_relaxed);
  return true;
}
constexpr std::array<DXGI_FORMAT, 4> TypedFormats{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM,
                                                  DXGI_FORMAT_B8G8R8A8_UNORM_SRGB};
// Camera pixels (compositor alpha 255) keep their compositor codes on UNORM and
// sRGB views. The chosen typed encoding still sets how overlays (alpha 0) and
// calibration clears are stored; UNKNOWN refuses delivery to the view.
DXGI_FORMAT output_format(const View& view) noexcept {
  if (!view.resource || !view.resource->alive || view.mip)
    return DXGI_FORMAT_UNKNOWN;
  if (!view.recovered)
    return std::find(TypedFormats.begin(), TypedFormats.end(), view.format) != TypedFormats.end() ? view.format : DXGI_FORMAT_UNKNOWN;
  // Recovered binds identify the resource, not the application's opaque RTV
  // format. Prefer the single observed typed RTV encoding on typeless displays
  // so overlays authored like aircraft UI get the same HW sRGB encode as the
  // aircraft's own UI. With no typed evidence, keep UNORM (cannot invent sRGB).
  const auto format = view.resource->desc.Format;
  const auto from_typed_refs = [&](unsigned first, unsigned last, DXGI_FORMAT fallback) noexcept {
    unsigned count = 0;
    DXGI_FORMAT found = fallback;
    for (unsigned i = first; i <= last; ++i)
      if (view.resource->typed_rtv_refs[i]) {
        found = TypedFormats[i];
        ++count;
      }
    return count == 1 ? found : count == 0 ? fallback : DXGI_FORMAT_UNKNOWN;
  };
  if (format == DXGI_FORMAT_R8G8B8A8_TYPELESS)
    return from_typed_refs(0, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
  if (format == DXGI_FORMAT_B8G8R8A8_TYPELESS)
    return from_typed_refs(2, 3, DXGI_FORMAT_B8G8R8A8_UNORM);
  return std::find(TypedFormats.begin(), TypedFormats.end(), format) != TypedFormats.end() ? format : DXGI_FORMAT_UNKNOWN;
}
void account_view(const View& view, bool add) noexcept {
  if (!view.resource || view.mip || view.recovered)
    return;
  for (unsigned i = 0; i < TypedFormats.size(); ++i)
    if (view.format == TypedFormats[i]) {
      auto& count = view.resource->typed_rtv_refs[i];
      if (add)
        ++count;
      else if (count)
        --count;
    }
}
// Every observed RTV replacement/erase updates the same lifetime-qualified
// numeric proof. No descriptor or native resource memory is read here.
void replace_view(Registry& r, SIZE_T handle, const View& supplied) {
  const View view = supplied;
  const auto old = r.rtvs.find(handle);
  if (old != r.rtvs.end())
    account_view(old->second, false);
  if (view.resource && (old != r.rtvs.end() || r.rtvs.size() < 65536)) {
    r.remember_rtv(handle);
    r.rtvs[handle] = view;
    r.rtv_index.assign(handle, view);
    account_view(view, true);
  } else if (old != r.rtvs.end()) {
    r.rtvs.erase(old);
    r.rtv_index.erase(handle);
  }
}
void clear_views(Registry& r) noexcept {
  for (const auto& [handle, view] : r.rtvs) {
    (void)handle;
    account_view(view, false);
  }
  r.rtvs.clear();
  r.rtv_index.clear();
}
void refresh_selected(Registry& r) {
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    auto& selected = r.selected_resources[side];
    const auto id = r.routes.targets[side];
    if (!selected || !selected->alive || selected->id != id) {
      selected.reset();
      if (id)
        for (const auto& [native, item] : r.resources) {
          (void)native;
          if (item->alive && item->id == id) {
            selected = item;
            break;
          }
        }
    }
    r.selected_native[side].store(selected ? selected->native : nullptr, std::memory_order_relaxed);
    r.selected_ids[side].store(selected ? selected->id : 0, std::memory_order_relaxed);
  }
  r.selected_mask.store(r.active_mask | r.calibration_mask, std::memory_order_relaxed);
  const std::array<std::uint64_t, MaxDisplaySides> selected{r.selected_ids[0].load(), r.selected_ids[1].load(), r.selected_ids[2].load()};
  if (selected != r.queue_patch_targets || r.queue_patch_camera != r.active_mask || r.queue_patch_calibration != r.calibration_mask ||
      r.queue_patch_waiting != (r.waiting_mask & r.active_mask) || r.queue_patch_door != (r.door_mask & r.active_mask) ||
      r.queue_patch_profile != r.profile) {
    r.queue_patch_targets = selected;
    r.queue_patch_camera = r.active_mask;
    r.queue_patch_calibration = r.calibration_mask;
    r.queue_patch_waiting = r.waiting_mask & r.active_mask;
    r.queue_patch_door = r.door_mask & r.active_mask;
    r.queue_patch_profile = r.profile;
    r.queue_patch_generation.fetch_add(1, std::memory_order_release);
  }
  refresh_planner_fast_state(r);
}
bool maybe_selected(ID3D12Resource* native) noexcept {
  auto& r = registry();
  const auto mask = r.selected_mask.load(std::memory_order_relaxed);
  for (unsigned side = 0; native && side < MaxDisplaySides; ++side)
    if ((mask & (1u << side)) && r.selected_native[side].load(std::memory_order_relaxed) == native)
      return true;
  return false;
}
void selected_metadata(ID3D12Resource* native, std::uint32_t scope, bool base, bool split) noexcept {
  if (!maybe_selected(native))
    return;
  auto& r = registry();
  const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
  if (!lock)
    return;  // Diagnostics only.
  refresh_selected(r);
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    if (((r.active_mask | r.calibration_mask) & (1u << side)) && r.selected_resources[side] && r.selected_resources[side]->alive &&
        r.selected_resources[side]->native == native) {
      ++r.selected_rt_metadata;
      ++r.selected_exit_scopes[scope & 31u];
      ++(base ? r.selected_exit_base : r.selected_exit_nonbase);
      if (split)
        ++r.selected_exit_split;
      return;
    }
}
UINT selected_legacy_targets(void*, ID3D12GraphicsCommandList* native, std::uint64_t id, ID3D12Resource** targets, UINT capacity) noexcept;
bool attach(ID3D12Object* object, const std::shared_ptr<Metadata>& metadata) {
  auto* lifetime = new Lifetime(metadata);
  const auto hr = object->SetPrivateDataInterface(LifetimeId, lifetime);
  lifetime->Release();
  return SUCCEEDED(hr);
}
void halt_admission(Registry& r) noexcept {
  // Atomic stores only: this can run on a render thread. The worker logs it.
  if (r.admission_halted.exchange(true, std::memory_order_acq_rel))
    return;
  r.armed.store(false, std::memory_order_release);
  runtime::manager().set_submission_gate(false);
}
void error(const char* value) noexcept {
  auto& r = registry();
  ++r.failures;
  r.error.store(value, std::memory_order_release);
  const auto now = GetTickCount64();
  auto window = r.failure_window_ms.load(std::memory_order_acquire);
  if (!window || now - window >= 1000) {
    if (r.failure_window_ms.compare_exchange_strong(window, now, std::memory_order_acq_rel))
      r.failure_window_count.store(0, std::memory_order_release);
  }
  const auto count = r.failure_window_count.fetch_add(1, std::memory_order_acq_rel) + 1;
  auto peak = r.failure_rate_peak.load(std::memory_order_relaxed);
  while (count > peak && !r.failure_rate_peak.compare_exchange_weak(peak, count, std::memory_order_relaxed)) {
  }
  if (count >= Registry::FailureStormPerSecond)
    halt_admission(r);
}
template <class F>
void observe_safely(F&& action) noexcept {
  try {
    action();
  } catch (...) {
    auto& r = registry();
    r.ready = false;
    // Selection is read through selected_mask; clearing it disarms the hooks
    // immediately even when the masks themselves cannot be taken right now.
    r.selected_mask.store(0, std::memory_order_release);
    error("native_observation_allocation_failed");
    const RegistryLock lock(r, wait_budget::close_us, ContentionSite::registry_recording);
    if (lock) {
      r.active_mask = r.calibration_mask = 0;
      refresh_planner_fast_state(r);
    }
  }
}
// Aircraft discovery: tracks every panel texture like a display so the panel
// table can name it and snapshots can picture it (unmatched aircraft, set-up
// aircraft, Displays setup, or a pilot pair's placed lower display).
// panel_backfill_hold keeps live_backfill open indefinitely only while there is
// no closed display set (unmatched aircraft or Displays setup open).
std::atomic<bool> panel_discovery_on{};
std::atomic<bool> panel_backfill_hold{};
// Every VCockpit panel texture logged so far is a multi-mip R8G8B8A8_UNORM
// render target; camera and scene buffers use other formats or one mip.
bool panel_texture_desc(const D3D12_RESOURCE_DESC& d) noexcept {
  return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 &&
         (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 && d.MipLevels > 1 && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
         d.Width <= RenderTargetShapes::MaximumEdge && d.Height <= RenderTargetShapes::MaximumEdge;
}
bool discovery_panel(const D3D12_RESOURCE_DESC& d) noexcept {
  return panel_discovery_on.load(std::memory_order_relaxed) && panel_texture_desc(d);
}
bool relevant(const D3D12_RESOURCE_DESC& d) noexcept {
  bool dimensions = profiles::camera_candidate(static_cast<UINT>(d.Width), d.Height);
  for (const auto* profile : profiles::Catalog)
    dimensions |= d.Width == profile->width && d.Height == profile->height;
  if (const auto* discovered = profiles::discovered_profile.load(std::memory_order_acquire))
    for (unsigned side = 0; side < discovered->sides && side < MaxDisplaySides; ++side)
      dimensions |= d.Width == discovered->side_shapes[side][0] && d.Height == discovered->side_shapes[side][1];
  return (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dimensions && d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 &&
          (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) ||
         discovery_panel(d);
}
// A display shape of a catalog profile, or a panel the user set up an
// aircraft on. The set-up aircraft's other panels are tracked by discovery.
bool catalog_display(const D3D12_RESOURCE_DESC& d) noexcept {
  for (const auto* profile : profiles::Catalog)
    if (profiles::matches_display(*profile, static_cast<UINT>(d.Width), d.Height, d.MipLevels, static_cast<UINT>(d.Format)))
      return true;
  const auto* discovered = profiles::discovered_profile.load(std::memory_order_acquire);
  return discovered && profiles::named_display(*discovered, static_cast<UINT>(d.Width), d.Height, d.MipLevels, static_cast<UINT>(d.Format));
}
// Decided once at admission (Resource::display_shape): a discovery texture
// stays a display candidate for its lifetime, so its barrier history has no
// gap if discovery is switched off and on again.
bool display_shaped(const D3D12_RESOURCE_DESC& d) noexcept {
  return catalog_display(d) || discovery_panel(d);
}
bool same_device(ID3D12Device* device) noexcept {
  IUnknown *a{}, *b{};
  auto* expected = registry().device;
  if (!device || !expected)
    return false;
  // The registry retains this exact interface for its entire lifetime. Equal
  // pointers already prove identity; alternate interfaces still use IUnknown.
  if (device == expected)
    return true;
  const bool equal =
      SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&a))) && SUCCEEDED(expected->QueryInterface(IID_PPV_ARGS(&b))) && a && a == b;
  if (a)
    a->Release();
  if (b)
    b->Release();
  return equal;
}
constexpr std::uint64_t LiveBackfillAdmitMs = 3000;
constexpr std::uint64_t LiveBackfillAssociateMs = 10000;
static_assert(LiveBackfillAdmitMs < LiveBackfillAssociateMs);
// Whether `item` is eligible for `side`: the profile's display shape, or any
// cockpit panel texture for a pilot pair's placed lower display (side 2).
bool side_display_item(const Registry& r, unsigned side, const Resource& item) noexcept {
  if (!r.profile || !item.alive || side >= r.profile->sides || side >= MaxDisplaySides)
    return false;
  const UINT width = static_cast<UINT>(item.desc.Width), height = item.desc.Height, mips = item.desc.MipLevels,
             format = static_cast<UINT>(item.desc.Format);
  return profiles::matches_display(*r.profile, width, height, mips, format) ||
         (side == MaxDisplaySides - 1 && profiles::lower_any_panel(*r.profile) &&
          profiles::panel_texture_shape(width, height, mips, format));
}
// A texture of the profile's display shape, or the one routed or named for a
// placed lower display that is another panel (lower_any_panel): only that
// texture, so readiness and backfill still count the profile's displays alone.
bool display_item(const Registry& r, const Resource& item) noexcept {
  if (!r.profile || !item.alive)
    return false;
  const UINT width = static_cast<UINT>(item.desc.Width), height = item.desc.Height, mips = item.desc.MipLevels,
             format = static_cast<UINT>(item.desc.Format);
  return profiles::matches_display(*r.profile, width, height, mips, format) ||
         (profiles::lower_any_panel(*r.profile) && item.id &&
          (item.id == r.routes.targets[MaxDisplaySides - 1] || item.id == r.named_targets[MaxDisplaySides - 1]) &&
          profiles::panel_texture_shape(width, height, mips, format));
}
unsigned live_display_resources(const Registry& r) noexcept {
  unsigned n = 0;
  for (const auto& [_, item] : r.resources) {
    (void)_;
    if (item && display_item(r, *item))
      ++n;
  }
  return n;
}
bool display_set_ready(const Registry& r, unsigned need, DXGI_FORMAT format, UINT mips) noexcept {
  if (!r.profile)
    return false;
  unsigned n = 0;
  for (const auto& [native, item] : r.resources) {
    (void)native;
    if (!item || !item->alive ||
        !profiles::matches_display(*r.profile, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                                   static_cast<UINT>(item->desc.Format)))
      continue;
    if (item->desc.MipLevels == mips && item->desc.Format == format && ++n == need)
      return true;
  }
  return false;
}
// Every side's named texture is tracked as a live display of the profile.
bool named_set_ready(const Registry& r) noexcept {
  if (!r.profile)
    return false;
  for (unsigned side = 0; side < r.profile->sides && side < MaxDisplaySides; ++side) {
    const auto id = r.named_targets[side];
    bool live = false;
    for (const auto& [native, item] : r.resources) {
      (void)native;
      if (id && item->id == id) {
        live = side_display_item(r, side, *item);
        break;
      }
    }
    if (!live)
      return false;
  }
  return true;
}
// The aircraft's own display set. A generic pair, or another mip/format that
// still matches the profile size, must not end discovery.
bool backfill_resources_ready(const Registry& r) noexcept {
  // Discovery without a closed display set (unmatched aircraft or Displays
  // setup open) keeps backfill open so panel textures first drawn later join.
  if (!r.profile || panel_backfill_hold.load(std::memory_order_relaxed))
    return false;
  if (r.profile->id == profiles::A359.id || r.profile->id == profiles::A35K.id)
    return display_set_ready(r, 6, DXGI_FORMAT_R8G8B8A8_UNORM, 5) || named_set_ready(r);
  if (r.profile->id == profiles::IniA380.id)
    return display_set_ready(r, 8, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1);
  if (r.profile->id == profiles::A380.id)
    return display_set_ready(r, 2, static_cast<DXGI_FORMAT>(r.profile->formats[0]), r.profile->mips);
  if (r.profile->display_layout == profiles::DisplayLayout::shared_texture)
    return live_display_resources(r) >= 1;
  if (r.profile->display_layout == profiles::DisplayLayout::fitted)
    return named_set_ready(r);
  return false;
}
unsigned live_display_rtvs(const Registry& r) noexcept {
  unsigned n = 0;
  for (const auto& [native, item] : r.resources) {
    (void)native;
    if (!item || !display_item(r, *item))
      continue;
    for (const auto& [handle, view] : r.rtvs) {
      (void)handle;
      if (view.resource == item && !view.mip) {
        ++n;
        break;
      }
    }
  }
  return n;
}
void maybe_stop_live_backfill(Registry& r) noexcept {
  if (!r.live_backfill.load(std::memory_order_relaxed) || r.backfill_full_window)
    return;
  // Same set as the timed scan. A generic pair of A350 auxiliaries is not ready.
  if (backfill_resources_ready(r) && live_display_rtvs(r) == live_display_resources(r))
    r.live_backfill.store(false, std::memory_order_relaxed);
}
void remember_backfill_display(Registry& r, ID3D12Resource* native) noexcept {
  for (auto& slot : r.backfill_displays) {
    ID3D12Resource* expected = nullptr;
    if (slot.compare_exchange_strong(expected, native, std::memory_order_relaxed) || expected == native)
      return;
  }
}
bool is_backfill_display(const Registry& r, ID3D12Resource* native) noexcept {
  for (const auto& slot : r.backfill_displays)
    if (slot.load(std::memory_order_relaxed) == native)
      return true;
  return false;
}
void rearm_live_backfill(Registry& r) noexcept {
  r.live_backfill.store(false, std::memory_order_relaxed);
  r.live_bind.clear_all();
  for (auto& slot : r.backfill_displays)
    slot.store(nullptr, std::memory_order_relaxed);
  for (auto& slot : r.seen_resources.slots)
    slot.store(nullptr, std::memory_order_relaxed);
  for (const auto& [native, item] : r.resources)
    if (item && item->alive) {
      r.seen_resources.remember(native);
      if (display_item(r, *item))
        remember_backfill_display(r, native);
    }
  r.backfill_started_ms = r.backfill_inventory_ms = 0;
  // Existing typed aliases do not establish that the application's older
  // opaque handles have returned. Give every reconnect its bounded full scan.
  r.backfill_full_window = true;
  r.live_backfill.store(true, std::memory_order_relaxed);
  maybe_stop_live_backfill(r);
}
bool committed_readable(const void* p) noexcept {
  MEMORY_BASIC_INFORMATION memory{};
  if (!p || VirtualQuery(p, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT ||
      (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
    return false;
  const DWORD access = memory.Protect & 255;
  return access == PAGE_READONLY || access == PAGE_READWRITE || access == PAGE_WRITECOPY || access == PAGE_EXECUTE_READ ||
         access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
}
bool plausible_resource(ID3D12Resource* native) noexcept {
  if (!committed_readable(native))
    return false;
  void** table{};
  std::memcpy(&table, static_cast<const void*>(native), sizeof(table));
  if (!committed_readable(table))
    return false;
  void* query{};
  std::memcpy(&query, static_cast<const void*>(table), sizeof(query));
  return image_region(query, true);
}
bool observe_resource(ID3D12Device* device, IUnknown* object, source_state::Model initial, bool created = false, bool* settled = nullptr);
bool admit_live_resource(ID3D12Resource* native, source_state::Model initial) {
  const OwnedWork guard;
  auto& r = registry();
  if (!same_native_device(native, r.device))
    return false;
  // A relevant texture the registry could not hold stays unremembered, so its
  // next use retries the registration as it did before the seen set grew.
  bool settled = true;
  return observe_resource(r.device, native, initial, false, &settled) && settled;
}
bool can_classify_live_resource(ID3D12Resource* native) noexcept {
  auto& r = registry();
  // Remembering a pointer before GetDesc succeeds hides it from every profile.
  // Cockpit textures are often named in a barrier before that description is valid.
  return native && r.ready && plausible_resource(native) && same_native_device(native, r.device);
}
void remember_live_resource(Registry& r, ID3D12Resource* native) noexcept {
  if (!r.seen_resources.remember(native))
    r.backfill_unremembered.fetch_add(1, std::memory_order_relaxed);
}
// True when classifying native would change nothing: it was classified in
// this window (or seeded), or it is a live registry entry, which
// observe_resource finds alive and only confirms. That is also why rearm seeds
// every live entry. The index lookup reads no object memory and takes no
// registry lock; a miss or an expired shard wait falls back to classifying.
bool known_live_resource(Registry& r, ID3D12Resource* native) noexcept {
  if (r.seen_resources.contains(native))
    return true;
  if (!r.ready || !r.resource_index.find(native))
    return false;
  remember_live_resource(r, native);
  return true;
}
void consider_live_resource(ID3D12GraphicsCommandList* list, ID3D12Resource* native, source_state::Model initial) {
  auto& r = registry();
  if (!native)
    return;
  if (!known_live_resource(r, native)) {
    r.backfill_classifications.fetch_add(1, std::memory_order_relaxed);
    if (!can_classify_live_resource(native)) {
      r.backfill_unclassified.fetch_add(1, std::memory_order_relaxed);
      if (initial == source_state::Model::unknown)
        r.live_bind.clear(list);
      return;
    }
    bool classified = false;
    observe_safely([&] { classified = admit_live_resource(native, initial); });
    if (!classified) {
      r.backfill_unclassified.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    remember_live_resource(r, native);
  }
  if (initial == source_state::Model::unknown) {
    r.live_bind.clear(list);
    return;
  }
  // backfill_displays is atomic. A resource outside it makes the bind
  // ambiguous whatever the registry holds, so only displays take the lock.
  if (!is_backfill_display(r, native)) {
    r.live_bind.note(list, nullptr);
    return;
  }
  const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
  if (!lock) {
    r.live_bind.clear(list);  // An unverified bind hint must not survive.
    return;
  }
  const auto found = r.resources.find(native);
  if (is_backfill_display(r, native) && found != r.resources.end() && display_item(r, *found->second))
    r.live_bind.note(list, native, found->second->id);
  else
    r.live_bind.note(list, nullptr);  // An unrecognized RT entry makes this bind ambiguous.
}
void consider_live_copy(ID3D12Resource* native) {
  auto& r = registry();
  if (!native || known_live_resource(r, native))
    return;
  r.backfill_classifications.fetch_add(1, std::memory_order_relaxed);
  bool classified = false;
  if (can_classify_live_resource(native))
    observe_safely([&] { classified = admit_live_resource(native, source_state::Model::unknown); });
  if (classified)
    remember_live_resource(r, native);
  else
    r.backfill_unclassified.fetch_add(1, std::memory_order_relaxed);
}
bool bind_live_rtv(Registry& r, List& l, SIZE_T handle) {
  std::uint64_t generation{};
  auto* native = r.live_bind.take(l.native, &generation);
  if (!native)
    return false;
  const auto found = r.resources.find(native);
  if (found == r.resources.end() || found->second->id != generation || !display_item(r, *found->second))
    return false;
  View view{found->second, DXGI_FORMAT_UNKNOWN, 0, handle, true};
  replace_view(r, handle, view);
  l.targets[0] = view;
  l.targets[0].rtv = handle;
  l.targets_dirty = true;
  l.has_tracked_target = view.resource != nullptr;
  maybe_stop_live_backfill(r);
  return r.routes.matches(found->second->id, r.active_mask | r.calibration_mask);
}
RenderTargetShapes& render_target_shapes() noexcept {
  static RenderTargetShapes shapes;
  return shapes;
}
RenderTargetSequence& render_target_sequence() noexcept {
  static RenderTargetSequence sequence;
  return sequence;
}
void record_creation(const D3D12_RESOURCE_DESC& desc, std::uint64_t id, ID3D12Resource* native) noexcept {
  const auto now = GetTickCount64();
  const auto address = reinterpret_cast<std::uint64_t>(native);
  render_target_sequence().record(static_cast<std::uint32_t>(desc.Width), desc.Height, desc.MipLevels,
                                  static_cast<std::uint32_t>(desc.Format), id, now, address);
}
bool observe_resource(ID3D12Device* device, IUnknown* object, source_state::Model initial, bool created, bool* settled) {
  auto& r = registry();
  if (!r.ready || !object || !same_device(device))
    return false;
  ID3D12Resource* native{};
  if (FAILED(object->QueryInterface(IID_PPV_ARGS(&native))))
    return false;
  const auto desc = native->GetDesc();
  // Display identity research: where the simulator creates display-shaped
  // textures. Rare (cockpit load), so the stack walk costs nothing in flight.
  DisplayCreationRecord creation{};
  if (created)
    for (const auto* profile : profiles::Catalog)
      if (profiles::matches_display(*profile, static_cast<UINT>(desc.Width), desc.Height, desc.MipLevels, static_cast<UINT>(desc.Format))) {
        creation.frames = static_cast<unsigned>(RtlCaptureStackBackTrace(1, static_cast<DWORD>(creation.stack.size()),
                                                                         reinterpret_cast<void**>(creation.stack.data()), nullptr));
        break;
      }
  // Creation only: RTV and barrier backfill see the same resource again.
  if (created && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1 &&
      (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 && desc.Width <= RenderTargetShapes::MaximumEdge)
    render_target_shapes().record(static_cast<std::uint32_t>(desc.Width), desc.Height, desc.MipLevels,
                                  static_cast<std::uint32_t>(desc.Format), GetTickCount64());
  const bool sequenced = created && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
                         desc.SampleDesc.Count == 1 && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
                         desc.Width <= RenderTargetShapes::MaximumEdge;
  std::uint64_t sequenced_id = 0;
  if (relevant(desc)) {
    std::shared_ptr<Resource> item;
    {
      // Creation hooks run on loader or render threads. A miss here is picked
      // up by the later RTV creation or barrier that first uses the resource.
      const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
      if (!lock) {
        if (sequenced)  // Keep the creation order complete; the ID is unknown here.
          record_creation(desc, 0, native);
        // The window's seen set may still hold an earlier object at this
        // address; it must not hide this one from its first barrier or copy.
        if (created)
          r.seen_resources.forget(native);
        native->Release();
        return false;
      }
      auto found = r.resources.find(native);
      if (found != r.resources.end() && found->second->alive) {
        native->Release();
        return true;
      }
      if (r.resources.size() < 16384 && r.next_id != UINT64_MAX) {
        item = std::make_shared<Resource>();
        item->native = native;
        item->key = r.key;
        item->desc = desc;
        item->id = ++r.next_id;
        item->display_shape = display_shaped(desc);
        r.resources[native] = item;
        r.resource_index.assign(native, item);
        sequenced_id = item->id;
        if (creation.frames) {
          creation.id = item->id;
          creation.width = static_cast<unsigned>(desc.Width);
          creation.height = desc.Height;
          creation.mips = desc.MipLevels;
          creation.format = static_cast<unsigned>(desc.Format);
          creation.tick = GetTickCount64();
          creation.serial = ++r.display_creation_count;
          r.display_creations[(creation.serial - 1) % r.display_creations.size()] = creation;
        }
        if (item->display_shape) {
          // Live binding associates profile displays' RTVs; a discovery
          // texture is never stamped, so its RT entries skip the lock.
          if (catalog_display(desc))
            remember_backfill_display(r, native);
          r.remember_display(native);
        }
        maybe_stop_live_backfill(r);
      } else {
        if (settled)
          *settled = false;
      }
    }
    if (item && scene_handoff().register_resource(r.key, reinterpret_cast<std::uint64_t>(native), item->id)) {
      if (!runtime::manager().register_source_candidate(r.key, native, item->id, desc, initial) &&
          SceneCaptureManager::last_call_contended()) {
        // Identity only, no lease: the worker registers it from discover_pfds
        // after re-checking that this exact registry incarnation is still alive.
        r.deferred_lifecycle.fetch_add(1, std::memory_order_relaxed);
        r.deferred_sources.push({native, item->id, initial});
      }
      if (!attach(native, item)) {
        error("resource_lifetime_notification_failed");
      }
    } else if (item) {
      item->retire();
      error("resource_registry_full");
      if (settled)
        *settled = false;
    }
  }
  if (sequenced)
    record_creation(desc, sequenced_id, native);
  native->Release();
  return true;
}
// Recording-thread lookup. Null on contention as well as on an unknown
// resource; every caller treats null as "no proof" and skips.
std::shared_ptr<Resource> resource(ID3D12Resource* p) {
  auto& r = registry();
  if (auto item = r.resource_index.find(p))
    return item;
  const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
  if (!lock)
    return nullptr;
  const auto it = r.resources.find(p);
  return it != r.resources.end() && it->second->alive ? it->second : nullptr;
}
#ifdef TAXI_METADATA_BATCH_VALIDATION
thread_local std::uint64_t metadata_lookup_calls{};
thread_local std::uint64_t registry_lookup_calls{};
thread_local bool bypass_known_list_cache{};
#endif
// A bounded weak cache avoids keeping metadata, descriptor heaps or resources
// alive after registry cleanup. The retained object identity and recording
// must still match; retirement and address reuse never borrow another list's
// proof. Recording calls on one D3D12 list remain caller-serialized as before.
struct KnownListCache {
  struct Entry {
    ID3D12GraphicsCommandList* native{};
    std::uint64_t id{}, recording{};
    std::weak_ptr<List> item;
    List* raw{};
  };
  std::array<Entry, 8> entries{};
  unsigned next{};
  // The entry find_raw last returned or remember/refresh last wrote. A thread
  // records runs of commands on one list, so find_raw starts its scan here.
  unsigned last{};
  std::shared_ptr<List> find(ID3D12GraphicsCommandList* native) noexcept {
    for (auto& entry : entries)
      if (entry.native == native) {
        auto item = entry.item.lock();
        if (item && item->alive.load(std::memory_order_acquire) && item->native == native && item->id == entry.id &&
            item->recording.load(std::memory_order_acquire) == entry.recording)
          return item;
        entry = {};
      }
    return {};
  }
  // The hooked list itself only, used within that hook call: the application
  // holds the native list while it calls it, so its live registration (the
  // registry erases only retired lists, and a list retires only when its native
  // object is destroyed) keeps this object alive. A raw pointer with an
  // unexpired weak reference avoids the two locked reference-count operations
  // of a shared_ptr copy per hooked command (2026-10-04 CPU trace: find_list
  // ~40 ms/s across the simulator's threads with the cameras on).
  // Every entry is still visited and checked; only the order starts at last.
  List* find_raw(ID3D12GraphicsCommandList* native) noexcept {
    for (unsigned n = 0, i = last; n < entries.size(); ++n, i = (i + 1) % entries.size())
      if (auto& entry = entries[i]; entry.native == native) {
        auto* item = entry.raw;
        if (item && !entry.item.expired() && item->alive.load(std::memory_order_acquire) && item->native == native &&
            item->id == entry.id && item->recording.load(std::memory_order_acquire) == entry.recording) {
          last = i;
          return item;
        }
        forget(entry);
      }
    return nullptr;
  }
  // Out of line: releasing the weak reference would otherwise be inlined into
  // every state hook with find_raw (see find_hooked_list).
  [[gnu::noinline, gnu::cold]] static void forget(Entry& entry) noexcept { entry = {}; }
  void remember(const std::shared_ptr<List>& item) noexcept {
    if (item) {
      last = next % entries.size();
      entries[next++ % entries.size()] = {item->native, item->id, item->recording.load(std::memory_order_acquire), item, item.get()};
    }
  }
  // A native Reset on this thread holds the live registration and has just
  // published its new recording. Record that recording in place so the hooks
  // that follow on this thread do not take the registry lock to relearn it.
  void refresh(const std::shared_ptr<List>& item) noexcept {
    for (unsigned i = 0; i < entries.size(); ++i)
      if (auto& entry = entries[i]; entry.native == item->native) {
        // An unexpired weak reference at this address is this same live List,
        // so it is kept: reassigning it costs two locked reference-count
        // operations on every Reset.
        if (entry.raw == item.get() && !entry.item.expired()) {
          entry.id = item->id;
          entry.recording = item->recording.load(std::memory_order_acquire);
        } else
          entry = {item->native, item->id, item->recording.load(std::memory_order_acquire), item, item.get()};
        last = i;
        return;
      }
    remember(item);
  }
  bool refresh_raw(List* item) noexcept {
    if (!item)
      return false;
    for (unsigned n = 0, i = last; n < entries.size(); ++n, i = (i + 1) % entries.size())
      if (auto& entry = entries[i]; entry.native == item->native && entry.raw == item && !entry.item.expired()) {
        entry.id = item->id;
        entry.recording = item->recording.load(std::memory_order_acquire);
        last = i;
        return true;
      }
    return false;
  }
};
thread_local KnownListCache known_lists;
// Lists whose lookup expired on this recording thread. Whatever the hook would
// have tracked for that call is missing, so the next successful lookup of the
// same list here invalidates its recording once. Recording is caller-serialized
// per list, so the thread that missed is the thread that records it.
struct ContendedLists {
  std::array<ID3D12GraphicsCommandList*, 8> lists{};
  unsigned next{};
  // Non-null entries. Every successful lookup calls take, and the set is
  // almost always empty, so take returns at once while this is zero.
  unsigned count{};
  void remember(ID3D12GraphicsCommandList* native) noexcept {
    for (auto* entry : lists)
      if (entry == native)
        return;
    auto& entry = lists[next++ % lists.size()];
    count = count - (entry != nullptr) + (native != nullptr);
    entry = native;
  }
  // Callers pass the non-null list they just resolved, which cannot match
  // while count is zero.
  bool take(ID3D12GraphicsCommandList* native) noexcept {
    if (!count)
      return false;
    for (auto& entry : lists)
      if (entry == native) {
        count -= entry != nullptr;
        entry = nullptr;
        return true;
      }
    return false;
  }
};
thread_local ContendedLists contended_lists;
// True after a find_list whose registry lookup expired: the null result says
// nothing about whether the list is known. Admission must not act on it. It
// is read only after a null lookup, which always ends in a find_list that set
// it; a cached hit leaves it as it was.
thread_local bool lookup_contended = false;
void invalidate_contended_recording(List& list) noexcept {
  registry().contended_invalidations.fetch_add(1, std::memory_order_relaxed);
  list.graphics.invalidate("registry_contended");
  list.copy_proof.invalidate();
  list.submission_proof.invalidate(PfdSubmissionProof::Refusal::contended);
  list.pfd_dirty = false;
  clear_pending_pfds(list);
  list.raw_om_known = false;
  clear_targets(list);
  list.depth_known = false;
  boundary::invalidate_recording(list.native, list.id);
}
std::shared_ptr<List> find_list(ID3D12GraphicsCommandList* p) {
#ifdef TAXI_METADATA_BATCH_VALIDATION
  ++metadata_lookup_calls;
#endif
  auto& r = registry();
  lookup_contended = false;
  const bool diagnostics = r.diagnostics_enabled.load(std::memory_order_relaxed);
  if (diagnostics)
    r.list_lookup_calls.fetch_add(1, std::memory_order_relaxed);
  std::shared_ptr<List> item;
#ifdef TAXI_METADATA_BATCH_VALIDATION
  if (!bypass_known_list_cache)
#endif
    if ((item = known_lists.find(p))) {
      if (diagnostics)
        r.list_cache_hits.fetch_add(1, std::memory_order_relaxed);
    }
  // The mirror serves every registered list without the registry lock.
  if (!item && (item = r.list_index.find(p))) {
#ifdef TAXI_METADATA_BATCH_VALIDATION
    if (!bypass_known_list_cache)
#endif
      known_lists.remember(item);
  }
  if (!item) {
#ifdef TAXI_METADATA_BATCH_VALIDATION
    ++registry_lookup_calls;
#endif
    if (diagnostics)
      r.list_registry_lookups.fetch_add(1, std::memory_order_relaxed);
    r.list_misses.fetch_add(1, std::memory_order_relaxed);
    const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
    if (!lock) {
      contended_lists.remember(p);
      lookup_contended = true;
      return nullptr;
    }
    const auto it = r.lists.find(p);
    item = it != r.lists.end() && it->second->alive ? it->second : nullptr;
#ifdef TAXI_METADATA_BATCH_VALIDATION
    if (!bypass_known_list_cache)
#endif
      known_lists.remember(item);
  }
  if (item && contended_lists.take(p))
    invalidate_contended_recording(*item);
  return item;
}
[[gnu::noinline]] List* find_list_raw_miss(ID3D12GraphicsCommandList* p) {
  return find_list(p).get();
}
// The hooked list's registration for use inside that hook call only (see
// KnownListCache::find_raw). Misses take find_list's lookup and are cached.
// The state hooks inline this: with the cameras on, every setter on every
// observed list looks its list up (about 2 million calls a second in the
// simulator), and the out-of-line call and its register saves cost more than
// the checks. Other hooks use find_list_raw.
[[gnu::always_inline]] inline List* find_hooked_list(ID3D12GraphicsCommandList* p) {
#ifdef TAXI_METADATA_BATCH_VALIDATION
  if (bypass_known_list_cache)
    return find_list(p).get();
#endif
  if (auto* item = known_lists.find_raw(p)) {
    if (registry().diagnostics_enabled.load(std::memory_order_relaxed)) {
      registry().list_lookup_calls.fetch_add(1, std::memory_order_relaxed);
      registry().list_cache_hits.fetch_add(1, std::memory_order_relaxed);
    }
    if (contended_lists.take(p))
      invalidate_contended_recording(*item);
    return item;
  }
  return find_list_raw_miss(p);
}
List* find_list_raw(ID3D12GraphicsCommandList* p) {
  return find_hooked_list(p);
}
thread_local MetadataBatchCache<List, ID3D12GraphicsCommandList*> metadata_batches;
// The boundary opens a scope only inside a barrier hook on this native list
// (MetadataScope) and ends it before that call returns. The application holds
// the list for that call, so the List from find_list_raw stays alive (see
// KnownListCache::find_raw) until metadata_end clears the slot.
void metadata_begin(void*, ID3D12GraphicsCommandList* native, std::uint64_t id) noexcept {
  const OwnedWork guard;
  List* item = nullptr;
  if (observation_enabled())
    observe_safely([&] { item = find_list_raw(native); });
  metadata_batches.begin(native, id, item);
}
void metadata_end(void*, ID3D12GraphicsCommandList*, std::uint64_t) noexcept {
  const OwnedWork guard;
  metadata_batches.end();
}
List* metadata_list(ID3D12GraphicsCommandList* native, std::uint64_t id) {
  if (auto* item = metadata_batches.current(native, id))
    return item;
  // No scope, overflow, retirement, or Reset uses the original fresh lookup.
  // Callers run inside a barrier hook on native, so the raw List stays alive
  // for that call as in metadata_begin.
  auto* item = find_list_raw(native);
  return item && item->id == id ? item : nullptr;
}
void flush_pfd(List&, std::uint64_t, bool = true) noexcept;
void copy_pending_pfd(ID3D12GraphicsCommandList*, std::uint64_t, ID3D12Resource*, ID3D12GraphicsCommandList7* = nullptr) noexcept;
// Camera tone: the main view's eye-adaptation exposure and tone-curve table
// (1.8.16.0, PIX 2026-10-02). ph_lumadaptation writes the exposure into a
// 1 x 1 R32G32_FLOAT render target; the simulator moves it out of
// RENDER_TARGET every frame. Its tone-curve table is a 64^3 R10G10B10A2 UAV
// texture regenerated every frame and moved out of UNORDERED_ACCESS. Each is
// the only texture of its description in the captures. At those exits the
// bridge copies them, in the simulator's own recording and with the state
// restored exactly, into one process-lifetime readback buffer the control
// loop reads. Each exit re-reads the live resource's description, so another
// texture at a reused address is never copied.
//
// The copies run in the simulator's own submissions, so no bridge fence can
// follow them. Each table copy alternates between two slots and is followed,
// in the same recording, by a WriteBufferImmediate MARKER_OUT of its sequence
// number into that slot's marker: the GPU writes it only after the copy has
// completed. The reader takes the slot with the newest written marker, which
// a later copy cannot be writing (that copy goes to the other slot, and the
// one after it is recorded at least TableIntervalMs later). The exposure is
// one aligned 32-bit float the reader only accepts when finite and positive:
// a read before the first copy completes sees the zeroed buffer and is
// refused; afterwards it sees the previous or the newest exposure.
namespace tone {
constexpr UINT64 MarkerOffset = 256;
constexpr UINT64 TableOffset = 512;
constexpr UINT TableTexels = 64;
constexpr UINT RowPitch = 256;
constexpr UINT64 TableBytes = UINT64{RowPitch} * TableTexels * TableTexels;
constexpr ULONGLONG TableIntervalMs = 500;
struct Source {
  std::atomic<bool> enabled{false};
  std::atomic<ID3D12Resource*> readback{};
  std::atomic<bool> failed{false};
  std::mutex creation;
  std::atomic<ID3D12Resource*> exposure_source{}, table_source{};
  std::atomic<std::uint64_t> exposure_copies{}, table_copies{}, source_changes{};
  std::atomic<ULONGLONG> table_ms{};
  // Sequence of the last recorded table copy; slot = sequence & 1.
  std::atomic<std::uint32_t> table_sequence{};
  // Command list types whose WriteBufferImmediate the device supports (OPTIONS3).
  std::atomic<std::uint32_t> marker_lists{};
};
Source& source() noexcept {
  static Source value;
  return value;
}
D3D12_RESOURCE_DESC description(ID3D12Resource* resource) noexcept {
  D3D12_RESOURCE_DESC desc{};
#if defined(__MINGW32__)
  resource->GetDesc(&desc);
#else
  desc = resource->GetDesc();
#endif
  return desc;
}
bool exposure_shape(const D3D12_RESOURCE_DESC& d) noexcept {
  return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == 1 && d.Height == 1 && d.DepthOrArraySize == 1 &&
         d.MipLevels == 1 && d.Format == DXGI_FORMAT_R32G32_FLOAT && d.SampleDesc.Count == 1 &&
         (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
}
bool table_shape(const D3D12_RESOURCE_DESC& d) noexcept {
  return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.Width == TableTexels && d.Height == TableTexels &&
         d.DepthOrArraySize == TableTexels && d.MipLevels == 1 && d.Format == DXGI_FORMAT_R10G10B10A2_UNORM && d.SampleDesc.Count == 1 &&
         (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
}
// Called inside the owned-work guard. Creation never blocks a recording thread.
ID3D12Resource* readback() noexcept {
  auto& s = source();
  if (auto* existing = s.readback.load(std::memory_order_acquire))
    return existing;
  if (s.failed.load(std::memory_order_relaxed))
    return nullptr;
  const std::unique_lock lock(s.creation, std::try_to_lock);
  if (!lock.owns_lock())
    return nullptr;
  if (auto* existing = s.readback.load(std::memory_order_acquire))
    return existing;
  auto* device = registry().device;
  if (!device)
    return nullptr;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC buffer{};
  buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer.Width = TableOffset + 2 * TableBytes;
  buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
  buffer.SampleDesc.Count = 1;
  buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* created = nullptr;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&created)))) {
    s.failed.store(true, std::memory_order_relaxed);
    return nullptr;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
  if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))))
    s.marker_lists.store(static_cast<std::uint32_t>(options.WriteBufferImmediateSupportFlags), std::memory_order_relaxed);
  // Retained for the process: recorded copies may still be executing.
  s.readback.store(created, std::memory_order_release);
  return created;
}
void copy(ID3D12GraphicsCommandList* list,
          ID3D12Resource* resource,
          D3D12_RESOURCE_STATES state,
          ID3D12Resource* destination,
          UINT64 offset,
          const D3D12_SUBRESOURCE_FOOTPRINT& footprint) noexcept {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {resource, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
  list->ResourceBarrier(1, &barrier);
  D3D12_TEXTURE_COPY_LOCATION target{}, origin{};
  target.pResource = destination;
  target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  target.PlacedFootprint = {offset, footprint};
  origin.pResource = resource;
  origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  list->CopyTextureRegion(&target, 0, 0, 0, &origin, nullptr);
  barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
  barrier.Transition.StateAfter = state;
  list->ResourceBarrier(1, &barrier);
}
void note_source(std::atomic<ID3D12Resource*>& slot, ID3D12Resource* resource) noexcept {
  if (slot.exchange(resource, std::memory_order_relaxed) != resource)
    source().source_changes.fetch_add(1, std::memory_order_relaxed);
}
// Before the simulator's own RENDER_TARGET exit (boundary before_legacy rules).
void exposure_exit(ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_TRANSITION_BARRIER& b) noexcept {
  auto& s = source();
  if (!s.enabled.load(std::memory_order_relaxed) || !exposure_shape(description(b.pResource)))
    return;
  auto* destination = readback();
  if (!destination)
    return;
  note_source(s.exposure_source, b.pResource);
  copy(list, b.pResource, D3D12_RESOURCE_STATE_RENDER_TARGET, destination, 0, {DXGI_FORMAT_R32G32_FLOAT, 1, 1, 1, RowPitch});
  s.exposure_copies.fetch_add(1, std::memory_order_relaxed);
}
// Before the simulator's own UNORDERED_ACCESS exit, at most twice a second.
void table_exit(ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_TRANSITION_BARRIER& b) noexcept {
  auto& s = source();
  const auto now = GetTickCount64();
  if (!s.enabled.load(std::memory_order_relaxed) || now - s.table_ms.load(std::memory_order_relaxed) < TableIntervalMs ||
      !table_shape(description(b.pResource)))
    return;
  auto* destination = readback();
  if (!destination)
    return;
  // The completion marker needs WriteBufferImmediate; without it no copy is
  // recorded, because nothing could prove it complete.
  const auto type = list->GetType();
  if (type > D3D12_COMMAND_LIST_TYPE_COPY || !(s.marker_lists.load(std::memory_order_relaxed) & (1u << type)))
    return;
  ID3D12GraphicsCommandList2* marked = nullptr;
  if (FAILED(list->QueryInterface(IID_PPV_ARGS(&marked))) || !marked)
    return;
  s.table_ms.store(now, std::memory_order_relaxed);
  note_source(s.table_source, b.pResource);
  auto sequence = s.table_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!sequence)  // Zero means "no completed copy"; skip it on wrap.
    sequence = s.table_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
  const UINT slot = sequence & 1u;
  copy(list, b.pResource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, destination, TableOffset + slot * TableBytes,
       {DXGI_FORMAT_R10G10B10A2_UNORM, TableTexels, TableTexels, TableTexels, RowPitch});
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker{destination->GetGPUVirtualAddress() + MarkerOffset + 4 * slot, sequence};
  const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
  marked->WriteBufferImmediate(1, &marker, &mode);
  marked->Release();
  s.table_copies.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace tone
// Camera fog: the simulator's froxel fog volumes (3D R10G10B10A2, 64 slices,
// one eighth of the view's width and height). The density pass blends each
// frame with a history volume. A view has three: the integrated volume that
// the lights and the scene read, and a history pair.
//
// History reset (2026-10-02, live readout): a new view's history starts at
// transmittance 0 and the blend (3-12% per frame) climbs out of it slowly, so
// camera views show dense fog that dims distant lights by orders of magnitude.
// The main view sits at exactly 1 in clear air, which the blend keeps. Each
// camera volume (size: a camera output's size / 8) is therefore written once
// with the main view's clear-air texel at its first guarded exit
// (before_legacy_uav); the simulator's own blending then follows the real fog
// from there. Volumes of any other size, such as the main view's, are never
// written or read.
namespace fog {
struct Volume {
  std::atomic<ID3D12Resource*> resource{nullptr};
  std::atomic<bool> reset{false};  // history reset already applied to this volume
};
struct State {
  std::array<Volume, 48> volumes;  // camera volumes seen at a guarded exit
  // Camera output sizes in fog cells ((width/8) << 16 | height/8, rounded up).
  std::array<std::atomic<std::uint32_t>, 4> cameras{};
  std::atomic<unsigned> next_camera{0}, evict{0};
  std::atomic<std::uint64_t> resets{0};
  std::atomic<ID3D12Resource*> clear_source{nullptr};
  std::atomic<bool> clear_failed{false};
  std::mutex creation;
};
// R 1023 (transmittance 1), G 0, B 580 and A 3: the main view's volume at night.
constexpr std::uint32_t ClearTexel = 1023u | (580u << 20) | (3u << 30);
constexpr UINT64 ClearBytes = 16ull << 20;
State& state() noexcept {
  static State value;
  return value;
}
bool volume_shape(const D3D12_RESOURCE_DESC& d) noexcept {
  return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize == 64 && d.MipLevels == 1 &&
         d.Format == DXGI_FORMAT_R10G10B10A2_UNORM && !(d.Width == 64 && d.Height == 64);
}
Volume* slot(ID3D12Resource* resource) noexcept {
  for (auto& v : state().volumes) {
    ID3D12Resource* seen = v.resource.load(std::memory_order_acquire);
    if (!seen && v.resource.compare_exchange_strong(seen, resource, std::memory_order_acq_rel))
      return &v;
    if (seen == resource)
      return &v;
  }
  // Full: recycle slots in turn (views are recreated by resizes and CAM
  // toggles). A recycled live volume may be reset once more.
  auto& v = state().volumes[state().evict.fetch_add(1, std::memory_order_relaxed) % state().volumes.size()];
  v.reset.store(false, std::memory_order_relaxed);
  v.resource.store(resource, std::memory_order_release);
  return &v;
}
// From every observed resource creation: a resource created at the address of
// a tracked volume is a new one (a recreated view), so its history is reset
// again at its first guarded exit.
void created(IUnknown* object) noexcept {
  ID3D12Resource* resource = nullptr;
  if (FAILED(object->QueryInterface(IID_PPV_ARGS(&resource))))
    return;
  resource->Release();
  for (auto& v : state().volumes)
    if (v.resource.load(std::memory_order_acquire) == resource) {
      v.reset.store(false, std::memory_order_relaxed);
      return;
    }
}
std::uint32_t cells(std::uint64_t width, std::uint32_t height) noexcept {
  return static_cast<std::uint32_t>(((width + 7) / 8) << 16) | ((height + 7) / 8);
}
void note_camera_output(std::uint64_t width, std::uint32_t height) noexcept {
  auto& s = state();
  const auto value = cells(width, height);
  for (auto& c : s.cameras)
    if (c.load(std::memory_order_relaxed) == value)
      return;
  s.cameras[s.next_camera.fetch_add(1, std::memory_order_relaxed) % s.cameras.size()].store(value, std::memory_order_relaxed);
}
bool camera_volume(const D3D12_RESOURCE_DESC& d) noexcept {
  const auto value = static_cast<std::uint32_t>(d.Width << 16) | d.Height;
  for (auto& c : state().cameras)
    if (c.load(std::memory_order_relaxed) == value)
      return true;
  return false;
}
// One upload buffer of clear texels, kept for the process (copies may still
// be executing). Creation never blocks a recording thread.
ID3D12Resource* clear_source() noexcept {
  auto& s = state();
  if (auto* existing = s.clear_source.load(std::memory_order_acquire))
    return existing;
  if (s.clear_failed.load(std::memory_order_relaxed))
    return nullptr;
  const std::unique_lock lock(s.creation, std::try_to_lock);
  if (!lock.owns_lock())
    return nullptr;
  if (auto* existing = s.clear_source.load(std::memory_order_acquire))
    return existing;
  auto* device = registry().device;
  if (!device)
    return nullptr;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC buffer{};
  buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer.Width = ClearBytes;
  buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
  buffer.SampleDesc.Count = 1;
  buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* created = nullptr;
  void* mapped = nullptr;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&created))) ||
      FAILED(created->Map(0, nullptr, &mapped))) {
    if (created)
      created->Release();
    s.clear_failed.store(true, std::memory_order_relaxed);
    return nullptr;
  }
  auto* texels = static_cast<std::uint32_t*>(mapped);
  for (UINT64 i = 0; i < ClearBytes / 4; ++i)
    texels[i] = ClearTexel;
  created->Unmap(0, nullptr);
  s.clear_source.store(created, std::memory_order_release);
  return created;
}
// Writes the whole volume with the clear-air texel. The volume is in
// UNORDERED_ACCESS at its exit and is returned to it.
bool write_clear_air(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, const D3D12_RESOURCE_DESC& d) noexcept {
  const UINT pitch = (static_cast<UINT>(d.Width) * 4 + 255) & ~255u;
  if (UINT64{pitch} * d.Height * d.DepthOrArraySize > ClearBytes)
    return false;
  auto* source = clear_source();
  if (!source)
    return false;
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_DEST};
  list->ResourceBarrier(1, &barrier);
  D3D12_TEXTURE_COPY_LOCATION target{}, origin{};
  target.pResource = resource;
  target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  origin.pResource = source;
  origin.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  origin.PlacedFootprint = {0, {d.Format, static_cast<UINT>(d.Width), d.Height, d.DepthOrArraySize, pitch}};
  list->CopyTextureRegion(&target, 0, 0, 0, &origin, nullptr);
  std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
  list->ResourceBarrier(1, &barrier);
  return true;
}
// From before_legacy_uav, inside the owned-work guard: the observer delivers
// this exit only in a valid recording of an enabled observer, outside any
// pass, after prior GPU work (the fog compute's own dispatches, see
// observe_gpu_work), in a certain batch of at most 256 barriers with no
// earlier transition of this volume, so the volume is in UNORDERED_ACCESS
// when the injected copy runs. Any camera volume, history or integrated: the
// integrated volume is rewritten every frame and only this frame's copy is
// affected.
void reset_history(ID3D12GraphicsCommandList* list, const D3D12_RESOURCE_TRANSITION_BARRIER& b) noexcept {
  auto& s = state();
  if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
    return;
  const auto d = tone::description(b.pResource);
  if (!volume_shape(d) || !camera_volume(d))
    return;
  auto* v = slot(b.pResource);
  bool expected = false;
  if (!v || !v->reset.compare_exchange_strong(expected, true, std::memory_order_relaxed))
    return;
  // A copy that could not be recorded (upload buffer not ready) is retried at
  // the next exit.
  if (write_clear_air(list, b.pResource, d))
    s.resets.fetch_add(1, std::memory_order_relaxed);
  else
    v->reset.store(false, std::memory_order_relaxed);
}
}  // namespace fog
void before_legacy(void*, ID3D12GraphicsCommandList* list, std::uint64_t id, const D3D12_RESOURCE_TRANSITION_BARRIER& b) noexcept {
  if (idle_callback())
    return;
  const OwnedWork guard;
  tone::exposure_exit(list, b);
  copy_pending_pfd(list, id, b.pResource);
  runtime::manager().record_render_target_before_transition(list, b.pResource, true, id);
}
void before_legacy_uav(void*, ID3D12GraphicsCommandList* list, std::uint64_t, const D3D12_RESOURCE_TRANSITION_BARRIER& b) noexcept {
  if (idle_callback())
    return;
  const OwnedWork guard;
  tone::table_exit(list, b);
  fog::reset_history(list, b);
}
void before_enhanced(void*, ID3D12GraphicsCommandList7* list, std::uint64_t id, const D3D12_TEXTURE_BARRIER& b) noexcept {
  if (idle_callback())
    return;
  const OwnedWork guard;
  copy_pending_pfd(list, id, b.pResource, list);
  runtime::manager().record_render_target_before_enhanced_transition(list, b.pResource, true, id);
}
// The observations below are before native barrier forwarding. They only stage
// evidence; after_draw promotes it after that barrier and the application draw
// have both returned. No GPU command is admitted from a pending observation.
void stage_copy_model(List* list, ID3D12Resource* target, PfdCopyProof::Mode model, const char* reason, std::uint32_t scope) noexcept {
  if (!list)
    return;
  // One selection sample decides both paths; a concurrent routing update must
  // not leave pre-existing proof intact while suppressing the new transition.
  if (!maybe_selected(target)) {
    list->copy_proof.forget_resource(reinterpret_cast<std::uint64_t>(target));
    return;
  }
  if ((scope & (boundary::ScopeActivePass | boundary::ScopeSuspendedPass | boundary::ScopeInvalidRecording)) ||
      !(scope & boundary::ScopeEnabled)) {
    list->copy_proof.invalidate();
    return;
  }
  if (const auto item = resource(target); item && item->alive)
    list->copy_proof.observe_transition({reinterpret_cast<std::uint64_t>(target), item->id}, model, reason);
}
// Any barrier may move the camera output out of the render-target state, so a
// following cloud merge is left as the simulator bound it. Before any list has
// held a camera output, recordings need no lookup here.
void forget_cloud_scene(ID3D12GraphicsCommandList* list, std::uint64_t id) noexcept {
  if (!registry().cloud_scene_seen.load(std::memory_order_relaxed))
    return;
  if (auto* item = metadata_list(list, id))
    item->cloud_scene = {};
}
void observe_legacy(void*,
                    ID3D12GraphicsCommandList* list,
                    std::uint64_t id,
                    const D3D12_RESOURCE_BARRIER& b,
                    std::uint32_t scope) noexcept {
  forget_cloud_scene(list, id);
  if (registry().live_backfill.load(std::memory_order_relaxed) && b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
      (b.Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET || b.Transition.StateAfter == D3D12_RESOURCE_STATE_RENDER_TARGET))
    consider_live_resource(list, b.Transition.pResource,
                           b.Transition.StateAfter == D3D12_RESOURCE_STATE_RENDER_TARGET && b.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                                   (b.Transition.Subresource == 0 || b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) &&
                                   !(scope & (boundary::ScopeActivePass | boundary::ScopeSuspendedPass | boundary::ScopeInvalidRecording))
                               ? source_state::Model::legacy_rt
                               : source_state::Model::unknown);
  const bool invalid_submission = b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING || b.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
                                  (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b.Type != D3D12_RESOURCE_BARRIER_TYPE_UAV);
  bool display_transition = false;
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
    display_transition = registry().may_be_display(b.Transition.pResource);
  if (invalid_submission || display_transition) {
    if (auto* item = metadata_list(list, id)) {
      if (invalid_submission)
        item->submission_proof.invalidate(PfdSubmissionProof::Refusal::barrier_uncertainty);
      else if (const auto target = resource(b.Transition.pResource); target && target->alive && target->display_shape) {
        const auto subresource = b.Transition.Subresource;
        // Exact admitted 8-bit color displays have one layer/plane. A complete
        // transition of another valid mip cannot change the copied base mip.
        // Split/alias uncertainty above still invalidates the whole recording.
        if (subresource == 0 || subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
          item->submission_proof.observe_legacy({reinterpret_cast<std::uint64_t>(target->native), target->id}, b.Transition.StateBefore,
                                                b.Transition.StateAfter, subresource, b.Flags);
        else if (subresource >= target->desc.MipLevels)
          item->submission_proof.invalidate(PfdSubmissionProof::Refusal::invalid_transition);
      }
    }
  }
  if (idle_callback()) {
    // The source layout model must remain continuous even when no capture is
    // requested: persistent born-RT sources may never emit another RT entry.
    runtime::manager().observe_source_legacy(list, id, b);
    return;
  }
  const OwnedWork guard;
  auto* item = b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? metadata_list(list, id) : nullptr;
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
    if (item) {
      for (UINT i = 0; i < item->count; ++i)
        if (item->targets[i].resource && item->targets[i].resource->native == b.Transition.pResource)
          item->pfd_transition = true;
    }
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b.Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET &&
      b.Transition.StateAfter != D3D12_RESOURCE_STATE_RENDER_TARGET)
    selected_metadata(b.Transition.pResource, scope,
                      b.Transition.Subresource == 0 || b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                      (b.Flags & (D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY | D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)) != 0);
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
    if ((item = metadata_list(list, id)))
      for (unsigned side = 0; side < MaxDisplaySides; ++side)
        if (item->pending_pfds[side].resource && item->pending_pfds[side].resource->native == b.Transition.pResource)
          item->pending_rt[side] = false;
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
    if ((item = metadata_list(list, id)))
      item->copy_proof.invalidate();
  } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
    const bool complete = b.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                          (b.Transition.Subresource == 0 || b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    stage_copy_model(metadata_list(list, id), b.Transition.pResource,
                     complete && b.Transition.StateAfter == D3D12_RESOURCE_STATE_RENDER_TARGET ? PfdCopyProof::Mode::legacy_rt
                                                                                               : PfdCopyProof::Mode::unknown,
                     complete ? "not_rt_entry" : "split_or_partial_transition", scope);
  }
  runtime::manager().observe_source_legacy(list, id, b);
}
void observe_enhanced(void*,
                      ID3D12GraphicsCommandList7* list,
                      std::uint64_t id,
                      const D3D12_TEXTURE_BARRIER& b,
                      std::uint32_t scope) noexcept {
  forget_cloud_scene(list, id);
  if (registry().live_backfill.load(std::memory_order_relaxed) &&
      (b.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET || b.LayoutAfter == D3D12_BARRIER_LAYOUT_RENDER_TARGET))
    consider_live_resource(
        list, b.pResource,
        b.LayoutAfter == D3D12_BARRIER_LAYOUT_RENDER_TARGET && b.AccessAfter == D3D12_BARRIER_ACCESS_RENDER_TARGET &&
                b.Flags == D3D12_TEXTURE_BARRIER_FLAG_NONE && !((b.SyncBefore | b.SyncAfter) & D3D12_BARRIER_SYNC_SPLIT) &&
                (!b.Subresources.NumMipLevels ? b.Subresources.IndexOrFirstMipLevel == 0 || b.Subresources.IndexOrFirstMipLevel == UINT_MAX
                                              : b.Subresources.IndexOrFirstMipLevel == 0 && b.Subresources.NumMipLevels == 1 &&
                                                    b.Subresources.FirstArraySlice == 0 && b.Subresources.NumArraySlices == 1 &&
                                                    b.Subresources.FirstPlane == 0 && b.Subresources.NumPlanes == 1) &&
                !(scope & (boundary::ScopeActivePass | boundary::ScopeSuspendedPass | boundary::ScopeInvalidRecording))
            ? source_state::Model::enhanced_rt
            : source_state::Model::unknown);
  if (idle_callback()) {
    runtime::manager().observe_source_enhanced(list, id, b);
    return;
  }
  const OwnedWork guard;
  auto* item = metadata_list(list, id);
  if (item) {
    for (UINT i = 0; i < item->count; ++i)
      if (item->targets[i].resource && item->targets[i].resource->native == b.pResource)
        item->pfd_transition = true;
  }
  if (b.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET && b.LayoutAfter != D3D12_BARRIER_LAYOUT_RENDER_TARGET)
    selected_metadata(b.pResource, scope,
                      !b.Subresources.NumMipLevels
                          ? b.Subresources.IndexOrFirstMipLevel == 0 || b.Subresources.IndexOrFirstMipLevel == UINT_MAX
                          : b.Subresources.IndexOrFirstMipLevel == 0 && b.Subresources.NumMipLevels == 1 &&
                                b.Subresources.FirstArraySlice == 0 && b.Subresources.NumArraySlices == 1 &&
                                b.Subresources.FirstPlane == 0 && b.Subresources.NumPlanes == 1,
                      ((b.SyncBefore | b.SyncAfter) & D3D12_BARRIER_SYNC_SPLIT) != 0);
  if ((item = metadata_list(list, id)))
    for (unsigned side = 0; side < MaxDisplaySides; ++side)
      if (item->pending_pfds[side].resource && item->pending_pfds[side].resource->native == b.pResource)
        item->pending_rt[side] = false;
  const auto& range = b.Subresources;
  const bool whole = !range.NumMipLevels ? range.IndexOrFirstMipLevel == 0 || range.IndexOrFirstMipLevel == UINT_MAX
                                         : range.IndexOrFirstMipLevel == 0 && range.NumMipLevels == 1 && range.FirstArraySlice == 0 &&
                                               range.NumArraySlices == 1 && range.FirstPlane == 0 && range.NumPlanes == 1;
  const bool complete = whole && b.Flags == D3D12_TEXTURE_BARRIER_FLAG_NONE && !((b.SyncBefore | b.SyncAfter) & D3D12_BARRIER_SYNC_SPLIT);
  stage_copy_model(metadata_list(list, id), b.pResource,
                   complete && b.LayoutAfter == D3D12_BARRIER_LAYOUT_RENDER_TARGET && b.AccessAfter == D3D12_BARRIER_ACCESS_RENDER_TARGET
                       ? PfdCopyProof::Mode::enhanced_rt
                       : PfdCopyProof::Mode::unknown,
                   complete ? "not_rt_entry" : "split_or_partial_transition", scope);
  runtime::manager().observe_source_enhanced(list, id, b);
}
// Recording hooks: remember a copy from one tracked display texture into
// another (an aircraft's own render target feeding its panel texture). The
// display filter keeps non-display copies to one atomic load per miss.
void note_display_feed(ID3D12Resource* source, ID3D12Resource* destination) noexcept {
  auto& r = registry();
  if (!source || !destination || source == destination || !r.may_be_display(source) || !r.may_be_display(destination))
    return;
  const auto from = resource(source), to = resource(destination);
  if (!from || !to || !from->alive || !to->alive)
    return;
  const auto key = from->id << 32 | (to->id & 0xffffffffull);
  for (const auto& slot : r.display_feeds)
    if (slot.load(std::memory_order_relaxed) == key)
      return;
  // A ring: aircraft switches in one session copy many textures, and named
  // routing follows the newest copies. A racing duplicate is harmless.
  r.display_feeds[r.display_feed_next.fetch_add(1, std::memory_order_relaxed) % r.display_feeds.size()].store(key,
                                                                                                              std::memory_order_relaxed);
}
void copy_resource(void*,
                   ID3D12GraphicsCommandList* list,
                   std::uint64_t id,
                   ID3D12Resource* dest,
                   ID3D12Resource* src,
                   bool allowed) noexcept {
  if (registry().live_backfill.load(std::memory_order_relaxed)) {
    consider_live_copy(dest);
    consider_live_copy(src);
  }
  note_display_feed(src, dest);
  if (auto* item = find_list_raw(list); item && item->id == id)
    item->submission_proof.state_disjoint_work(17);
  if (idle_callback())
    return;
  const OwnedWork guard;
  runtime::manager().record_copy_after_forward(list, src, dest, allowed, id);
}
void copy_texture(void*,
                  ID3D12GraphicsCommandList* list,
                  std::uint64_t id,
                  const D3D12_TEXTURE_COPY_LOCATION* dest,
                  UINT x,
                  UINT y,
                  UINT z,
                  const D3D12_TEXTURE_COPY_LOCATION* src,
                  const D3D12_BOX* box,
                  bool allowed) noexcept {
  if (registry().live_backfill.load(std::memory_order_relaxed)) {
    // A placed footprint names a buffer (D3D12 contract), which classification
    // only ever finds irrelevant: no texture is learned through one. The
    // simulator's texture-upload sources need no classification or seen slot.
    const auto texture = [](const D3D12_TEXTURE_COPY_LOCATION* location) {
      return location && location->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ? location->pResource : nullptr;
    };
    consider_live_copy(texture(dest));
    consider_live_copy(texture(src));
  }
  if (dest && src && dest->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    note_display_feed(src->pResource, dest->pResource);
  if (auto* item = find_list_raw(list); item && item->id == id)
    item->submission_proof.state_disjoint_work(16);
  if (idle_callback())
    return;
  const OwnedWork guard;
  runtime::manager().record_texture_copy_after_forward(list, dest, x, y, z, src, box, allowed, id);
}
void invalidate(void*, ID3D12GraphicsCommandList* native, std::uint64_t id, std::uint32_t reasons) noexcept {
  const OwnedWork guard;
  if (registry().live_backfill.load(std::memory_order_relaxed))
    registry().live_bind.clear(native);
  auto* list = find_list_raw(native);
  if (!list || list->id != id)
    return;
  if (reasons & ~boundary::InvalidationPassBegin)
    list->submission_proof.invalidate(PfdSubmissionProof::Refusal::boundary_invalidation);
  if (recording_observed(*list)) {
    if (reasons & ~boundary::InvalidationSplitBarrier)
      list->copy_proof.invalidate();
    if (reasons == boundary::InvalidationPassBegin)
      flush_pfd(*list, id);
    else
      clear_pending_pfds(*list);
    list->pending_rt = {};
    list->pfd_dirty = false;
  }
  const bool scoped =
      (reasons & ~(boundary::InvalidationPassBegin | boundary::InvalidationSplitBarrier | boundary::InvalidationAliasOrDiscard)) == 0;
  if (scoped && list->count) {
    std::array<ID3D12Resource*, 8> targets{};
    std::array<std::uint64_t, 8> generations{};
    UINT count = 0;
    for (UINT i = 0; i < list->count; ++i) {
      const auto& target = list->targets[i].resource;
      if (target && target->alive) {
        targets[count] = target->native;
        generations[count++] = target->id;
      }
    }
    if (count) {
      runtime::manager().invalidate_source_targets(native, id, count, targets.data(), generations.data());
      return;
    }
  }
  // A scoped pass falls through to the global report either because it bound
  // no render target at all or because none of its RTV handles mapped to a
  // tracked resource. The manager treats both as limited; count them apart so
  // the log shows which one a layer such as ReShade produces.
  if (scoped && (reasons & boundary::InvalidationPassBegin)) {
    if (list->count)
      ++registry().pass_unresolved_targets;
    else
      ++registry().pass_no_targets;
  }
  runtime::manager().invalidate_source_recording(native, id, true, reasons, list->manager_slot);
}
// The global observed-draw count is diagnostic. Each recording thread adds its
// draws in batches so the counter's cache line is not shared on every draw.
thread_local unsigned unpublished_draws = 0;
// Out of line so that after_draw's early returns, taken by most of the
// simulator's draws, do not set up this loop's frame and register spills.
[[gnu::noinline]] void after_tracked_draw(List* list,
                                          ID3D12GraphicsCommandList* native,
                                          std::uint64_t id,
                                          bool allowed,
                                          bool observed) noexcept {
  auto& r = registry();
  if (observed && ++unpublished_draws == 256) {
    r.draws.fetch_add(unpublished_draws, std::memory_order_relaxed);
    unpublished_draws = 0;
  }
  std::array<ID3D12Resource*, 8> sources;
  std::array<std::uint64_t, 8> ids;
  UINT count = 0;
  bool selected_target = false;
  for (UINT i = 0; i < list->count; ++i) {
    const auto& target = list->targets[i];
    if (target.resource && target.resource->alive && !target.mip) {
      if (target.resource->display_shape)
        target.resource->draws.fetch_add(1, std::memory_order_relaxed);
      if (maybe_selected(target.resource->native)) {
        selected_target = true;
        list->submission_proof.note_render_target_write({reinterpret_cast<std::uint64_t>(target.resource->native), target.resource->id},
                                                        12);
      }
      if (observed) {
        if (allowed)
          list->copy_proof.after_draw({reinterpret_cast<std::uint64_t>(target.resource->native), target.resource->id});
        else
          list->copy_proof.invalidate();
        const auto selected_mask = r.selected_mask.load(std::memory_order_relaxed);
        for (unsigned side = 0; side < MaxDisplaySides; ++side)
          if ((selected_mask & (1u << side)) && target.resource->id == r.selected_ids[side].load(std::memory_order_relaxed)) {
            ++r.selected_draws;
            break;
          }
      }
      sources[count] = target.resource->native;
      ids[count++] = target.resource->id;
    }
  }
  // With no tracked target the manager call only clears its source stage,
  // which stage_source_draw alone fills and nothing in production calls.
  // Untracked bindings keep their count, so this skips most main-view draws.
  // If stage_source_draw gains a caller, call again with count 0.
  if (count)
    runtime::manager().observe_source_draw_after(native, id, count, sources.data(), ids.data(), allowed,
                                                 list->recording.load(std::memory_order_acquire));
  if (!observed)
    return;
  // Mark damage only. Compositing between individual HTML/glyph draws both
  // multiplies fill cost and unnecessarily disturbs the application's state.
  // TAA/DLSS resolve often binds the PFD as one of several RTs; those draws
  // must still schedule a later overlay so an earlier stamp cannot lose to a
  // temporal mix of the native instrument.
  // stage_pfd only stages a bound target routed to an active or calibrating
  // side, which is exactly what maybe_selected reports. A draw with no such
  // target leaves nothing to stage, so it does not send the next OM boundary
  // through the registry lock.
  list->pfd_dirty = allowed && list->depth_known && list->count >= 1 && selected_target;
  list->pfd_transition = false;
}
void after_draw(void*, ID3D12GraphicsCommandList* native, std::uint64_t id, bool allowed) noexcept {
  const OwnedWork guard;
  auto* list = find_list_raw(native);
  if (!registry().ready || !list || list->id != id || !list->ready)
    return;
  list->submission_proof.gpu_work(12);
  const bool observed = recording_observed(*list);
  // Untracked bindings keep list->count for pass_unresolved_targets, so check
  // has_tracked_target directly and skip out-of-line draw work in both modes.
  if (!list->has_tracked_target) {
    if (observed) {
      if (++unpublished_draws == 256) {
        registry().draws.fetch_add(unpublished_draws, std::memory_order_relaxed);
        unpublished_draws = 0;
      }
      list->pfd_dirty = false;
      list->pfd_transition = false;
    }
    return;
  }
  after_tracked_draw(list, native, id, allowed, observed);
}
// Display shadow timing. A camera write still uncovered this long after the
// camera had something to show means queue copies do not reach this display:
// the side goes back to direct stamps. A first save that never completes does
// the same. A restore that was submitted but has not completed is planned
// again; a restore keeps being planned until it completes or the camera
// returns (or moves on after kShadowConfirmMs while active if none was
// submitted). Shadows are kept only for areas up to kShadowMaxBytes, so the
// buffers stay bounded while displays are routed.
constexpr std::uint64_t kShadowCoverMs = 250, kShadowConfirmMs = 1000, kShadowReplanMs = 250;
constexpr std::uint64_t kShadowMaxBytes = 16u << 20;
D3D12_RECT shadow_area(const Registry& r, unsigned side, const Resource& target) noexcept {
  const auto rect = profiles::side_rect(*r.profile, side, static_cast<unsigned>(target.desc.Width), target.desc.Height);
  return {static_cast<LONG>(rect.left), static_cast<LONG>(rect.top), static_cast<LONG>(rect.right), static_cast<LONG>(rect.bottom)};
}
bool same_rect(const D3D12_RECT& a, const D3D12_RECT& b) noexcept {
  return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
// The typed copy format of a routed display, as its camera patches use.
DXGI_FORMAT shadow_format(const std::shared_ptr<Resource>& target) noexcept {
  View encoding;
  encoding.resource = target;
  encoding.recovered = true;
  return output_format(encoding);
}
// Registry lock held. Maintains the atomic fast-path gate telling
// plan_display_submission whether a batch with zero display slots must still
// enter r.mutex.
void refresh_planner_fast_state(Registry& r) noexcept {
  using Mode = Registry::ShadowMode;
  bool needs = r.snapshot.buffer != nullptr;
  for (unsigned side = 0; !needs && side < MaxDisplaySides; ++side) {
    const auto& shadow = r.shadows[side];
    const auto& target = r.selected_resources[side];
    const bool side_active =
        ((r.active_mask | r.calibration_mask) & (1u << side)) != 0 && target && target->alive && display_item(r, *target);
    const bool side_camera =
        r.ready && ((r.active_mask & ~r.calibration_mask) & (1u << side)) != 0 && target && target->alive && display_item(r, *target);
    if (shadow.mode == Mode::queue || shadow.mode == Mode::restoring)
      needs = true;
    else if ((shadow.mode == Mode::off) == side_camera)
      needs = true;
    else if (shadow.mode == Mode::direct && !shadow.fallback && shadow.buffer != nullptr)
      needs = true;
    else if (shadow.mode == Mode::direct && side_camera &&
             (shadow.target != target || !same_rect(shadow_area(r, side, *target), shadow.area)))
      needs = true;
    else if (side_active &&
             target->content_serial.load(std::memory_order_acquire) != target->covered_serial.load(std::memory_order_acquire))
      needs = true;
  }
  r.planner_needs_quiet_batches.store(needs, std::memory_order_release);
}
// The worker's buffer holds this area of this display's format.
bool shadow_fits(const Registry::DisplayShadow& shadow, const D3D12_RECT& area, DXGI_FORMAT format) noexcept {
  const auto& footprint = shadow.footprint.Footprint;
  return shadow.buffer && format != DXGI_FORMAT_UNKNOWN && footprint.Format == format &&
         footprint.Width == static_cast<UINT>(area.right - area.left) && footprint.Height == static_cast<UINT>(area.bottom - area.top);
}
// Keeps dirty: the display may still hold the camera when a restore did not run.
void forget_shadow(Registry::DisplayShadow& shadow) noexcept {
  shadow.mode = Registry::ShadowMode::off;
  shadow.target.reset();
  shadow.queue = shadow.retake_queue = nullptr;
  shadow.saved = shadow.confirmed = shadow.clean = shadow.fallback = false;
  shadow.restore_serial = 0;
}
void mark_dirty(Registry::DisplayShadow& shadow, const Resource& target) noexcept {
  shadow.dirty = true;
  shadow.dirty_id = target.id;
}
void count_lost_write(Registry& r, ShadowLostWrite cause) noexcept {
  r.shadow_lost_writes.fetch_add(1, std::memory_order_relaxed);
  r.shadow_lost_by[static_cast<unsigned>(cause)].fetch_add(1, std::memory_order_relaxed);
}
// Registry lock held. Moves a side's shadow with its camera: camera on starts
// it, on queue copies when the worker already has its buffer; camera off
// restores what was saved. Changing target or area while active restores any
// confirmed shadow first before starting the new region, or starts the new
// region without a restore after kShadowConfirmMs if none was submitted.
Registry::ShadowMode update_shadow(Registry& r, unsigned side, std::uint64_t now) noexcept {
  using Mode = Registry::ShadowMode;
  auto& shadow = r.shadows[side];
  const auto& target = r.selected_resources[side];
  const bool active =
      r.ready && (r.active_mask & ~r.calibration_mask & (1u << side)) && target && target->alive && display_item(r, *target);
  const auto area = active ? shadow_area(r, side, *target) : D3D12_RECT{};
  if (shadow.mode != Mode::off) {
    if (!r.ready || !shadow.target || !shadow.target->alive) {
      forget_shadow(shadow);
    } else if (active && (shadow.target != target || !same_rect(area, shadow.area))) {
      if (shadow.saved && shadow.confirmed) {
        if (shadow.mode != Mode::restoring) {
          shadow.mode = Mode::restoring;
          shadow.started_ms = now;
          shadow.restore_serial = 0;
          shadow.retake_queue = nullptr;
        }
      } else {
        forget_shadow(shadow);
      }
    }
  }
  const auto completed = r.shadow_completed[side].load(std::memory_order_acquire);
  if (shadow.saved && !shadow.confirmed && completed >= shadow.first_save_serial)
    shadow.confirmed = true;
  // A copy planned for this shadow did not run, or may not have: escaped,
  // refused or not recorded, or quarantined after it was forwarded. A
  // dropped restore is planned again. Otherwise the area may hold the camera
  // under the instrument's writes, which the shadow then misses: nothing is
  // saved until it has gone back. A dropped first save may also have left
  // anything in the buffer, so there is no shadow until the next save.
  if (const auto dropped = r.shadow_dropped[side].load(std::memory_order_acquire); dropped > shadow.handled_drop) {
    shadow.handled_drop = dropped;
    if (shadow.mode == Mode::restoring && shadow.restore_serial && dropped >= shadow.restore_serial) {
      shadow.restore_serial = 0;
      shadow.clean = false;
    } else if (shadow.saved && !shadow.confirmed && dropped >= shadow.first_save_serial) {
      shadow.saved = shadow.clean = false;
    } else {
      shadow.clean = false;
      if (shadow.saved)
        count_lost_write(r, ShadowLostWrite::dropped);
    }
  }
  // Queue copies need the verified Close endpoint and the worker's buffer. Only
  // a display that repaints partially needs the shadow at all; one that
  // repaints whole is stamped in the instrument's own list (direct), where no
  // dropped submission can show its picture through the camera.
  const auto queue_ready = [&] {
    return r.profile && r.profile->partial_repaint[side] && r.close_forward_verified && shadow_fits(shadow, area, shadow_format(target));
  };
  const auto start_active = [&] {
    forget_shadow(shadow);
    shadow.target = target;
    shadow.area = area;
    shadow.mode = queue_ready() ? Mode::queue : Mode::direct;
    shadow.clean = shadow.mode == Mode::queue && !(shadow.dirty && shadow.dirty_id == target->id);
    shadow.started_ms = now;
    shadow.uncovered_ms = 0;
  };
  switch (shadow.mode) {
    case Mode::off:
      if (active)
        start_active();
      break;
    case Mode::queue:
    case Mode::direct:
      if (!active) {
        shadow.mode = shadow.saved ? Mode::restoring : Mode::off;
        shadow.started_ms = now;
        shadow.restore_serial = 0;
        shadow.retake_queue = nullptr;
        if (shadow.mode == Mode::off)
          shadow.target.reset();
      } else if (shadow.mode == Mode::direct && !shadow.fallback && queue_ready()) {
        shadow.mode = Mode::queue;
        shadow.clean = !(shadow.dirty && shadow.dirty_id == target->id);
        shadow.started_ms = now;
        shadow.uncovered_ms = 0;
      } else if (shadow.mode == Mode::queue && shadow.saved && !shadow.confirmed && now - shadow.planned_ms > kShadowConfirmMs) {
        // The first save never ran: the buffer holds nothing to restore.
        r.shadow_fallbacks.fetch_add(1, std::memory_order_relaxed);
        shadow.mode = Mode::direct;
        shadow.fallback = true;
        shadow.saved = shadow.clean = false;
      } else if (shadow.mode == Mode::queue && shadow.retake_queue) {
        // The worker's now can predate a miss the submit thread just recorded.
        const auto age = [now](std::uint64_t ms) noexcept { return now > ms ? now - ms : 0; };
        if (age(shadow.retake_seen_ms) > kShadowConfirmMs) {
          shadow.retake_queue = nullptr;  // The other queue stopped writing the display.
        } else if (age(shadow.retake_ms) > kShadowConfirmMs) {
          // The instrument keeps writing on another queue than the shadow's,
          // and the shadow could not be taken again there (a copy on the old
          // queue has not completed: dropped, or still pending). Direct
          // stamps leave the buffer alone.
          r.shadow_fallbacks.fetch_add(1, std::memory_order_relaxed);
          shadow.mode = Mode::direct;
          shadow.fallback = true;
          shadow.saved = shadow.confirmed = shadow.clean = false;
          shadow.queue = shadow.retake_queue = nullptr;
        }
      }
      break;
    case Mode::restoring:
      if (active && shadow.target == target && same_rect(area, shadow.area)) {
        shadow.mode = queue_ready() ? Mode::queue : Mode::direct;
        shadow.started_ms = now;
        shadow.uncovered_ms = 0;
        // A restore that has not completed may never run: the camera may
        // still be on the display, so nothing is saved until the next one.
        if (shadow.mode == Mode::direct || (shadow.restore_serial && completed < shadow.restore_serial))
          shadow.clean = false;
        shadow.restore_serial = 0;
      } else if (shadow.restore_serial && completed >= shadow.restore_serial) {
        if (shadow.dirty_id == shadow.target->id)
          shadow.dirty = false;
        if (active)
          start_active();
        else
          forget_shadow(shadow);
      } else if (!shadow.saved || (!shadow.confirmed && now - shadow.planned_ms > kShadowConfirmMs) ||
                 (active && (shadow.target != target || !same_rect(area, shadow.area)) && !shadow.restore_serial &&
                  now > shadow.started_ms && now - shadow.started_ms > kShadowConfirmMs)) {
        if (active)
          start_active();
        else
          forget_shadow(shadow);  // No save ran: nothing to put back.
      } else if (shadow.restore_serial && now - shadow.planned_ms > kShadowReplanMs) {
        // Submitted but not finished: plan it again, trusting neither copy.
        shadow.restore_serial = 0;
        shadow.clean = false;
      }
      break;
  }
  refresh_planner_fast_state(r);
  return shadow.mode;
}
// Registry lock held. Close-time and RT-exit stamps land inside the
// instrument's own list, where nothing can be saved before them: while a
// shadow follows the side (or is still restoring an earlier region), only
// queue work touches it.
bool shadow_holds_stamp(Registry& r, List& list, unsigned side) noexcept {
  const auto mode = update_shadow(r, side, GetTickCount64());
  if (mode == Registry::ShadowMode::queue || mode == Registry::ShadowMode::restoring) {
    r.shadow_held.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  list.stamped_sides.fetch_or(1u << side, std::memory_order_relaxed);
  // Only a camera side stamps here; calibration is delivered elsewhere.
  if (const auto& target = r.selected_resources[side]; target && mode == Registry::ShadowMode::direct)
    mark_dirty(r.shadows[side], *target);
  return false;
}
// Stage only actual typed RTVs established by a nonzero native draw.
// The staging functions below take the hooked list their caller has already
// looked up within the same hook call (see find_list_raw); id is still checked.
void stage_pfd(List& item, std::uint64_t id) noexcept {
  if (!observation_enabled())
    return;
  auto* const list = &item;
  auto* const native = item.native;
  if (!registry().ready || list->id != id || !list->ready || !list->pfd_dirty || !recording_observed(*list))
    return;
  list->pfd_dirty = false;
  if (!list->depth_known || !list->count || list->count > 8)
    return;
  auto& r = registry();
  if (r.views_stale.load(std::memory_order_acquire))
    return;
  const RegistryLock lock(r, wait_budget::close_us, ContentionSite::registry_close);
  if (!lock) {
    count_contention(ContentionSite::skipped_pfd_writes);
    return;  // The next draw on this target dirties it again.
  }
  for (UINT slot = 0; slot < list->count; ++slot) {
    const auto& view = list->targets[slot];
    if (!view.resource || !view.resource->alive || view.mip)
      continue;
    if (!profiles::drawable(*r.profile, static_cast<UINT>(view.resource->desc.Width), view.resource->desc.Height,
                            view.resource->desc.MipLevels, static_cast<UINT>(view.resource->desc.Format)))
      continue;
    for (unsigned side = 0; side < MaxDisplaySides; ++side) {
      if (r.routes.targets[side] != view.resource->id || !((r.active_mask | r.calibration_mask) & (1u << side)))
        continue;
      list->pending_pfds[side] = view;
      list->pending_pfds_dirty = true;
      list->pending_rt[side] = !list->pfd_transition && list->raw_om_known && list->snapshot_rtvs;
      if (view.recovered && list->copy_proof.mode({reinterpret_cast<std::uint64_t>(view.resource->native), view.resource->id}) ==
                                PfdCopyProof::Mode::unknown) {
        // A temporal OM association is not descriptor identity. Only an actual
        // complete RT entry in this recording can authorize writing our owned
        // view. A later native RT-exit callback supplies its own state proof.
        list->pending_rt[side] = false;
        continue;
      }
      D3D12_CPU_DESCRIPTOR_HANDLE retained{};
      if (list->raw_om_known && list->snapshot_rtvs) {
        retained = {list->snapshot_rtvs->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{8 + side} * r.rtv_stride};
        if (view.recovered) {
          const auto format = output_format(view);
          if (format == DXGI_FORMAT_UNKNOWN) {
            list->pending_rt[side] = false;
            continue;
          }
          D3D12_RENDER_TARGET_VIEW_DESC desc{};
          desc.Format = format;
          desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
          const OwnedWork owned;
          r.device->CreateRenderTargetView(view.resource->native, &desc, retained);
        } else
          r.device->CopyDescriptorsSimple(1, retained, list->raw_rtvs[slot], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      }
      // A nonzero native draw established this bound RTV as render-target data.
      // Clear-only calibration needs no guessed legacy/enhanced transition and
      // changes no graphics bindings. An intervening transition or unsafe pass
      // still refuses; calibration changes no graphics or query state.
      const auto current = r.rtvs.find(view.rtv);
      if ((r.calibration_mask & (1u << side)) && retained.ptr && !list->pfd_transition &&
          boundary::recording_allows_injection(native, id) && current != r.rtvs.end() && current->second.resource == view.resource &&
          current->second.format == view.format && current->second.recovered == view.recovered && !current->second.mip &&
          r.calibration_budget.try_acquire(0, GetTickCount64())) {
        const auto area =
            profiles::side_rect(*r.profile, side, static_cast<unsigned>(view.resource->desc.Width), view.resource->desc.Height);
        const boundary::ScopedBypass bypass;
        // Single-display gauges and set-up aircraft panels are whole
        // rectangles; other profiles calibrate the upper region of their column.
        const bool gauge = r.profile->display_layout == profiles::DisplayLayout::shared_texture || r.profile->fit_texture;
        if (gauge ? record_calibration_area(native, retained, area.right - area.left, area.bottom - area.top, GetTickCount64() / 16,
                                            area.left, area.top)
                  : record_calibration(native, retained, area.right - area.left, view.resource->desc.Height, GetTickCount64() / 16,
                                       area.left))
          ++r.calibration_clears;
      }
    }
  }
}
void drain_pfds(List& item, std::uint64_t id, bool recording_end = false) noexcept {
  if (!observation_enabled())
    return;
  auto* const list = &item;
  auto* const native = item.native;
  if (!registry().ready || list->id != id || !list->ready || !recording_observed(*list))
    return;
  bool pending = false;
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    pending |= list->pending_rt[side] && bool(list->pending_pfds[side].resource);
  if (!pending)
    return;
  auto& r = registry();
  if (!boundary::recording_allows_injection(native, id) || r.views_stale.load(std::memory_order_acquire)) {
    ++r.fallback_state_refused;
    return;
  }
  // Close-time delivery. copy_patch/stamp below also wait on the runtime lock
  // within their own budget while this one is held; both waits are bounded.
  const RegistryLock lock(r, wait_budget::close_us, ContentionSite::registry_close);
  if (!lock) {
    count_contention(ContentionSite::skipped_pfd_writes);
    return;
  }
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    const auto view = list->pending_pfds[side];
    if (!list->pending_rt[side] || !view.resource || !view.resource->alive || !view.rtv || view.mip || !(r.active_mask & (1u << side)) ||
        (r.calibration_mask & (1u << side)) || r.routes.targets[side] != view.resource->id)
      continue;
    const auto current = r.rtvs.find(view.rtv);
    const auto format = output_format(view);
    if (current == r.rtvs.end() || current->second.resource != view.resource || current->second.format != view.format ||
        current->second.recovered != view.recovered || current->second.mip || format == DXGI_FORMAT_UNKNOWN ||
        !profiles::drawable(*r.profile, static_cast<UINT>(view.resource->desc.Width), view.resource->desc.Height,
                            view.resource->desc.MipLevels, static_cast<UINT>(view.resource->desc.Format))) {
      list->pending_rt[side] = false;
      ++r.fallback_state_refused;
      continue;
    }
    if (shadow_holds_stamp(r, *list, side)) {
      list->pending_rt[side] = false;
      list->pending_pfds[side] = {};
      continue;
    }
    const auto texture_width = static_cast<unsigned>(view.resource->desc.Width), texture_height = view.resource->desc.Height;
    const auto area = profiles::side_rect(*r.profile, side, texture_width, texture_height),
               content = profiles::side_content_rect(*r.profile, side, texture_width, texture_height, (r.door_mask & (1u << side)) != 0);
    const D3D12_RECT destination{static_cast<LONG>(area.left), static_cast<LONG>(area.top), static_cast<LONG>(area.right),
                                 static_cast<LONG>(area.bottom)};
    const D3D12_RECT inner{static_cast<LONG>(content.left), static_cast<LONG>(content.top), static_cast<LONG>(content.right),
                           static_cast<LONG>(content.bottom)};
    const PfdCopyProof::Key proof_key{reinterpret_cast<std::uint64_t>(view.resource->native), view.resource->id};
    const auto model = list->copy_proof.mode(proof_key);
    if (model != PfdCopyProof::Mode::unknown) {
      ++r.preferred_copy_attempts;
      // ensure_list's boundary registration has already proved identical QI7.
      auto* enhanced = model == PfdCopyProof::Mode::enhanced_rt ? static_cast<ID3D12GraphicsCommandList7*>(native) : nullptr;
      if (runtime::copy_patch(native, r.key, view.resource->native, view.resource->desc, format, destination, inner, enhanced,
                              (r.waiting_mask & (1u << side)) != 0, (r.door_mask & (1u << side)) != 0)) {
        ++r.preferred_copy_stamps;
        r.preferred_copy_reason = model == PfdCopyProof::Mode::legacy_rt ? "copied_legacy" : "copied_enhanced";
        list->pending_rt[side] = false;
        list->pending_pfds[side] = {};
        continue;
      }
      r.preferred_copy_reason = "private_copy_refused";
    } else {
      ++r.preferred_copy_no_proof;
      r.preferred_copy_reason = list->copy_proof.reason(proof_key);
    }
    // Shader delivery is terminal work on a DIRECT recording. Intermediate
    // boundaries retain the typed target, without replaying application roots.
    if (!recording_end) {
      ++r.shader_deferred;
      continue;
    }
    if (!r.close_forward_verified) {
      ++r.close_forward_refused;
      continue;
    }
    // The private copy neither changes graphics bindings nor contributes query
    // samples. These original admission checks continue to guard shader draws.
    if (!list->queries.known_empty()) {
      ++r.fallback_query_refused;
      continue;
    }
    const auto root = r.roots.find(list->graphics.root());
    if (!list->raw_om_known || !list->graphics.complete() || root == r.roots.end() || !root->second->alive ||
        root->second->id != list->graphics.layout_generation()) {
      ++r.fallback_state_refused;
      continue;
    }
    const boundary::ScopedBypass bypass;
    const D3D12_CPU_DESCRIPTOR_HANDLE target{list->snapshot_rtvs->GetCPUDescriptorHandleForHeapStart().ptr +
                                             SIZE_T{8 + side} * r.rtv_stride};
    native->OMSetRenderTargets(1, &target, FALSE, nullptr);
    ++r.fallback_attempts;
    // This is the last work recorded before native Close. Leave our bindings
    // in place: no application commands follow and no root replay is needed.
    if (runtime::stamp_at_recording_end(native, list->graphics, r.key, format, static_cast<UINT>(view.resource->desc.Width),
                                        view.resource->desc.Height, DXGI_FORMAT_UNKNOWN, &destination, &inner,
                                        (r.waiting_mask & (1u << side)) != 0, (r.door_mask & (1u << side)) != 0)) {
      ++r.fallback_stamps;
      ++r.recording_end_draws;
      list->pending_rt[side] = false;
      list->pending_pfds[side] = {};
    }
  }
}
void flush_pfd(List& list, std::uint64_t id, bool draw_fallback) noexcept {
  stage_pfd(list, id);
  if (draw_fallback)
    drain_pfds(list, id);
}
UINT selected_legacy_targets(void*, ID3D12GraphicsCommandList* native, std::uint64_t id, ID3D12Resource** targets, UINT capacity) noexcept {
  if (!targets || capacity < 2 || !registry().ready || !observation_enabled())
    return 0;
  const auto* list = find_list_raw(native);
  if (!list || list->id != id || !list->ready || !recording_observed(*list))
    return 0;
  auto& r = registry();
  const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
  if (!lock)
    return 0;  // No selected targets: the boundary observer emits no RT-exit callback.
  refresh_selected(r);
  UINT count = 0;
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    const auto& item = r.selected_resources[side];
    if (!(((r.active_mask | r.calibration_mask) & (1u << side)) && item && item->alive &&
          profiles::drawable(*r.profile, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                             static_cast<UINT>(item->desc.Format))))
      continue;
    bool listed = false;
    for (UINT i = 0; i < count; ++i)
      listed |= targets[i] == item->native;  // Single-display sides are regions of one texture.
    if (listed)
      continue;
    if (count == capacity)
      return 0;
    targets[count++] = item->native;
  }
  return count;
}
void copy_pending_pfd(ID3D12GraphicsCommandList* native,
                      std::uint64_t id,
                      ID3D12Resource* target,
                      ID3D12GraphicsCommandList7* enhanced) noexcept {
  if (!observation_enabled() || !maybe_selected(target))
    return;
  auto* list = find_list_raw(native);
  if (list)
    flush_pfd(*list, id, false);
  if (!registry().ready || registry().views_stale.load(std::memory_order_acquire) || !list || list->id != id || !list->ready ||
      !recording_observed(*list) || !boundary::recording_allows_injection(native, id))
    return;
  auto& r = registry();
  View pending;
  for (unsigned side = 0; side < list->pending_pfds.size(); ++side)
    if (list->pending_pfds[side].resource && list->pending_pfds[side].resource->native == target) {
      if (!pending.resource)
        pending = list->pending_pfds[side];
      list->pending_rt[side] = false;
      list->pending_pfds[side] = {};
    }
  View view;
  bool selected = false;
  struct PlacedRect {
    profiles::DisplayRect area{};
    profiles::DisplayRect content{};
    bool waiting = false, door = false, held = false;
  };
  std::array<PlacedRect, MaxDisplaySides> placed{};
  unsigned placed_count = 0;
  {
    const RegistryLock lock(r, wait_budget::close_us, ContentionSite::registry_close);
    if (!lock) {
      count_contention(ContentionSite::skipped_pfd_writes);
      return;
    }
    refresh_selected(r);
    std::shared_ptr<Resource> item;
    for (unsigned i = 0; i < MaxDisplaySides; ++i)
      if (((r.active_mask | r.calibration_mask) & (1u << i)) && r.selected_resources[i] && r.selected_resources[i]->alive &&
          r.selected_resources[i]->native == target) {
        if (!item)
          item = r.selected_resources[i];
        if (r.selected_resources[i] != item)
          continue;
        const auto& desc = r.selected_resources[i]->desc;
        placed[placed_count++] = {profiles::side_rect(*r.profile, i, static_cast<unsigned>(desc.Width), desc.Height),
                                  profiles::side_content_rect(*r.profile, i, static_cast<unsigned>(desc.Width), desc.Height,
                                                              (r.door_mask & ~r.calibration_mask & (1u << i)) != 0),
                                  (r.waiting_mask & (1u << i)) != 0, (r.door_mask & (1u << i)) != 0, shadow_holds_stamp(r, *list, i)};
      }
    if (!item || !placed_count ||
        !profiles::drawable(*r.profile, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                            static_cast<UINT>(item->desc.Format)))
      return;
    ++r.selected_rt_callbacks;
    const auto current = r.rtvs.find(pending.rtv);
    const bool typed = output_format(pending) != DXGI_FORMAT_UNKNOWN;
    if (pending.resource == item && !pending.mip && typed && current != r.rtvs.end() && current->second.resource == item &&
        current->second.format == pending.format && current->second.recovered == pending.recovered && current->second.mip == 0) {
      view = pending;
      ++r.selected_pending_matches;
    } else {
      unsigned count = 0;
      for (unsigned i = 0; i < TypedFormats.size(); ++i)
        if (item->typed_rtv_refs[i]) {
          view = {item, TypedFormats[i], 0, 0};
          ++count;
        }
      if (!count)
        for (const auto& [handle, recovered] : r.rtvs) {
          (void)handle;
          if (recovered.resource == item && recovered.recovered && !recovered.mip && output_format(recovered) != DXGI_FORMAT_UNKNOWN) {
            // A recovered bind supplies exact resource/base-mip identity. The
            // copy uses our explicitly chosen compatible encoding, not an
            // inferred application RTV format or borrowed descriptor.
            view = recovered;
            count = 1;
            break;
          }
        }
      if (count != 1) {
        ++r.selected_view_rejected;
        r.copy_error = count ? "typed_rtv_conflict" : "typed_rtv_missing";
        return;
      }
    }
    ++r.selected_view_resolved;
    selected = r.routes.matches(item->id, r.active_mask);
  }
  // Calibration is delivered only from the retained descriptor snapshot in stage_pfd.
  if (!selected || !view.resource)
    return;
  const boundary::ScopedBypass bypass;
  for (unsigned i = 0; i < placed_count; ++i) {
    if (placed[i].held)
      continue;
    const auto& area = placed[i].area;
    const auto& content = placed[i].content;
    const D3D12_RECT destination{static_cast<LONG>(area.left), static_cast<LONG>(area.top), static_cast<LONG>(area.right),
                                 static_cast<LONG>(area.bottom)};
    const D3D12_RECT inner{static_cast<LONG>(content.left), static_cast<LONG>(content.top), static_cast<LONG>(content.right),
                           static_cast<LONG>(content.bottom)};
    ++r.copy_attempts;
    if (!runtime::copy_patch(native, r.key, view.resource->native, view.resource->desc, output_format(view), destination, inner, enhanced,
                             placed[i].waiting, placed[i].door)) {
      ++r.copy_rejected;
      r.copy_error = "runtime_copy_rejected";
    } else
      r.copy_error = "copied";
  }
}
void pass_targets(void*,
                  ID3D12GraphicsCommandList*,
                  std::uint64_t,
                  UINT,
                  const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                  const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*) noexcept;
void pass_ended(void*, ID3D12GraphicsCommandList* native, std::uint64_t id) noexcept {
  if (auto* item = find_list_raw(native); item && item->id == id) {
    item->submission_proof.end_pass();
    flush_pfd(*item, id);
    item->pfd_dirty = false;
    clear_targets(*item);
    item->depth_known = false;
    item->raw_om_known = false;
    item->pending_rt = {};
  }
}
void submission_pass_began(void*,
                           ID3D12GraphicsCommandList* native,
                           std::uint64_t id,
                           D3D12_RENDER_PASS_FLAGS flags,
                           bool ordinary) noexcept {
  if (auto* item = find_list_raw(native); item && item->id == id)
    item->submission_proof.begin_pass(flags, ordinary);
}
void submission_enhanced(void*, ID3D12GraphicsCommandList* native, std::uint64_t id) noexcept {
  if (auto* item = find_list_raw(native); item && item->id == id)
    item->submission_proof.invalidate(PfdSubmissionProof::Refusal::enhanced_barrier);
}
const boundary::Callbacks Boundaries{nullptr,
                                     before_legacy,
                                     before_enhanced,
                                     observe_legacy,
                                     observe_enhanced,
                                     copy_resource,
                                     copy_texture,
                                     after_draw,
                                     invalidate,
                                     pass_targets,
                                     pass_ended,
                                     selected_legacy_targets,
                                     metadata_begin,
                                     metadata_end,
                                     submission_pass_began,
                                     submission_enhanced,
                                     before_legacy_uav};
std::shared_ptr<List> ensure_list(ID3D12GraphicsCommandList* native, bool observed = false) {
  if (auto existing = find_list(native))
    return existing;
  // An expired lookup is not evidence that the list is unknown. Admitting it
  // here would replace a live registration with a duplicate the boundary and
  // capture manager both refuse, and every later hook would retry that.
  if (lookup_contended)
    return {};
  auto& r = registry();
  if (r.admission_halted.load(std::memory_order_acquire))
    return {};  // Failure storm: no more admission attempts this process.
  // New-list admission on the creating or first-recording thread. A list left
  // unknown here is admitted on its next hook; until then it is unobserved.
  // Same per-command budget as every other recording hook: never 5 ms here.
  const BoundedLock observation_lock(r.observation_mutex, wait_budget::recording_us,
                                     &r.contention[static_cast<unsigned>(ContentionSite::observation_recording)],
                                     hook_timing::observation_lock);
  if (!observation_lock)
    return {};
  if (!r.ready || native->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !same_native_device(native, r.device))
    return {};
  std::shared_ptr<List> item;
  {
    const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_lifecycle);
    if (!lock)
      return {};
    // The locked lookup is authoritative: a live entry is the list; a retired
    // one leaves before its replacement so no duplicate can ever coexist.
    if (const auto found = r.lists.find(native); found != r.lists.end()) {
      if (found->second->alive.load(std::memory_order_acquire))
        return found->second;
      r.list_index.erase(native, found->second.get());
      r.lists.erase(found);
    }
    if (r.lists.size() >= 4096 || r.next_id == UINT64_MAX) {
      error("command_list_capacity");
      return {};
    }
    item = std::make_shared<List>();
    item->native = native;
    item->id = ++r.next_id;
    item->ready = observed;
    item->observation_epoch = observed ? r.observation_epoch.load(std::memory_order_acquire) : 0;
    item->graphics.reset(item->recording, observed);
    item->queries.reset(observed);
    item->copy_proof.reset(observed);
    item->submission_proof.reset(item->recording, observed);
    item->raw_om_known = observed;
    r.lists[native] = item;
    r.list_index.assign(native, item);
    r.live_bind.clear(native);
  }
  const auto hooked = boundary::register_list(native, item->id, Boundaries);
  const bool boundary_ok = hooked.ready && hooked.protection_restored;
  const bool registered = boundary_ok && (observed ? runtime::manager().register_command_list(native, r.key, item->id)
                                                   : runtime::manager().register_unobserved_command_list(native, r.key, item->id));
  // Which step refused the list, for the log: the boundary's own reason, the
  // capture manager, or the lifetime notification. Attach runs only when the
  // others accepted it, as before.
  const char* refused_by = !boundary_ok ? "boundary" : !registered ? "capture_manager" : nullptr;
  if (!refused_by && !attach(native, item))
    refused_by = "lifetime";
  if (refused_by) {
    item->retire();
    if (boundary_ok && !registered && SceneCaptureManager::last_call_contended()) {
      // Not a hook fault: the manager lock was busy. The list is retried on its
      // next hook call; hook_failures must not count a bounded skip.
      count_contention(ContentionSite::registry_lifecycle);
      return {};
    }
    const char* reason = !hooked.ready                 ? hooked.status
                         : !hooked.protection_restored ? "protection_not_restored"
                         : !registered                 ? "refused"
                                                       : "attach_failed";
    r.list_refusal_reason.store(reason, std::memory_order_relaxed);
    r.list_refused_by.store(refused_by, std::memory_order_release);
    error("native_list_registration_failed");
    return {};
  }
  if (observed) {
    boundary::successful_reset(native, item->id);
  } else {
    r.unobserved_admissions.fetch_add(1, std::memory_order_relaxed);
    boundary::reset_failed(native, item->id);
  }
  return item;
}
void unknown_list(void*, ID3D12GraphicsCommandList* list, std::uint64_t) noexcept {
  const OwnedWork guard;
  observe_safely([&] { ensure_list(list); });
}
// Registry lock held. Records the state a closed display list left and bumps
// the content serial when it wrote, in the order the lists closed.
void apply_settlement(Registry& r, const PfdSubmissionProof::Settlement& row) noexcept {
  auto* native = reinterpret_cast<ID3D12Resource*>(row.key.resource);
  const auto found = r.resources.find(native);
  if (found == r.resources.end() || !found->second || !found->second->alive || found->second->id != row.key.generation ||
      !display_item(r, *found->second))
    return;
  found->second->settled_state.store(row.restorable ? static_cast<UINT>(row.after) : Resource::kSettledStateUnknown,
                                     std::memory_order_release);
  if (row.wrote) {
    found->second->content_serial.fetch_add(1, std::memory_order_release);
    refresh_planner_fast_state(r);
  }
}
// Registry lock held. Every lock holder that reads or writes settled_state
// replays the Closes that could not record theirs first.
void drain_deferred_settlements(Registry& r) noexcept {
  if (r.deferred_settlements.take_overflow()) {
    r.settlement_stale.store(true, std::memory_order_release);
    r.settlement_stale_events.fetch_add(1, std::memory_order_relaxed);
  }
  DeferredSettlement deferred;
  while (r.deferred_settlements.pop(deferred)) {
    apply_settlement(r, deferred.row);
    r.settlement_replays.fetch_add(1, std::memory_order_relaxed);
  }
}
// Called before manager/runtime submission serialization. The patch snapshot
// is nonblocking: missing metadata must never make ExecuteCommandLists wait
// for discovery or composition. The registry waits up to the submit budget,
// like the ordering that follows: an Execute planned without it sends the
// instrument's writes out with no camera copy (the shadow holds Close
// stamps), so the aircraft's own picture shows until a later Execute covers
// it. Most holds are other recording threads' short hook calls; the bridge
// worker holds it longer at times, and a wait behind it can still expire.
void plan_display_submission(void*,
                             ID3D12CommandQueue* queue,
                             UINT count,
                             ID3D12CommandList* const* lists,
                             SceneCaptureManager::DisplaySubmissionPlan& plan) noexcept {
  auto& r = registry();
  // An unknown downstream Close chain could append unobserved work after our
  // terminal bookkeeping. Only the verified native endpoint seals this proof.
  const auto outcome = [&](DisplaySubmissionOutcome value) noexcept {
    r.queue_outcomes[static_cast<unsigned>(value)].fetch_add(1, std::memory_order_relaxed);
  };
  if (!r.ready || !r.armed.load(std::memory_order_acquire)) {
    outcome(DisplaySubmissionOutcome::not_ready);
    return;
  }
  if (!r.close_forward_verified) {
    outcome(DisplaySubmissionOutcome::unverified_close);
    return;
  }
  if (!lists || !count || count > PfdSubmissionProof::maximum_batch) {
    outcome(DisplaySubmissionOutcome::invalid_batch);
    return;
  }
  const auto generation = r.queue_patch_generation.load(std::memory_order_acquire);
  if (!r.planner_needs_quiet_batches.load(std::memory_order_acquire) && r.deferred_settlements.idle()) {
    const auto session_floor = r.session_recording_floor.load(std::memory_order_acquire);
    bool quiet = true;
    for (UINT i = 0; i < count && quiet; ++i) {
      bool ok = false;
      r.list_index.inspect(static_cast<ID3D12GraphicsCommandList*>(lists[i]), [&](const List& item) noexcept {
        if (item.observation_epoch.load(std::memory_order_acquire) < session_floor)
          return;
        const auto recording = item.closed_recording.load(std::memory_order_acquire);
        if (!recording || recording != item.recording.load(std::memory_order_acquire))
          return;
        if (!item.submission_proof.complete(recording) || item.submission_proof.used_slots() != 0)
          return;
        ok = true;
      });
      quiet = ok;
    }
    if (quiet && generation == r.queue_patch_generation.load(std::memory_order_acquire) &&
        !r.planner_needs_quiet_batches.load(std::memory_order_acquire) && r.deferred_settlements.idle()) {
      outcome(DisplaySubmissionOutcome::no_display_exit);
      return;
    }
  }
  runtime::QueuePatchSnapshot patches;
  runtime::try_snapshot_queue_patches(r.key, generation, patches);
  const BoundedLock lock(r.mutex, wait_budget::submit_us, nullptr, hook_timing::registry_lock);
  const HoldTimer hold(registry_lock_holds(), __LINE__, lock.owns_lock());
  if (!lock.owns_lock()) {
    outcome(DisplaySubmissionOutcome::registry_busy);
    return;
  }
  if (generation != r.queue_patch_generation.load(std::memory_order_acquire)) {
    outcome(DisplaySubmissionOutcome::generation_changed);
    return;
  }
  drain_deferred_settlements(r);  // A skipped Close of a list in this batch precedes this Execute.
  std::array<PfdSubmissionProof::Recording, PfdSubmissionProof::maximum_batch> batch{};
  std::array<const List*, PfdSubmissionProof::maximum_batch> owners{};
  const auto session_floor = r.session_recording_floor.load(std::memory_order_acquire);
  for (UINT i = 0; i < count; ++i) {
    const auto found = r.lists.find(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
    if (found == r.lists.end() || !found->second->alive) {
      outcome(DisplaySubmissionOutcome::unknown_list);
      return;
    }
    const auto& item = *found->second;
    if (item.observation_epoch.load(std::memory_order_acquire) < session_floor) {
      outcome(DisplaySubmissionOutcome::generation_changed);
      return;
    }
    const auto recording = item.closed_recording.load(std::memory_order_acquire);
    if (!recording || recording != item.recording.load(std::memory_order_acquire)) {
      outcome(DisplaySubmissionOutcome::unclosed_list);
      return;
    }
    batch[i] = {&item.submission_proof, recording};
    owners[i] = &item;
  }
  if (!PfdSubmissionProof::batch_allows(batch.data(), count)) {
    for (UINT i = 0; i < count; ++i)
      if (!batch[i].proof->complete(batch[i].generation)) {
        const auto reason = batch[i].proof->refusal();
        r.queue_proof_refusals[static_cast<unsigned>(reason)].fetch_add(1, std::memory_order_relaxed);
        r.queue_last_proof_flags.store(batch[i].proof->diagnostic_flags(batch[i].generation), std::memory_order_relaxed);
        break;
      }
    outcome(DisplaySubmissionOutcome::incomplete_proof);
    return;
  }
  using ShadowMode = Registry::ShadowMode;
  const auto now = GetTickCount64();
  std::array<ShadowMode, MaxDisplaySides> modes{};
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    modes[side] = update_shadow(r, side, now);
  struct FastStateRefresh {
    Registry& r;
    ~FastStateRefresh() { refresh_planner_fast_state(r); }
  } refresh_fast_state{r};
  const auto no_position = count * 2;
  const auto site = [](std::size_t list, bool before) noexcept { return static_cast<UINT>(list * 2 + (before ? 0u : 1u)); };
  std::array<UINT, MaxDisplaySides> positions{};
  positions.fill(no_position);
  std::array<PfdSubmissionProof::Candidate, MaxDisplaySides> selected{};
  std::array<std::uint64_t, MaxDisplaySides> cover_serial{};
  std::array<bool, MaxDisplaySides> carried{};
  unsigned candidates = 0;
  for (UINT i = 0; i < count; ++i) {
    // Slots past used_slots() answer {} to every query below; most lists have none.
    for (std::size_t slot = 0, used = batch[i].proof->used_slots(); slot < used; ++slot) {
      auto exit = batch[i].proof->candidate(slot, batch[i].generation);
      if (!exit)
        exit = batch[i].proof->prefix_candidate(slot, batch[i].generation);
      if (!exit) {
        const auto refusal = batch[i].proof->prefix_refusal(slot, batch[i].generation);
        if (refusal.operation < r.queue_prefix_blockers.size()) {
          const auto target = r.resources.find(reinterpret_cast<ID3D12Resource*>(refusal.key.resource));
          if (target != r.resources.end() && target->second->id == refusal.key.generation && display_item(r, *target->second))
            r.queue_prefix_blockers[refusal.operation].fetch_add(1, std::memory_order_relaxed);
        }
        exit = batch[i].proof->activity_candidate(slot, batch[i].generation);
      }
      if (!exit)
        exit = batch[i].proof->suffix_candidate(slot, batch[i].generation);
      if (!exit)
        continue;
      auto* native = reinterpret_cast<ID3D12Resource*>(exit.key.resource);
      const auto found = r.resources.find(native);
      if (found == r.resources.end() || !found->second->alive || found->second->id != exit.key.generation)
        continue;
      if (!display_item(r, *found->second)) {
        // Tracked non-profile panel textures (e.g. a different-shape placed
        // lower display or an unknown aircraft's panels) still record
        // submission activity so the mark scan pictures them, without counting
        // as profile display exits.
        if (found->second->display_shape)
          found->second->submission_activity.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      ++candidates;
      // A submitted, identity-qualified RT completion is independent of camera
      // demand. Keep this distinct from actual draws and preserve side ordering.
      found->second->submission_activity.fetch_add(1, std::memory_order_relaxed);
    }
  }
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    if (modes[side] == ShadowMode::restoring || !(patches.ready_mask & (1u << side)))
      continue;
    const auto& target = r.selected_resources[side];
    if (!target || !target->alive || !display_item(r, *target))
      continue;
    const PfdSubmissionProof::Key key{reinterpret_cast<std::uint64_t>(target->native), target->id};
    auto overlay = PfdSubmissionProof::batch_overlay(batch.data(), count, key);
    // The instrument is already on the glass from a list that ran before this
    // Execute. Output admission can arm the camera before the next selected
    // write. Copy after this batch only when nothing here touches the display,
    // and only until that content has been covered. A same-batch write still
    // uses the suffix/prefix site above; crossing it would flash the instrument.
    if (!overlay && target->content_serial.load(std::memory_order_acquire) != target->covered_serial.load(std::memory_order_acquire)) {
      if (r.settlement_stale.load(std::memory_order_acquire)) {
        r.carried_refused_stale.fetch_add(1, std::memory_order_relaxed);  // Rows were lost; wait for a fresh Close.
      } else if (const auto state_bits = target->settled_state.load(std::memory_order_acquire);
                 state_bits != Resource::kSettledStateUnknown) {
        overlay = PfdSubmissionProof::carried_overlay(batch.data(), count, key, static_cast<D3D12_RESOURCE_STATES>(state_bits));
        carried[side] = static_cast<bool>(overlay);
      }
    }
    if (overlay) {
      positions[side] = site(overlay.list, overlay.before);
      selected[side] = overlay.candidate;
      cover_serial[side] = target->content_serial.load(std::memory_order_acquire);
    }
  }
  // A requested snapshot reads its texture at the same kind of proven site a
  // display write uses. The texture need not be routed, and no camera patch
  // has to be ready. One copy is planned per replan interval.
  PfdSubmissionProof::Overlay snapshot_overlay;
  auto& snapshot = r.snapshot;
  if (snapshot.buffer && snapshot.target && snapshot.target->alive &&
      r.snapshot_completed.load(std::memory_order_acquire) < (snapshot.serial << 8 | snapshot.plans) && snapshot.plans < 255 &&
      (!snapshot.planned_ms || now - snapshot.planned_ms >= kDisplaySnapshotReplanMs)) {
    const PfdSubmissionProof::Key key{reinterpret_cast<std::uint64_t>(snapshot.target->native), snapshot.target->id};
    snapshot_overlay = PfdSubmissionProof::batch_overlay(batch.data(), count, key);
    if (!snapshot_overlay && !r.settlement_stale.load(std::memory_order_acquire))
      if (const auto state_bits = snapshot.target->settled_state.load(std::memory_order_acquire);
          state_bits != Resource::kSettledStateUnknown)
        snapshot_overlay = PfdSubmissionProof::carried_overlay(batch.data(), count, key, static_cast<D3D12_RESOURCE_STATES>(state_bits));
  }
  // Shadow restores. A side whose camera stopped gets its shadow back before
  // the instrument's first write in this Execute, so that write lands on the
  // panel's own pixels; without one, after this Execute when it leaves the
  // display alone; otherwise after its last write (the camera goes, and the
  // instrument repaints what changes next).
  struct ShadowCopy {
    UINT position = UINT_MAX;
    D3D12_RESOURCE_STATES state{};
  };
  std::array<ShadowCopy, MaxDisplaySides> restores{};
  unsigned restore_count = 0;
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    const auto& shadow = r.shadows[side];
    if (modes[side] != ShadowMode::restoring || !shadow.confirmed || shadow.restore_serial || !shadow.buffer ||
        (shadow.queue && shadow.queue != queue))
      continue;
    const auto& target = *shadow.target;
    const PfdSubmissionProof::Key key{reinterpret_cast<std::uint64_t>(target.native), target.id};
    const auto entry = PfdSubmissionProof::batch_entry(batch.data(), count, key);
    if (entry && entry.insertable) {
      restores[side] = {site(entry.list, true), entry.state};
    } else if (!entry && !r.settlement_stale.load(std::memory_order_acquire)) {
      if (const auto state_bits = target.settled_state.load(std::memory_order_acquire); state_bits != Resource::kSettledStateUnknown)
        if (const auto quiet =
                PfdSubmissionProof::carried_overlay(batch.data(), count, key, static_cast<D3D12_RESOURCE_STATES>(state_bits)))
          restores[side] = {site(quiet.list, false), quiet.candidate.state_after};
    }
    if (restores[side].position == UINT_MAX)
      if (const auto overlay = PfdSubmissionProof::batch_overlay(batch.data(), count, key))
        restores[side] = {site(overlay.list, overlay.before),
                          overlay.before ? overlay.candidate.first_before : overlay.candidate.state_after};
    restore_count += restores[side].position != UINT_MAX;
  }
  // Camera copies need this generation's patches; shadow restores do not.
  const bool patches_ready = patches.generation == generation && patches.profile == r.profile->id;
  const bool copies = std::any_of(positions.begin(), positions.end(), [&](UINT position) { return position != no_position; });
  if (!patches_ready)
    positions.fill(no_position);
  // A list in this Execute that stamped the side itself, before position.
  const auto stamped_before = [&](unsigned side, UINT position) noexcept {
    for (UINT i = 0; i < count && i * 2 < position; ++i)
      if (owners[i]->stamped_sides.load(std::memory_order_relaxed) & (1u << side))
        return true;
    return false;
  };
  // While a side's camera runs on queue copies, the instrument's writes in this
  // Execute land on the last camera copy unless the shadow goes back first.
  // With no camera copy in this Execute, only while the writes leave the
  // display a render target: nothing samples it before a later Execute's
  // copy, which then saves it.
  // A shadow saved on another queue, which an Execute leaving the display
  // alone may host (a carried camera copy), cannot go back here: nothing
  // orders a restore on this queue after that save. Every write here would
  // miss it until the camera stops, and the stop's restore would wait for
  // that queue, so a camera copy on this queue takes it again (below).
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    auto& shadow = r.shadows[side];
    if (modes[side] != ShadowMode::queue || shadow.clean)
      continue;
    const auto& target = *shadow.target;
    const PfdSubmissionProof::Key key{reinterpret_cast<std::uint64_t>(target.native), target.id};
    const auto entry = PfdSubmissionProof::batch_entry(batch.data(), count, key);
    if (!entry)
      continue;
    const bool copied = positions[side] != no_position && selected[side];
    if (copied && site(entry.list, true) >= positions[side])
      continue;
    const auto left = PfdSubmissionProof::batch_after(batch.data(), count, key);
    // Not before a list that may sample the display first: it would show the
    // panel instead of the camera for a frame.
    if (shadow.confirmed && shadow.buffer && shadow.queue == queue && entry.insertable && entry.clean &&
        (copied || (left.known && left.state == D3D12_RESOURCE_STATE_RENDER_TARGET)) &&
        !stamped_before(side, copied ? positions[side] : no_position)) {
      restores[side] = {site(entry.list, true), entry.state};
      ++restore_count;
    } else if (shadow.saved) {
      count_lost_write(r, !shadow.confirmed || !shadow.buffer ? ShadowLostWrite::unconfirmed
                          : shadow.queue != queue             ? ShadowLostWrite::other_queue
                          : !entry.insertable                 ? ShadowLostWrite::not_insertable
                          : !entry.clean                      ? ShadowLostWrite::sampled
                          : !copied && !(left.known && left.state == D3D12_RESOURCE_STATE_RENDER_TARGET)
                              ? (patches_ready ? ShadowLostWrite::no_copy : ShadowLostWrite::unready)
                              : ShadowLostWrite::stamped);
      if (shadow.queue != queue) {
        if (shadow.retake_queue != queue) {
          shadow.retake_queue = queue;
          shadow.retake_ms = now;
        }
        shadow.retake_seen_ms = now;
      }
    }
  }
  if (!candidates && !snapshot_overlay && !restore_count && !copies) {
    outcome(DisplaySubmissionOutcome::no_display_exit);
    return;
  }
  if (!patches_ready && !snapshot_overlay && !restore_count) {
    outcome(DisplaySubmissionOutcome::patch_not_ready);
    return;
  }
  plan.device_key = r.key;
  plan.generation = generation;
  plan.current_generation = &r.queue_patch_generation;
  auto empty_reason = DisplaySubmissionOutcome::no_selected_exit;
  // Insertions must be in batch order. At one site a restore comes first and a
  // snapshot follows the display write, so it shows what the pilots see.
  struct Insertion {
    UINT position = 0;
    unsigned rank = 0, side = 0;  // Rank: 0 restore, 1 camera copy, 2 snapshot.
  };
  std::array<Insertion, engine_hook::queue_submit::kMaximumInsertions> order{};
  unsigned planned = 0;
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    if (restores[side].position != UINT_MAX)
      order[planned++] = {restores[side].position, 0, side};
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    if (positions[side] != no_position && selected[side])
      order[planned++] = {positions[side], 1, side};
  if (snapshot_overlay && planned < order.size())
    order[planned++] = {site(snapshot_overlay.list, snapshot_overlay.before), 2, 0};
  std::stable_sort(order.begin(), order.begin() + planned, [](const Insertion& a, const Insertion& b) {
    return a.position != b.position ? a.position < b.position : a.rank < b.rank;
  });
  std::array<UINT, MaxDisplaySides> restore_items{};
  restore_items.fill(SceneCaptureManager::DisplaySubmissionPlan::NoItem);
  for (unsigned n = 0; n < planned && plan.count < plan.items.size(); ++n) {
    const auto [position, rank, side] = order[n];
    if (rank == 0) {
      auto& shadow = r.shadows[side];
      const auto& target = shadow.target;
      if (!target || !target->alive || !shadow.buffer)
        continue;
      auto& item = plan.items[plan.count];
      item = {};
      item.after_list = position / 2;
      item.before = position % 2 == 0;
      item.copy = {target->native,
                   shadow.buffer,
                   shadow.footprint,
                   restores[side].state,
                   static_cast<UINT>(shadow.area.left),
                   static_cast<UINT>(shadow.area.top),
                   static_cast<UINT>(shadow.area.right - shadow.area.left),
                   static_cast<UINT>(shadow.area.bottom - shadow.area.top)};
      item.copy.shadow_source = true;
      item.copy.completed = &r.shadow_completed[side];
      item.copy.dropped = &r.shadow_dropped[side];
      item.copy.drop_sources = r.shadow_drop_sources.data();
      item.copy.completed_value = ++shadow.serial;
      if (modes[side] == ShadowMode::restoring) {
        shadow.restore_serial = shadow.serial;
        shadow.planned_ms = now;
        // The panel shows again: a camera that starts before the instrument's
        // next write needs its own copy, not the one the restore replaced.
        target->covered_serial.store(target->content_serial.load(std::memory_order_acquire) - 1, std::memory_order_release);
        r.shadow_restores.fetch_add(1, std::memory_order_relaxed);
      } else {
        r.shadow_entry_restores.fetch_add(1, std::memory_order_relaxed);
      }
      item.copy.target->AddRef();
      item.copy.source->AddRef();
      shadow.clean = true;
      restore_items[side] = plan.count++;
      continue;
    }
    if (rank == 2) {
      auto& item = plan.items[plan.count++];
      item = {};
      item.after_list = static_cast<UINT>(snapshot_overlay.list);
      item.before = snapshot_overlay.before;
      const auto& desc = snapshot.target->desc;
      item.copy = {snapshot.target->native,
                   snapshot.buffer,
                   snapshot.footprint,
                   item.before ? snapshot_overlay.candidate.first_before : snapshot_overlay.candidate.state_after,
                   0,
                   0,
                   static_cast<UINT>(desc.Width),
                   desc.Height,
                   true,
                   &r.snapshot_completed,
                   snapshot.serial << 8 | (snapshot.plans + 1)};
      item.copy.target->AddRef();
      item.copy.source->AddRef();
      snapshot.planned_ms = now ? now : 1;
      ++snapshot.plans;
      r.snapshot_plans.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const auto& target = r.selected_resources[side];
    const auto& patch = patches.sides[side];
    if (!target || !target->alive || !patch.buffer || !display_item(r, *target)) {
      empty_reason = DisplaySubmissionOutcome::unavailable_target;
      continue;
    }
    if (patch.calibration && !r.calibration_budget.try_acquire(0, GetTickCount64())) {
      empty_reason = DisplaySubmissionOutcome::calibration_budget;
      continue;
    }
    auto& item = plan.items[plan.count++];
    item = {};
    item.after_list = position / 2;
    item.before = position % 2 == 0;
    item.copy = {target->native,
                 patch.buffer,
                 patch.footprint,
                 item.before ? selected[side].first_before : selected[side].state_after,
                 static_cast<UINT>(patch.destination.left),
                 static_cast<UINT>(patch.destination.top),
                 static_cast<UINT>(patch.destination.right - patch.destination.left),
                 static_cast<UINT>(patch.destination.bottom - patch.destination.top)};
    item.copy.target->AddRef();
    item.copy.source->AddRef();
    // The panel's pixels under this copy go into the shadow first, when
    // nothing since the last restore (or the start) put the camera there.
    // With nothing saved yet, the area is taken as it is (a baseline): where
    // it still holds an earlier camera picture, putting that back later shows
    // what leaving the display alone would, and the instrument's next writes
    // over it are followed as usual. Waiting instead would keep this
    // display's shadow off for good.
    auto& shadow = r.shadows[side];
    // Taking the shadow again on the queue the instrument writes on needs
    // every shadow copy planned on the old queue complete: none may still
    // read or write the buffer this save fills.
    const bool retake = modes[side] == ShadowMode::queue && shadow.saved && shadow.confirmed && shadow.queue != queue &&
                        shadow.retake_queue == queue && r.shadow_completed[side].load(std::memory_order_acquire) >= shadow.serial;
    if (modes[side] == ShadowMode::queue && (shadow.clean || !shadow.saved || retake) && shadow.buffer && shadow.target == target &&
        same_rect(shadow.area, patch.destination) && (!shadow.queue || shadow.queue == queue || retake) &&
        !stamped_before(side, position)) {
      if (!shadow.clean)
        r.shadow_baselines.fetch_add(1, std::memory_order_relaxed);
      item.copy.save = shadow.buffer;
      item.copy.save_footprint = shadow.footprint;
      item.copy.save->AddRef();
      item.copy.completed = &r.shadow_completed[side];
      item.copy.dropped = &r.shadow_dropped[side];
      item.copy.drop_sources = r.shadow_drop_sources.data();
      item.copy.completed_value = ++shadow.serial;
      item.save_after = restore_items[side];
      if (!shadow.saved || retake) {
        shadow.first_save_serial = shadow.serial;
        shadow.planned_ms = now;
        shadow.confirmed = false;
      }
      shadow.saved = true;
      shadow.queue = queue;
      if (retake)
        shadow.retake_queue = nullptr;  // A save on the old queue leaves the misses here pending.
      r.shadow_saves.fetch_add(1, std::memory_order_relaxed);
    }
    if (modes[side] == ShadowMode::queue || modes[side] == ShadowMode::direct) {
      shadow.clean = false;
      mark_dirty(shadow, *target);
    }
    if (cover_serial[side])
      target->covered_serial.store(cover_serial[side], std::memory_order_release);
    if (carried[side])
      r.carried_covers.fetch_add(1, std::memory_order_relaxed);
  }
  if (plan.count)
    r.queue_patch_plans.fetch_add(1, std::memory_order_relaxed);
  outcome(plan.count ? DisplaySubmissionOutcome::planned : empty_reason);
}
// The failure code names why the queue hook refused, so a report's
// "Hook failures: last_error=" line tells the cases apart.
const char* queue_registration_error(queue_hook::Status status) noexcept {
  switch (status) {
    case queue_hook::Status::slot_changed:
      return "queue_registration_failed:slot_changed";
    case queue_hook::Status::queue_limit:
      return "queue_registration_failed:queue_limit";
    case queue_hook::Status::different_vtable:
      return "queue_registration_failed:different_vtable";
    case queue_hook::Status::invalid_queue_memory:
    case queue_hook::Status::invalid_slot_memory:
      return "queue_registration_failed:invalid_memory";
    case queue_hook::Status::protection_change_failed:
    case queue_hook::Status::protection_restore_failed:
      return "queue_registration_failed:protection";
    default:
      return "queue_registration_failed";
  }
}
void unknown_queue(ID3D12CommandQueue* queue) noexcept {
  if (owned_depth || !registry().ready || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
    return;
  const OwnedWork guard;
  if (!same_native_device(queue, registry().device)) {
    error("queue_device_mismatch");
    return;
  }
  auto status = queue_hook::Status::registered;
  if (!runtime::init_queue(registry().key, queue, &status))
    error(queue_registration_error(status));
}
std::array<NativeSlot, 10> creations;
constexpr std::array<unsigned, 10> CreationSlots{27, 29, 30, 53, 55, 69, 70, 76, 77, 78};
constexpr std::array<unsigned, 10> StateArgs{3, 3, 1, 3, 1, 3, 3, 3, 3, 1};
source_state::Model model(D3D12_RESOURCE_STATES s) {
  return s == D3D12_RESOURCE_STATE_RENDER_TARGET ? source_state::Model::legacy_rt : source_state::Model::unknown;
}
source_state::Model model(D3D12_BARRIER_LAYOUT s) {
  return s == D3D12_BARRIER_LAYOUT_RENDER_TARGET ? source_state::Model::enhanced_rt : source_state::Model::unknown;
}
template <unsigned I, class Signature>
struct Creation;
template <unsigned I, class C, class... Args>
struct Creation<I, HRESULT (STDMETHODCALLTYPE C::*)(Args...)> {
  using F = HRESULT(STDMETHODCALLTYPE*)(C*, Args...);
  static HRESULT STDMETHODCALLTYPE call(C* self, Args... args) noexcept {
    if (owned_depth != 0)
      return creations[I].forward<F>()(self, args...);
    const hook_timing::Scope timing(hook_timing::device);
    const OwnedWork guard;
    const auto hr = hook_timing::forward(creations[I].forward<F>(), self, args...);
    if (SUCCEEDED(hr)) {
      const auto tuple = std::forward_as_tuple(args...);
      auto** out = std::get<sizeof...(Args) - 1>(tuple);
      if (out && *out)
        observe_safely([&] {
          observe_resource(reinterpret_cast<ID3D12Device*>(self), static_cast<IUnknown*>(*out), model(std::get<StateArgs[I]>(tuple)), true);
          fog::created(static_cast<IUnknown*>(*out));
        });
    }
    return hr;
  }
};
const std::array<void*, 10> CreationWrappers{
    reinterpret_cast<void*>(&Creation<0, decltype(&ID3D12Device::CreateCommittedResource)>::call),
    reinterpret_cast<void*>(&Creation<1, decltype(&ID3D12Device::CreatePlacedResource)>::call),
    reinterpret_cast<void*>(&Creation<2, decltype(&ID3D12Device::CreateReservedResource)>::call),
    reinterpret_cast<void*>(&Creation<3, decltype(&ID3D12Device4::CreateCommittedResource1)>::call),
    reinterpret_cast<void*>(&Creation<4, decltype(&ID3D12Device4::CreateReservedResource1)>::call),
    reinterpret_cast<void*>(&Creation<5, decltype(&ID3D12Device8::CreateCommittedResource2)>::call),
    reinterpret_cast<void*>(&Creation<6, decltype(&ID3D12Device8::CreatePlacedResource1)>::call),
    reinterpret_cast<void*>(&Creation<7, decltype(&ID3D12Device10::CreateCommittedResource3)>::call),
    reinterpret_cast<void*>(&Creation<8, decltype(&ID3D12Device10::CreatePlacedResource2)>::call),
    reinterpret_cast<void*>(&Creation<9, decltype(&ID3D12Device10::CreateReservedResource2)>::call)};

NativeSlot root_creation, rtv_creation, dsv_creation, descriptor_copy, descriptor_copy_simple, create_list, create_list1;
HRESULT STDMETHODCALLTYPE root_create(ID3D12Device* device, UINT node, const void* blob, SIZE_T bytes, REFIID iid, void** out) noexcept {
  using F = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
  if (owned_depth != 0)
    return root_creation.forward<F>()(device, node, blob, bytes, iid, out);
  const hook_timing::Scope timing(hook_timing::device);
  const bool observe = registry().ready && same_device(device);
  const OwnedWork guard;
  const auto hr = hook_timing::forward(root_creation.forward<F>(), device, node, blob, bytes, iid, out);
  if (observe && SUCCEEDED(hr) && out && *out)
    observe_safely([&] {
      ID3D12RootSignature* native{};
      if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&native)))) {
        auto item = std::make_shared<Root>();
        item->layout = native_root_layout(blob, bytes);
        auto& r = registry();
        bool contended = false;
        {
          const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
          contended = !lock;
          if (lock && r.roots.size() < 16384 && r.next_id != UINT64_MAX) {
            item->id = ++r.next_id;
            r.roots[native] = item;
          }
        }
        // A root missed here is learned on its first SetGraphicsRootSignature.
        if (!contended && (!item->id || !attach(native, item)))
          error("root_lifetime_registration_failed");
        native->Release();
      }
    });
  return hr;
}
void STDMETHODCALLTYPE rtv_create(ID3D12Device* device,
                                  ID3D12Resource* native,
                                  const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept {
  using F = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
  if (owned_depth != 0)
    return rtv_creation.forward<F>()(device, native, desc, handle);
  const hook_timing::Scope timing(hook_timing::device);
  hook_timing::forward(rtv_creation.forward<F>(), device, native, desc, handle);
  if (!registry().ready || !same_device(device))
    return;
  const OwnedWork guard;
  observe_safely([&] {
    if (native && !resource(native))
      observe_resource(device, native, source_state::Model::unknown);
    auto item = resource(native);
    auto& r = registry();
    View view;
    if (item && (!desc || desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)) {
      view = {item, desc ? desc->Format : item->desc.Format, desc ? desc->Texture2D.MipSlice : 0};
    }
    const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
    if (!lock) {
      r.views_stale.store(true, std::memory_order_release);  // handle may still map an older view.
      return;
    }
    replace_view(r, handle.ptr, view);
    maybe_stop_live_backfill(r);
  });
}
void STDMETHODCALLTYPE dsv_create(ID3D12Device* device,
                                  ID3D12Resource* native,
                                  const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept {
  using F = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
  if (owned_depth != 0)
    return dsv_creation.forward<F>()(device, native, desc, handle);
  const hook_timing::Scope timing(hook_timing::device);
  hook_timing::forward(dsv_creation.forward<F>(), device, native, desc, handle);
  if (!registry().ready || !same_device(device))
    return;
  observe_safely([&] {
    DXGI_FORMAT format = desc ? desc->Format : native ? native->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
    auto& r = registry();
    const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
    if (!lock) {
      r.views_stale.store(true, std::memory_order_release);
      return;
    }
    if (r.dsvs.size() < 16384)
      r.dsvs[handle.ptr] = format;
  });
}
// Called with the registry held by descriptors(); descriptors_simple takes it here.
void copy_descriptors_locked(Registry& r,
                             UINT count,
                             D3D12_CPU_DESCRIPTOR_HANDLE dest,
                             D3D12_CPU_DESCRIPTOR_HANDLE src,
                             D3D12_DESCRIPTOR_HEAP_TYPE type) {
  if (count > 65536) {
    clear_views(r);
    error("descriptor_copy_capacity");
    return;
  }
  const UINT stride = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? r.rtv_stride : r.dsv_stride;
  for (UINT i = 0; i < count; ++i) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
      const auto found = r.rtvs.find(src.ptr);
      replace_view(r, dest.ptr, found != r.rtvs.end() ? found->second : View{});
    } else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
      const auto found = r.dsvs.find(src.ptr);
      if (found != r.dsvs.end() && r.dsvs.size() < 16384)
        r.dsvs[dest.ptr] = found->second;
      else
        r.dsvs.erase(dest.ptr);
    }
    src.ptr += stride;
    dest.ptr += stride;
  }
}
// Only RTV and DSV copies carry views the registry tracks. The simulator's
// shader-visible staging copies (CBV/SRV/UAV and samplers) arrive about four
// million times a second across its worker threads (2026-09-28 CPU profile:
// ~35-55 ms/s of hook self time), so the hooks below send them straight to the
// original: a compare and a tail jump, with no timing scope, thread state or
// saved registers. Tracked copies take the out-of-line paths.
constexpr bool tracked_descriptor_type(D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept {
  return type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
}
using CopyDescriptorsSimple = void(
    STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE) noexcept;
using CopyDescriptors = void(STDMETHODCALLTYPE*)(ID3D12Device*,
                                                 UINT,
                                                 const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                                 const UINT*,
                                                 UINT,
                                                 const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                                 const UINT*,
                                                 D3D12_DESCRIPTOR_HEAP_TYPE) noexcept;
[[gnu::noinline]] void track_descriptors_simple(ID3D12Device* device,
                                                UINT count,
                                                D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                D3D12_CPU_DESCRIPTOR_HANDLE src,
                                                D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept {
  const hook_timing::Scope timing(hook_timing::device);
  hook_timing::forward(descriptor_copy_simple.forward<CopyDescriptorsSimple>(), device, count, dest, src, type);
  if (!owned_depth && registry().ready && same_device(device))
    observe_safely([&] {
      auto& r = registry();
      const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
      if (!lock) {
        r.views_stale.store(true, std::memory_order_release);
        return;
      }
      copy_descriptors_locked(r, count, dest, src, type);
    });
}
void STDMETHODCALLTYPE descriptors_simple(ID3D12Device* device,
                                          UINT count,
                                          D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                          D3D12_CPU_DESCRIPTOR_HANDLE src,
                                          D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept {
  if (!tracked_descriptor_type(type) || owned_depth != 0)
    return descriptor_copy_simple.forward<CopyDescriptorsSimple>()(device, count, dest, src, type);
  track_descriptors_simple(device, count, dest, src, type);
}
[[gnu::noinline]] void track_descriptors(ID3D12Device* device,
                                         UINT nd,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* dest,
                                         const UINT* ds,
                                         UINT ns,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                         const UINT* ss,
                                         D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept {
  const hook_timing::Scope timing(hook_timing::device);
  hook_timing::forward(descriptor_copy.forward<CopyDescriptors>(), device, nd, dest, ds, ns, src, ss, type);
  if (owned_depth || !registry().ready || !same_device(device))
    return;
  observe_safely([&] {
    auto& r = registry();
    const RegistryLock lock(r, wait_budget::lifecycle_us, ContentionSite::registry_creation);
    if (!lock) {
      r.views_stale.store(true, std::memory_order_release);
      return;
    }
    if (nd > 4096 || ns > 4096 || !dest || !src) {
      clear_views(r);
      r.dsvs.clear();
      error("descriptor_ranges_refused");
      return;
    }
    const UINT stride = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? r.rtv_stride : r.dsv_stride;
    UINT di = 0, si = 0, dp = 0, sp = 0, total = 0;
    while (di < nd && si < ns) {
      const UINT dcount = ds ? ds[di] : 1, scount = ss ? ss[si] : 1;
      if (dp == dcount) {
        ++di;
        dp = 0;
        continue;
      }
      if (sp == scount) {
        ++si;
        sp = 0;
        continue;
      }
      const UINT n = std::min(dcount - dp, scount - sp);
      if (n > 65536 - total) {
        clear_views(r);
        r.dsvs.clear();
        error("descriptor_ranges_overflow");
        return;
      }
      copy_descriptors_locked(r, n, {dest[di].ptr + SIZE_T{dp} * stride}, {src[si].ptr + SIZE_T{sp} * stride}, type);
      dp += n;
      sp += n;
      total += n;
    }
  });
}
void STDMETHODCALLTYPE descriptors(ID3D12Device* device,
                                   UINT nd,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* dest,
                                   const UINT* ds,
                                   UINT ns,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                   const UINT* ss,
                                   D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept {
  if (!tracked_descriptor_type(type) || owned_depth != 0)
    return descriptor_copy.forward<CopyDescriptors>()(device, nd, dest, ds, ns, src, ss, type);
  track_descriptors(device, nd, dest, ds, ns, src, ss, type);
}
HRESULT STDMETHODCALLTYPE list_create(ID3D12Device* device,
                                      UINT node,
                                      D3D12_COMMAND_LIST_TYPE type,
                                      ID3D12CommandAllocator* allocator,
                                      ID3D12PipelineState* pso,
                                      REFIID iid,
                                      void** out) noexcept {
  using F = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID,
                                        void**);
  if (owned_depth != 0)
    return create_list.forward<F>()(device, node, type, allocator, pso, iid, out);
  const hook_timing::Scope timing(hook_timing::device);
  const OwnedWork guard;
  const auto hr = hook_timing::forward(create_list.forward<F>(), device, node, type, allocator, pso, iid, out);
  if (SUCCEEDED(hr) && out && *out && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
    ID3D12GraphicsCommandList* native{};
    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&native)))) {
      observe_safely([&] {
        if (auto item = ensure_list(native, true))
          item->graphics.bind_pipeline(pso);
      });
      native->Release();
    }
  }
  return hr;
}
HRESULT STDMETHODCALLTYPE list_create1(ID3D12Device4* device,
                                       UINT node,
                                       D3D12_COMMAND_LIST_TYPE type,
                                       D3D12_COMMAND_LIST_FLAGS flags,
                                       REFIID iid,
                                       void** out) noexcept {
  using F = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
  if (owned_depth != 0)
    return create_list1.forward<F>()(device, node, type, flags, iid, out);
  const hook_timing::Scope timing(hook_timing::device);
  const OwnedWork guard;
  const auto hr = hook_timing::forward(create_list1.forward<F>(), device, node, type, flags, iid, out);
  if (SUCCEEDED(hr) && out && *out && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
    ID3D12GraphicsCommandList* native{};
    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&native)))) {
      observe_safely([&] { ensure_list(native); });
      native->Release();  // CreateCommandList1 creates a closed list; actual Reset admits it.
    }
  }
  return hr;
}
NativeSlot list_reset, list_close;
// The captured forward must be a native runtime endpoint: no downstream
// add-on may append instrument draws after we deliberately leave our state set.
bool native_close_endpoint(const void* address) noexcept {
  HMODULE owner{};
  if (!image_region(address, true) ||
      !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(address), &owner))
    return false;
  return owner == GetModuleHandleW(L"D3D12Core.dll") || owner == GetModuleHandleW(L"d3d12.dll") ||
         owner == GetModuleHandleW(L"D3D12SDKLayers.dll");
}
// Names the module behind a hook or forward address without changing the proof
// above. Location separates a system DLL from a same-named injector DLL, such
// as an application-folder dxgi.dll.
void describe_endpoint(const void* address, char* module_out, std::size_t module_size, const char*& location_out) noexcept {
  if (!module_out || !module_size)
    return;
  HMODULE owner{};
  if (!image_region(address, true) ||
      !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(address), &owner)) {
    std::snprintf(module_out, module_size, "%s", "none");
    location_out = "non_image";
    return;
  }
  // Long-path aware: an add-on DLL can live deeper than MAX_PATH. Heap, not
  // stack, and nothrow under noexcept; the Windows path limit bounds it.
  constexpr DWORD path_capacity = 32768;
  const std::unique_ptr<wchar_t[]> path(new (std::nothrow) wchar_t[path_capacity]);
  wchar_t system[MAX_PATH]{};
  const DWORD length = path ? GetModuleFileNameW(owner, path.get(), path_capacity) : 0;
  if (!length || length >= path_capacity) {
    std::snprintf(module_out, module_size, "%s", "unknown");
    return;
  }
  const wchar_t* slash = std::wcsrchr(path.get(), L'\\');
  const wchar_t* name = slash ? slash + 1 : path.get();
  std::snprintf(module_out, module_size, "%ls", name);
  const UINT system_length = GetSystemDirectoryW(system, MAX_PATH);
  const auto directory_length = static_cast<std::size_t>(name - path.get());
  location_out =
      system_length && system_length < MAX_PATH && directory_length == system_length + 1u &&
              CompareStringOrdinal(path.get(), static_cast<int>(system_length), system, static_cast<int>(system_length), TRUE) == CSTR_EQUAL
          ? "system"
          : "other";
}
void describe_close_endpoint(Registry& r, const void* address) noexcept {
  describe_endpoint(address, r.close_endpoint_module, sizeof(r.close_endpoint_module), r.close_endpoint_location);
}
// Remember the state a display list actually left, including while the camera
// is still off. Arming later can copy on a quiet Execute without waiting for
// the next instrument write, and without guessing a state this list abandoned.
void remember_display_settlement(List& item) noexcept {
  const auto generation = item.recording.load(std::memory_order_acquire);
  PfdSubmissionProof::Settlement rows[PfdSubmissionProof::maximum_resources]{};
  const auto count = item.submission_proof.settlements(generation, rows, static_cast<UINT>(std::size(rows)));
  if (!count)
    return;
  auto& r = registry();
  // Close-time bookkeeping on a simulator thread: bounded like the rest of the
  // Close path. A skipped settlement is not lost and invalidates nothing: the
  // rows go into the ring and the next lock holder replays them in Close
  // order, before any Execute can plan a carried cover from settled_state.
  const RegistryLock lock(r, wait_budget::close_us, ContentionSite::registry_close);
  if (!lock) {
    r.settlement_skips.fetch_add(1, std::memory_order_relaxed);
    for (UINT i = 0; i < count; ++i)
      r.deferred_settlements.push({rows[i]});  // Overflow is remembered by the ring and handled at the drain.
    return;
  }
  drain_deferred_settlements(r);
  for (UINT i = 0; i < count; ++i)
    apply_settlement(r, rows[i]);
}
HRESULT STDMETHODCALLTYPE close(ID3D12GraphicsCommandList* native) noexcept {
  using F = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
  const hook_timing::Scope timing(hook_timing::close);
  if (!owned_depth && registry().ready) {
    const OwnedWork guard;
    registry().frame_pulse.fetch_add(1, std::memory_order_relaxed);
    if (registry().live_backfill.load(std::memory_order_relaxed))
      clear_live_bind(native);
    observe_safely([&] {
      if (auto* item = find_list_raw(native); item && item->ready && !item->closing) {
        item->closing = true;
        stage_pfd(*item, item->id);
        drain_pfds(*item, item->id, true);
        // Success or failure, no second Close may append another stamp. The
        // capture manager retains submission/reexecution leases independently.
        item->pfd_dirty = false;
        clear_pending_pfds(*item);
        item->ready = false;
        item->graphics.invalidate("native_recording_closed");
      }
    });
  }
  const auto result = hook_timing::forward(list_close.forward<F>(), native);
  if (!owned_depth && registry().ready) {
    const OwnedWork guard;
    if (auto* item = find_list_raw(native)) {
      item->submission_proof.close(item->recording, SUCCEEDED(result));
      item->closed_recording.store(SUCCEEDED(result) ? item->recording.load() : 0, std::memory_order_release);
      if (SUCCEEDED(result))
        remember_display_settlement(*item);
    }
  }
  return result;
}
HRESULT STDMETHODCALLTYPE reset(ID3D12GraphicsCommandList* native, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) noexcept {
  using F = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
  if (owned_depth)
    return list_reset.forward<F>()(native, allocator, pso);
  const hook_timing::Scope timing(hook_timing::reset);
  const OwnedWork guard;
  const auto observation_epoch = registry().observation_epoch.load(std::memory_order_acquire);
  std::shared_ptr<List> admitted;
  List* item = nullptr;
  observe_safely([&] {
    item = find_list_raw(native);
    if (!item && !lookup_contended) {
      admitted = ensure_list(native);
      item = admitted.get();
    }
  });
  if (item)
    item->closed_recording.store(0, std::memory_order_release);
  const auto hr = hook_timing::forward(list_reset.forward<F>(), native, allocator, pso);
  if (!item)
    return hr;
  {
    item->pfd_dirty = false;
    clear_pending_pfds(*item);
    item->stamped_sides.store(0, std::memory_order_relaxed);
    clear_cloud_views(*item);
    clear_raw_om(*item);
    clear_targets(*item);
    item->depth = DXGI_FORMAT_UNKNOWN;
    item->depth_known = true;
    item->ready = hr == S_OK && item->recording < UINT64_MAX;
    item->queries.reset(item->ready);
    item->copy_proof.reset(item->ready);
    item->raw_om_known = item->ready;
    if (item->ready) {
      item->closing = false;
      item->graphics.reset(++item->recording, true);
      item->submission_proof.reset(item->recording, true);
      item->graphics.bind_pipeline(pso);
    } else {
      item->submission_proof.invalidate();
      item->graphics.invalidate("native_reset_failed");
    }
    // Qualify the PFD-state proof last, without observation_mutex: a reader
    // that sees this epoch sees the state reset above. Epochs only increase,
    // qualify by equality (recording_observed) or against the session floor,
    // and their writers touch no List. A transition after the recheck below
    // leaves a stale epoch that never matches a later one: the recording is
    // unobserved until its next Reset, as if the transition had followed this
    // Reset. An even (idle) epoch never qualifies. Source state remains
    // continuously observed separately.
    item->observation_epoch.store(observation_epoch == registry().observation_epoch.load(std::memory_order_acquire) ? observation_epoch : 0,
                                  std::memory_order_release);
  }
  // Boundary identity and capture-manager retirement take their own locks (the
  // manager none for a list its last Reset left clean) and do not depend on
  // demand.
  if (item->ready) {
#ifdef TAXI_METADATA_BATCH_VALIDATION
    if (!bypass_known_list_cache)
#endif
    {
      if (admitted)
        known_lists.refresh(admitted);
      else if (!known_lists.refresh_raw(item))
        if (auto owned = find_list(native))
          known_lists.refresh(owned);
    }
    if (registry().live_backfill.load(std::memory_order_relaxed))
      registry().live_bind.clear(native);
    boundary::successful_reset(native, item->id);
    item->manager_slot = runtime::manager().successful_reset(native, item->id, item->manager_slot);
  } else {
    boundary::reset_failed(native, item->id);
  }
  return hr;
}
struct Pipeline {
  static void apply(List& l, ID3D12PipelineState* p) { l.graphics.bind_pipeline(p); }
};
struct PipelineStateObject {
  static void apply(List& l, ID3D12StateObject*) { l.graphics.invalidate("state_object_binding_not_restorable"); }
};
struct ClearState {
  static void apply(List& l, ID3D12PipelineState* p) {
    ++registry().clear_states;
    l.copy_proof.clear_state();
    // ClearState unbinds the targets and graphics arguments immediately. A
    // deferred stamp must not reuse the pre-clear bindings at the next target
    // switch, nor restore the old pipeline over the caller's supplied PSO.
    l.pfd_dirty = false;
    clear_pending_pfds(l);
    if (l.cloud_scene.resource)
      l.cloud_scene = {};
    clear_raw_om(l);
    l.raw_om_known = l.ready;
    l.pfd_transition = false;
    clear_targets(l);
    l.depth = DXGI_FORMAT_UNKNOWN;
    l.depth_known = true;
    l.graphics.reset(l.recording, l.ready);
    l.graphics.bind_pipeline(p);
    if (registry().live_backfill.load(std::memory_order_relaxed))
      registry().live_bind.clear(l.native);
    // This is still the same recording. Keep boundary/capture invalidations,
    // render-pass scope and readiness; only an actual Reset can renew them.
  }
};
struct Heaps {
  static void apply(List& l, UINT n, ID3D12DescriptorHeap* const* p) { l.graphics.descriptor_heaps(n, p); }
};
// Every recording thread binds the same few root signatures. A per-thread cache
// of live registrations avoids the registry lock on each bind. Roots are only
// erased from the registry after they retire, and a retired entry is never used.
struct KnownRootCache {
  struct Entry {
    ID3D12RootSignature* native{};
    std::shared_ptr<Root> item;
  };
  std::array<Entry, 8> entries{};
  unsigned next{};
  const Root* find(ID3D12RootSignature* native) noexcept {
    for (auto& entry : entries)
      if (entry.native == native) {
        if (entry.item && entry.item->alive.load(std::memory_order_acquire))
          return entry.item.get();
        entry = {};
      }
    return nullptr;
  }
  void remember(ID3D12RootSignature* native, const std::shared_ptr<Root>& item) noexcept {
    entries[next++ % entries.size()] = {native, item};
  }
};
thread_local KnownRootCache known_roots;
struct GraphicsRoot {
  static void apply(List& l, ID3D12RootSignature* p) {
    if (p)
      if (const auto* cached = known_roots.find(p)) {
        l.graphics.bind_observed_root(p, cached->id);
        return;
      }
    auto& r = registry();
    const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
    if (!lock) {
      l.graphics.bind_observed_root(nullptr, 0);  // Incomplete state refuses the stamp.
      return;
    }
    auto it = r.roots.find(p);
    if (p && (it == r.roots.end() || !it->second->alive) && r.roots.size() < 16384 && r.next_id != UINT64_MAX &&
        same_native_device(p, r.device)) {
      auto item = std::make_shared<Root>();
      item->id = ++r.next_id;
      r.roots[p] = item;
      if (!attach(p, item)) {
        item->retire();
        error("existing_root_lifetime_registration_failed");
      }
      it = r.roots.find(p);
    }
    if (it != r.roots.end() && it->second->alive) {
      l.graphics.bind_observed_root(p, it->second->id);
      known_roots.remember(p, it->second);
    } else {
      l.graphics.bind_observed_root(nullptr, 0);
    }
  }
};
struct Table {
  static void apply(List& l, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { l.graphics.table(i, h.ptr); }
};
struct Constant {
  static void apply(List& l, UINT i, UINT v, UINT offset) { l.graphics.constants(i, offset, 1, &v); }
};
struct Constants {
  static void apply(List& l, UINT i, UINT n, const void* p, UINT offset) { l.graphics.constants(i, offset, n, p); }
};
template <PfdRootKind Kind>
struct Address {
  static void apply(List& l, UINT i, D3D12_GPU_VIRTUAL_ADDRESS p) { l.graphics.descriptor(i, Kind, p); }
};
struct Topology {
  static void apply(List& l, D3D12_PRIMITIVE_TOPOLOGY t) { l.graphics.topology(t); }
};
struct Viewports {
  static void apply(List& l, UINT n, const D3D12_VIEWPORT* p) { l.graphics.viewports(0, n, p); }
};
struct Scissors {
  static void apply(List& l, UINT n, const D3D12_RECT* p) { l.graphics.scissors(0, n, p); }
};
struct Targets {
  static void record(List& l,
                     UINT count,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                     BOOL contiguous,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* depth,
                     bool snapshots) {
    auto& r = registry();
    l.pfd_dirty = false;
    l.pfd_transition = false;
    clear_targets(l);
    l.depth = DXGI_FORMAT_UNKNOWN;
    l.depth_known = depth == nullptr;
    l.raw_om_known = false;
    clear_raw_om(l);
    l.raw_has_dsv = depth != nullptr;
    // Only tracked views give a binding draw activity, source effects or a PFD
    // draw, and rtv_filter proves none of the bound handles maps one. For
    // handles that hit rtv_filter, the sharded rtv_index resolves them without
    // taking the global registry lock unless the binding is contended or
    // touches a display/selected target on an observed recording (which still
    // needs r.mutex for DSV lookup, routes, and descriptor snapshots).
    const bool pending = std::any_of(l.pending_rt.begin(), l.pending_rt.end(), [](bool side) { return side; });
    const bool observed = recording_observed(l);
    if ((!observed || !pending) && !r.live_backfill.load(std::memory_order_relaxed) && !r.views_stale.load(std::memory_order_acquire) &&
        count <= 8 && (!count || handles) && !(contiguous && count && handles[0].ptr > SIZE_MAX - SIZE_T{count - 1} * r.rtv_stride)) {
      std::array<SIZE_T, 8> fast_handles{};
      std::array<bool, 8> candidate{};
      bool null_handle = false;
      bool tracked = false;
      for (UINT i = 0; i < count; ++i) {
        const auto handle = contiguous ? handles[0].ptr + SIZE_T{i} * r.rtv_stride : handles[i].ptr;
        if (!handle) {
          null_handle = true;
          break;
        }
        fast_handles[i] = handle;
        if (r.may_track_rtv(handle)) {
          candidate[i] = true;
          tracked = true;
        }
      }
      if (!null_handle && !tracked) {
        l.count = count;
        return;
      }
      if (!null_handle && tracked) {
        std::array<View, 8> resolved{};
        bool resolved_ok = true;
        bool has_any = false;
        for (UINT i = 0; i < count && resolved_ok; ++i) {
          if (!candidate[i])
            continue;
          const auto status = r.rtv_index.find(fast_handles[i], resolved[i]);
          if (status == RtvIndex::Lookup::contended) {
            resolved_ok = false;
            break;
          }
          if (status == RtvIndex::Lookup::hit && resolved[i].resource) {
            has_any = true;
            if (observed && (resolved[i].resource->display_shape || maybe_selected(resolved[i].resource->native)))
              resolved_ok = false;
          }
        }
        if (resolved_ok && !r.views_stale.load(std::memory_order_acquire)) {
          if (has_any) {
            for (UINT i = 0; i < count; ++i)
              if (resolved[i].resource) {
                l.targets[i] = resolved[i];
                l.targets[i].rtv = fast_handles[i];
              }
            l.targets_dirty = true;
            l.has_tracked_target = true;
          }
          l.count = count;
          return;
        }
      }
    }
    const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
    if (!lock || r.views_stale.load(std::memory_order_acquire)) {
      // Untracked binding: nothing in this recording may be written through it,
      // and the submit-time proof must not treat a later exit as verified.
      l.depth_known = false;
      l.submission_proof.invalidate(PfdSubmissionProof::Refusal::contended);
      l.copy_proof.invalidate();
      if (r.live_backfill.load(std::memory_order_relaxed))
        r.live_bind.clear(l.native);
      return;
    }
    if (depth) {
      const auto found = r.dsvs.find(depth->ptr);
      if (found != r.dsvs.end()) {
        l.depth = found->second;
        l.depth_known = true;
      }
    }
    if (count > 8 || (count && !handles) || (contiguous && count && handles[0].ptr > SIZE_MAX - SIZE_T{count - 1} * r.rtv_stride))
      return;
    bool relevant = false;
    for (unsigned side = 0; side < MaxDisplaySides; ++side)
      relevant |= l.pending_rt[side];
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> input{};
    l.count = count;
    for (UINT i = 0; i < count; ++i) {
      const auto handle = contiguous ? handles[0].ptr + SIZE_T{i} * r.rtv_stride : handles[i].ptr;
      if (!handle)
        return;
      input[i] = {handle};
      const auto it = r.rtvs.find(handle);
      if (it != r.rtvs.end()) {
        l.targets[i] = it->second;
        l.targets[i].rtv = handle;
        l.targets_dirty = true;
        if (it->second.resource) {
          l.has_tracked_target = true;
          if (r.routes.matches(it->second.resource->id, r.active_mask | r.calibration_mask))
            relevant = true;
        }
      }
    }
    if (r.live_backfill.load(std::memory_order_relaxed)) {
      if (count == 1 && !l.targets[0].resource && input[0].ptr)
        relevant |= bind_live_rtv(r, l, input[0].ptr);
      else
        r.live_bind.clear(l.native);
    }
    if (!snapshots || !relevant || !recording_observed(l))
      return;
    // Non-shader-visible input descriptors may be reused immediately after the
    // native OM call. Snapshot their contents BEFORE forwarding, never retain
    // only their borrowed CPU handle values for a later query-end restoration.
    if (!l.snapshot_rtvs) {
      // Eight application slots, then one retained view per display side.
      D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8 + MaxDisplaySides, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(r.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&l.snapshot_rtvs))))
        return;
    }
    if (!l.snapshot_dsvs) {
      D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(r.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&l.snapshot_dsvs))))
        return;
    }
    const auto base = l.snapshot_rtvs->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i) {
      l.raw_rtvs[i] = {base.ptr + SIZE_T{i} * r.rtv_stride};
      r.device->CopyDescriptorsSimple(1, l.raw_rtvs[i], input[i], D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    if (depth) {
      l.raw_dsv = l.snapshot_dsvs->GetCPUDescriptorHandleForHeapStart();
      r.device->CopyDescriptorsSimple(1, l.raw_dsv, *depth, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    }
    l.raw_rtv_count = count;
    l.raw_om_known = true;
  }
  static void before(List& l,
                     UINT count,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                     BOOL contiguous,
                     const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    flush_pfd(l, l.id);
    record(l, count, handles, contiguous, depth, true);
    l.cloud_previous = std::exchange(l.cloud_scene, View{});
    if (l.count && cloud_target(l.targets[0]).camera_output) {
      l.cloud_scene = l.targets[0];
      auto& seen = registry().cloud_scene_seen;
      if (!seen.load(std::memory_order_relaxed))
        seen.store(true, std::memory_order_relaxed);
    }
  }
  static void apply(List& l,
                    UINT count,
                    const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                    BOOL contiguous,
                    const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    redirect_cloud_merge(l, count, handles, contiguous, depth);
  }
  static cloud_merge::Target cloud_target(const View& view) noexcept {
    if (!view.resource || !view.resource->alive)
      return {};
    const auto handle = reinterpret_cast<std::uint64_t>(view.resource->native);
    const bool camera = scene_handoff().observed_feed(handle) >= 0;
    if (camera)
      fog::note_camera_output(view.resource->desc.Width, view.resource->desc.Height);
    return {handle, view.format, view.mip, view.resource->desc.Width, view.resource->desc.Height, camera};
  }
  // Runs right after the simulator's own bind, inside the owned-work guard, so
  // the calls below reach the runtime directly. The camera output is still
  // bound as a render target from the previous bind (no barrier since), and the
  // merge pipeline expects exactly these three formats, so target 0 becomes a
  // bridge-owned view of the camera output and the other two are copied.
  static void redirect_cloud_merge(List& l,
                                   UINT count,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                                   BOOL contiguous,
                                   const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    auto& r = registry();
    const View previous = std::exchange(l.cloud_previous, View{});
    if (!previous.resource || count != 3 || !handles || l.count != 3)
      return;
    const cloud_merge::Target bound[3]{cloud_target(l.targets[0]), cloud_target(l.targets[1]), cloud_target(l.targets[2])};
    if (!cloud_merge::camera_merge_bind(cloud_target(previous), count, depth != nullptr, bound))
      return;
    if (!l.cloud_rtvs) {
      D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(r.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&l.cloud_rtvs)))) {
        l.cloud_rtvs = nullptr;
        r.cloud_merge_refusals.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    }
    const auto base = l.cloud_rtvs->GetCPUDescriptorHandleForHeapStart();
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 3> rtvs{};
    for (UINT i = 0; i < 3; ++i)
      rtvs[i] = {base.ptr + SIZE_T{i} * r.rtv_stride};
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = previous.format;
    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    r.device->CreateRenderTargetView(previous.resource->native, &view, rtvs[0]);
    for (UINT i = 1; i < 3; ++i)
      r.device->CopyDescriptorsSimple(1, rtvs[i], {contiguous ? handles[0].ptr + SIZE_T{i} * r.rtv_stride : handles[i].ptr},
                                      D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    l.native->OMSetRenderTargets(3, rtvs.data(), FALSE, nullptr);
    l.targets[0] = previous;
    l.targets[0].rtv = rtvs[0].ptr;
    l.targets_dirty = true;
    l.has_tracked_target = true;
    r.cloud_merge_redirects.fetch_add(1, std::memory_order_relaxed);
  }
};
void pass_targets(void*,
                  ID3D12GraphicsCommandList* native,
                  std::uint64_t id,
                  UINT count,
                  const D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets,
                  const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth) noexcept {
  auto* item = find_list_raw(native);
  if (!item || item->id != id)
    return;
  item->queries.invalidate();
  item->pending_rt = {};
  item->cloud_scene = {};
  flush_pfd(*item, id, false);
  if (count > 8 || (count && !targets)) {
    item->pfd_dirty = false;
    clear_targets(*item);
    item->depth_known = false;
    return;
  }
  std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> handles{};
  for (UINT i = 0; i < count; ++i)
    handles[i] = targets[i].cpuDescriptor;
  item->queries.invalidate();
  item->pending_rt = {};
  Targets::record(*item, count, handles.data(), FALSE, depth ? &depth->cpuDescriptor : nullptr, false);
  // A pass can clear or discard the selected display without a draw and without
  // a new barrier. The queue copy would stay on the previous list, then this
  // pass replaces it with the clear colour. Record the write so the copy follows.
  for (UINT i = 0; i < count && i < item->count; ++i) {
    const auto access = targets[i].BeginningAccess.Type;
    if (access != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR && access != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD)
      continue;
    const auto& view = item->targets[i];
    if (view.rtv != handles[i].ptr || view.mip || !view.resource || !view.resource->alive || !maybe_selected(view.resource->native))
      continue;
    item->submission_proof.note_render_target_write({reinterpret_cast<std::uint64_t>(view.resource->native), view.resource->id}, 68);
  }
}
struct SamplePositions {
  static void apply(List& l, UINT samples, UINT pixels, D3D12_SAMPLE_POSITION* positions) {
    ++registry().sample_position_calls;
    l.graphics.sample_positions(static_cast<ID3D12GraphicsCommandList1*>(l.native), samples, pixels, positions);
  }
};
struct DynamicDepthBias {
  static void apply(List& l, FLOAT bias, FLOAT clamp, FLOAT slope) {
    ++registry().dynamic_depth_bias_calls;
    l.graphics.depth_bias(static_cast<d3d12_extended::CommandList9*>(l.native), bias, clamp, slope);
  }
};
struct DynamicStripCut {
  static void apply(List& l, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE value) {
    ++registry().dynamic_strip_cut_calls;
    l.graphics.strip_cut(static_cast<d3d12_extended::CommandList9*>(l.native), value);
  }
};
struct QueryBegin {
  static void before(List& l, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    l.submission_proof.state_disjoint_work(52);
    l.queries.begin(reinterpret_cast<std::uint64_t>(heap), static_cast<std::uint32_t>(type), index);
  }
  static void apply(List&, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT) {}
};
struct QueryEnd {
  static void apply(List& l, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) {
    l.submission_proof.state_disjoint_work(53);
    l.queries.end(reinterpret_cast<std::uint64_t>(heap), static_cast<std::uint32_t>(type), index);
    if (l.queries.known_empty())
      drain_pfds(l, l.id);
  }
};
struct GpuWork {
  template <class... Args>
  static void apply(List& l, Args...) {
    l.submission_proof.gpu_work();
  }
};
struct ClearRenderTarget {
  static void note(List& l, const View& view) {
    if (view.mip || !view.resource || !view.resource->alive || !maybe_selected(view.resource->native))
      return;
    l.submission_proof.note_render_target_write({reinterpret_cast<std::uint64_t>(view.resource->native), view.resource->id}, 48);
  }
  // ClearRenderTargetView does not require the target to be bound. A clear of
  // a selected display whose descriptor is only in the RTV map still runs after
  // a queue copy placed on the previous list, and the frame is the clear colour.
  static void apply(List& l, D3D12_CPU_DESCRIPTOR_HANDLE handle, const FLOAT*, UINT, const D3D12_RECT*) {
    l.submission_proof.gpu_work(48);
    // note() records only a selected display, so with nothing selected the
    // descriptor lookup below could not change the outcome.
    if (!handle.ptr || !registry().selected_mask.load(std::memory_order_relaxed))
      return;
    for (UINT i = 0; i < l.count; ++i) {
      if (l.targets[i].rtv != handle.ptr)
        continue;
      note(l, l.targets[i]);
      return;
    }
    auto& r = registry();
    if (!r.views_stale.load(std::memory_order_acquire)) {
      if (!r.may_track_rtv(handle.ptr))
        return;
      View fast_view{};
      const auto status = r.rtv_index.find(handle.ptr, fast_view);
      if (status != RtvIndex::Lookup::contended && !r.views_stale.load(std::memory_order_acquire)) {
        if (status == RtvIndex::Lookup::hit)
          note(l, fast_view);
        return;
      }
    }
    View view{};
    {
      const RegistryLock lock(r, wait_budget::recording_us, ContentionSite::registry_recording);
      if (!lock || r.views_stale.load(std::memory_order_acquire)) {
        // A clear of a possibly selected display went unattributed; a queue
        // copy placed before it would be overwritten by the clear colour.
        l.submission_proof.invalidate(PfdSubmissionProof::Refusal::contended);
        return;
      }
      const auto it = r.rtvs.find(handle.ptr);
      if (it == r.rtvs.end())
        return;
      view = it->second;
    }
    note(l, view);
  }
};
// ClearUAV names the resource. A clear that keeps UAV from an earlier list
// has no barrier here; without this the queue copy stays in front of it.
template <UINT Operation>
struct ClearUnorderedAccess {
  static void
  apply(List& l, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource* target, const void*, UINT, const D3D12_RECT*) {
    l.submission_proof.compute_work(Operation);
    if (!target || !maybe_selected(target))
      return;
    const auto item = resource(target);
    if (!item) {
      // Selected but unresolved (contended or retiring): the write cannot be
      // attributed, so this recording's exit proof must not admit a queue copy.
      l.submission_proof.invalidate(PfdSubmissionProof::Refusal::contended);
      return;
    }
    if (!(item->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
      return;
    l.submission_proof.note_unordered_access_write({reinterpret_cast<std::uint64_t>(item->native), item->id}, Operation);
  }
};
struct StateDisjointGpuWork {};
struct ComputeGpuWork {};
struct Unsupported {
  template <class... Args>
  static void apply(List& l, Args...) {
    l.copy_proof.invalidate();
    l.submission_proof.invalidate(PfdSubmissionProof::Refusal::unsupported_command);
    l.graphics.invalidate("unsupported_native_work");
    boundary::invalidate_recording(l.native, l.id);
  }
};
struct Predication {
  static void apply(List& list, ID3D12Resource* buffer, UINT64, D3D12_PREDICATION_OP) {
    // NULL disables conditional execution; D3D11On12 emits it before an
    // ordinary capture copy. It neither executes work nor changes resource
    // states. Never revive a recording invalidated by an earlier real predicate.
    if (buffer)
      Unsupported::apply(list);
  }
};
// Every signature is derived from the pinned Windows COM declaration.
// These hooks observe, forward exactly once, and never alter application inputs.
template <unsigned Slot, class Signature, class Action>
struct StateHook;
template <unsigned Slot, class C, class... Args, class Action>
struct StateHook<Slot, void (STDMETHODCALLTYPE C::*)(Args...), Action> {
  using F = void(STDMETHODCALLTYPE*)(C*, Args...);
  static inline NativeSlot slot;
  // The native active-pass table has distinct cells even where the target
  // functions are identical. Retain a second, pinned cell for that exact table;
  // Each table forwards its own immutable original, including if another hook
  // changes a cell between the admission read and the installation CAS.
  static inline NativeSlot active_slot;
  static void invoke(F forward, C* native, Args... args) noexcept {
    if (owned_depth || !registry().ready) {
      forward(native, args...);
      return;
    }
    // Target bindings still feed aircraft autodetection, and ClearState must
    // clear those bindings. Other state can be omitted only because an epoch
    // mismatch forbids injection until a real, fully observed native Reset.
    if constexpr (!std::is_same_v<Action, Targets> && !std::is_same_v<Action, ClearState> && !std::is_same_v<Action, Unsupported> &&
                  !std::is_same_v<Action, Predication> && !std::is_same_v<Action, GpuWork> && !std::is_same_v<Action, ClearRenderTarget> &&
                  !std::is_same_v<Action, ClearUnorderedAccess<49>> && !std::is_same_v<Action, ClearUnorderedAccess<50>> &&
                  !std::is_same_v<Action, StateDisjointGpuWork> && !std::is_same_v<Action, ComputeGpuWork> &&
                  !std::is_same_v<Action, QueryBegin> && !std::is_same_v<Action, QueryEnd>) {
      if (!observation_enabled()) {
        auto& r = registry();
        if (r.diagnostics_enabled.load(std::memory_order_relaxed))
          r.idle_state_bypasses.fetch_add(1, std::memory_order_relaxed);
        const OwnedWork guard;
        forward(native, args...);
        return;
      }
    }
    const hook_timing::Scope timing(hook_timing::state);
    // A runtime implementation can re-enter a patched setter while forwarding
    // the caller's operation. Keep one guard across forwarding and observation,
    // just as Reset does, so only the outer call updates the tracked state.
    const OwnedWork guard;
    // A list found before forwarding is still valid after it: the application
    // cannot Reset or release the list during its own call, and nested hooks
    // run as owned work, which leaves the recording alone. Only a miss looks
    // again (and may admit the list).
    List* found = nullptr;
    if constexpr (requires(List& l) { Action::before(l, args...); }) {
      observe_safely([&] {
        if ((found = find_list_raw(reinterpret_cast<ID3D12GraphicsCommandList*>(native))))
          Action::before(*found, args...);
      });
    }
    hook_timing::forward(forward, native, args...);
    if (!registry().ready)
      return;
    observe_safely([&] {
      auto* item = found ? found : find_hooked_list(reinterpret_cast<ID3D12GraphicsCommandList*>(native));
      std::shared_ptr<List> admitted;
      // The lookup misses only through find_list, which sets lookup_contended.
      if (!item && !lookup_contended && (admitted = ensure_list(reinterpret_cast<ID3D12GraphicsCommandList*>(native))))
        item = admitted.get();
      if (item) {
        if constexpr (std::is_same_v<Action, StateDisjointGpuWork>)
          item->submission_proof.state_disjoint_work(Slot);
        else if constexpr (std::is_same_v<Action, ComputeGpuWork>) {
          item->submission_proof.compute_work(Slot);
          // A nonempty Dispatch is prior GPU work for the barrier observer, as
          // a draw is. The simulator's froxel fog runs in compute-only prefixes
          // of its recordings, so their UAV exits need this to be delivered.
          if constexpr (Slot == 14)
            if ((... && (args != 0)))
              boundary::observe_gpu_work(reinterpret_cast<ID3D12GraphicsCommandList*>(native), item->id);
        } else if constexpr (std::is_same_v<Action, GpuWork>)
          item->submission_proof.gpu_work(Slot);
        else
          Action::apply(*item, args...);
      }
    });
  }
  static void STDMETHODCALLTYPE call(C* native, Args... args) noexcept { invoke(slot.forward<F>(), native, args...); }
  static void STDMETHODCALLTYPE active_call(C* native, Args... args) noexcept { invoke(active_slot.forward<F>(), native, args...); }
  static bool install(ID3D12GraphicsCommandList* list, bool active = false) {
    if (!active)
      return slot.install(list, Slot, reinterpret_cast<void*>(&call));
    auto** address = *reinterpret_cast<void***>(list) + Slot;
    if (address == slot.address)
      return *address == reinterpret_cast<void*>(&call);
    if (active_slot.address)
      return active_slot.install(list, Slot, reinterpret_cast<void*>(&active_call)) &&
             active_slot.original.load(std::memory_order_acquire) == slot.original.load(std::memory_order_acquire);
    if (!slot.address || *address != slot.original.load(std::memory_order_acquire))
      return false;
    // If installation observed a changed chain, refuse graphics admission.
    // The installed active trampoline still forwards its exact captured chain;
    // no transient caller can be sent to a different table's implementation.
    return active_slot.install(list, Slot, reinterpret_cast<void*>(&active_call)) &&
           active_slot.original.load(std::memory_order_acquire) == slot.original.load(std::memory_order_acquire);
  }
};
#define STATE(Slot, Method, Action) StateHook<Slot, decltype(&ID3D12GraphicsCommandList::Method), Action>
bool hook_state(ID3D12GraphicsCommandList* list, bool active = false) {
  bool ok = true;
  if (!active) {
    ok = list_reset.install(list, 10, reinterpret_cast<void*>(&reset));
    ok &= list_close.install(list, 9, reinterpret_cast<void*>(&close));
  }
  ok &= STATE(11, ClearState, ClearState)::install(list, active);
  ok &= STATE(25, SetPipelineState, Pipeline)::install(list, active);
  ok &= STATE(28, SetDescriptorHeaps, Heaps)::install(list, active);
  ok &= STATE(30, SetGraphicsRootSignature, GraphicsRoot)::install(list, active);
  ok &= STATE(32, SetGraphicsRootDescriptorTable, Table)::install(list, active);
  ok &= STATE(34, SetGraphicsRoot32BitConstant, Constant)::install(list, active);
  ok &= STATE(36, SetGraphicsRoot32BitConstants, Constants)::install(list, active);
  ok &= STATE(38, SetGraphicsRootConstantBufferView, Address<PfdRootKind::cbv>)::install(list, active);
  ok &= STATE(40, SetGraphicsRootShaderResourceView, Address<PfdRootKind::srv>)::install(list, active);
  ok &= STATE(42, SetGraphicsRootUnorderedAccessView, Address<PfdRootKind::uav>)::install(list, active);
  ok &= STATE(20, IASetPrimitiveTopology, Topology)::install(list, active);
  ok &= STATE(21, RSSetViewports, Viewports)::install(list, active);
  ok &= STATE(22, RSSetScissorRects, Scissors)::install(list, active);
  ok &= STATE(46, OMSetRenderTargets, Targets)::install(list, active);
  ok &= STATE(27, ExecuteBundle, Unsupported)::install(list, active);
  ok &= STATE(59, ExecuteIndirect, Unsupported)::install(list, active);
  ok &= STATE(55, SetPredication, Predication)::install(list, active);
  ok &= STATE(52, BeginQuery, QueryBegin)::install(list, active);
  ok &= STATE(53, EndQuery, QueryEnd)::install(list, active);
  ok &= STATE(51, DiscardResource, Unsupported)::install(list, active);
  // Pass entry poisons queries and copy proof until actual Reset. No fallback
  // can consume dynamic PSO state in that recording; keep the runtime's distinct
  // active-pass implementations for these optional newer setters untouched.
  if (active)
    return ok;
  ok &= STATE(14, Dispatch, ComputeGpuWork)::install(list);
  ok &= STATE(15, CopyBufferRegion, StateDisjointGpuWork)::install(list);
  ok &= STATE(18, CopyTiles, StateDisjointGpuWork)::install(list);
  ok &= STATE(19, ResolveSubresource, StateDisjointGpuWork)::install(list);
  ok &= STATE(47, ClearDepthStencilView, StateDisjointGpuWork)::install(list);
  ok &= STATE(48, ClearRenderTargetView, ClearRenderTarget)::install(list);
  ok &= STATE(49, ClearUnorderedAccessViewUint, ClearUnorderedAccess<49>)::install(list);
  ok &= STATE(50, ClearUnorderedAccessViewFloat, ClearUnorderedAccess<50>)::install(list);
  ok &= STATE(54, ResolveQueryData, StateDisjointGpuWork)::install(list);
  ID3D12GraphicsCommandList1* sample_list{};
  const auto sample_interface = list->QueryInterface(IID_PPV_ARGS(&sample_list));
  if (sample_interface != E_NOINTERFACE) {
    if (FAILED(sample_interface) || !sample_list || static_cast<ID3D12GraphicsCommandList*>(sample_list) != list)
      ok = false;
    else {
      ok &= StateHook<63, decltype(&ID3D12GraphicsCommandList1::SetSamplePositions), SamplePositions>::install(list);
      ok &= StateHook<60, decltype(&ID3D12GraphicsCommandList1::AtomicCopyBufferUINT), GpuWork>::install(list);
      ok &= StateHook<61, decltype(&ID3D12GraphicsCommandList1::AtomicCopyBufferUINT64), GpuWork>::install(list);
      ok &= StateHook<64, decltype(&ID3D12GraphicsCommandList1::ResolveSubresourceRegion), StateDisjointGpuWork>::install(list);
    }
  }
  if (sample_list)
    sample_list->Release();
  ID3D12GraphicsCommandList2* immediate_list{};
  const auto immediate_interface = list->QueryInterface(IID_PPV_ARGS(&immediate_list));
  if (immediate_interface != E_NOINTERFACE) {
    if (FAILED(immediate_interface) || !immediate_list || static_cast<ID3D12GraphicsCommandList*>(immediate_list) != list)
      ok = false;
    else
      ok &= StateHook<66, decltype(&ID3D12GraphicsCommandList2::WriteBufferImmediate), StateDisjointGpuWork>::install(list);
  }
  if (immediate_list)
    immediate_list->Release();
  ID3D12GraphicsCommandList4* state_object_list{};
  const auto state_object_interface = list->QueryInterface(IID_PPV_ARGS(&state_object_list));
  if (state_object_interface != E_NOINTERFACE) {
    if (FAILED(state_object_interface) || !state_object_list || static_cast<ID3D12GraphicsCommandList*>(state_object_list) != list) {
      ok = false;
    } else {
      ok &= StateHook<75, decltype(&ID3D12GraphicsCommandList4::SetPipelineState1), PipelineStateObject>::install(list, active);
      ok &= StateHook<67, decltype(&ID3D12GraphicsCommandList3::SetProtectedResourceSession), Unsupported>::install(list);
      ok &= StateHook<70, decltype(&ID3D12GraphicsCommandList4::InitializeMetaCommand), Unsupported>::install(list);
      ok &= StateHook<71, decltype(&ID3D12GraphicsCommandList4::ExecuteMetaCommand), Unsupported>::install(list);
      ok &= StateHook<72, decltype(&ID3D12GraphicsCommandList4::BuildRaytracingAccelerationStructure), StateDisjointGpuWork>::install(list);
      ok &= StateHook<73, decltype(&ID3D12GraphicsCommandList4::EmitRaytracingAccelerationStructurePostbuildInfo),
                      StateDisjointGpuWork>::install(list);
      ok &= StateHook<74, decltype(&ID3D12GraphicsCommandList4::CopyRaytracingAccelerationStructure), StateDisjointGpuWork>::install(list);
      ok &= StateHook<76, decltype(&ID3D12GraphicsCommandList4::DispatchRays), ComputeGpuWork>::install(list);
    }
  }
  if (state_object_list)
    state_object_list->Release();
  ID3D12GraphicsCommandList6* mesh_list{};
  const auto mesh_interface = list->QueryInterface(IID_PPV_ARGS(&mesh_list));
  if (mesh_interface != E_NOINTERFACE) {
    if (FAILED(mesh_interface) || !mesh_list || static_cast<ID3D12GraphicsCommandList*>(mesh_list) != list)
      ok = false;
    else
      ok &= StateHook<79, decltype(&ID3D12GraphicsCommandList6::DispatchMesh), GpuWork>::install(list);
  }
  if (mesh_list)
    mesh_list->Release();
  d3d12_extended::CommandList9* extended{};
  const auto extension = list->QueryInterface(d3d12_extended::CommandList9Id, reinterpret_cast<void**>(&extended));
  if (extension != E_NOINTERFACE) {
    // Only inspect expanded slots after public QI proves this identical native
    // interface. Older objects without List9 cannot expose these setters.
    if (FAILED(extension) || !extended || static_cast<ID3D12GraphicsCommandList*>(extended) != list) {
      ok = false;
    } else {
      ok &= StateHook<d3d12_extended::DepthBiasSlot, decltype(&d3d12_extended::CommandList9::RSSetDepthBias), DynamicDepthBias>::install(
          list, active);
      ok &= StateHook<d3d12_extended::StripCutSlot, decltype(&d3d12_extended::CommandList9::IASetIndexBufferStripCutValue),
                      DynamicStripCut>::install(list, active);
    }
  }
  if (extended)
    extended->Release();
  return ok;
}
#undef STATE
bool same_interface(ID3D12Device* device, REFIID iid) {
  IUnknown* p{};
  const bool ok = SUCCEEDED(device->QueryInterface(iid, reinterpret_cast<void**>(&p))) && p == device;
  if (p)
    p->Release();
  return ok;
}
}  // namespace

bool initialize_graphics(IUnknown* reported) noexcept {
  const OwnedWork guard;
  ID3D12Device* device{};
  if (!resolve_native_device(reported, &device)) {
    error("native_device_resolution_failed");
    return false;
  }
  const auto release = [](ID3D12Device* p) { p->Release(); };
  const std::unique_ptr<ID3D12Device, decltype(release)> reference(device, release);
  // Hook below cooperating proxies: translated descriptors, unwrapped queue
  // submissions, and Close after downstream add-on callbacks. The existing
  // native Close endpoint check remains mandatory for final writes.
  auto& r = registry();
  if (r.device)
    return r.device == device && r.ready;
  if (!device || !same_interface(device, __uuidof(ID3D12Device10))) {
    error("native_device10_required");
    return false;
  }
  IUnknown* reported_identity{};
  if (reported && SUCCEEDED(reported->QueryInterface(IID_PPV_ARGS(&reported_identity))) && reported_identity) {
    IUnknown* native_identity{};
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&native_identity))) && native_identity) {
      r.device_proxied = native_identity != reported_identity;
      native_identity->Release();
    }
    reported_identity->Release();
  }
  const auto release_allocator = [](ID3D12CommandAllocator* p) { p->Release(); };
  const auto release_list = [](ID3D12GraphicsCommandList* p) {
    p->Close();
    p->Release();
  };
  const auto release_queue = [](ID3D12CommandQueue* p) { p->Release(); };
  ID3D12CommandAllocator* raw_allocator{};
  ID3D12GraphicsCommandList* raw_list{};
  ID3D12CommandQueue* raw_queue{};
  D3D12_COMMAND_QUEUE_DESC q{};
  q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&raw_allocator)))) {
    error("bootstrap_objects_failed");
    return false;
  }
  std::unique_ptr<ID3D12CommandAllocator, decltype(release_allocator)> allocator_guard(raw_allocator, release_allocator);
  if (FAILED(device->CreateCommandList(0, q.Type, raw_allocator, nullptr, IID_PPV_ARGS(&raw_list)))) {
    error("bootstrap_objects_failed");
    return false;
  }
  std::unique_ptr<ID3D12GraphicsCommandList, decltype(release_list)> list_guard(raw_list, release_list);
  // Inspect ID3D12GraphicsCommandList::Reset before registering the device or
  // modifying any vtable slot (observe-only so compatible mods that hook Reset
  // once are not blocked), and refuse known conflicting DLSS 5 add-ons (issue
  // #235).
  void* reset_slot = (*reinterpret_cast<void***>(raw_list))[10];
  const auto reset_check = reset_endpoint::inspect(
      reset_slot, [](const void* p) noexcept { return native_close_endpoint(p); },
      [](const void* p) noexcept { return image_region(p, true); },
      [](const void* p, void* out, std::size_t n) noexcept { return reset_endpoint::read_guarded_bytes(p, out, n); });
  r.reset_forward_verified = reset_check.verified;
  r.reset_endpoint_kind = reset_endpoint::kind_name(reset_check.kind);
  describe_endpoint(reset_check.owner_address, r.reset_endpoint_module, sizeof(r.reset_endpoint_module), r.reset_endpoint_location);
  if (const wchar_t* conflict = loaded_conflicting_addon()) {
    std::snprintf(r.conflicting_addon, sizeof(r.conflicting_addon), "%ls", conflict);
    r.error = "conflicting_addon_loaded";
    ++r.failures;
    return false;
  }
  if (FAILED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&raw_queue)))) {
    error("bootstrap_objects_failed");
    return false;
  }
  std::unique_ptr<ID3D12CommandQueue, decltype(release_queue)> queue_guard(raw_queue, release_queue);
  r.key = reinterpret_cast<std::uint64_t>(device);
  if (!scene_handoff().register_device(r.key) || !runtime::init_device(r.key, device)) {
    error("native_device_registration_failed");
    return false;
  }
  r.device = device;
  device->AddRef();
  r.rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  r.dsv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  // Bootstrap objects, modules and the device remain pinned. No runtime unload.
  allocator_guard.release();
  ID3D12GraphicsCommandList* list = list_guard.release();
  ID3D12CommandQueue* queue = queue_guard.release();
  bool ok = hook_state(list);
  r.close_forward_verified = native_close_endpoint(list_close.original.load(std::memory_order_acquire));
  describe_close_endpoint(r, list_close.original.load(std::memory_order_acquire));
  const auto base = boundary::register_list(list, ++r.next_id, Boundaries);
  ok &= base.ready && base.protection_restored;
  // Discover the runtime's real active-pass table on this owned, empty list,
  // before admitting application recordings. No simulator resource is bound.
  // The state setters are hooked in both tables; native Begin/End and all
  // existing pass/suspend/alias capture guards remain owned by the boundary
  // observer. A different forwarding implementation is refused, never guessed.
  ID3D12GraphicsCommandList4* pass_list{};
  const bool same_pass_interface = SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&pass_list))) && pass_list == list;
  if (base.ready && base.protection_restored && same_pass_interface) {
    pass_list->BeginRenderPass(0, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    ok &= hook_state(list, true);
    pass_list->EndRenderPass();
  } else {
    ok = false;
  }
  if (pass_list)
    pass_list->Release();
  boundary::unregister_list(list, r.next_id);
  list->Close();
  ok &= runtime::init_queue(r.key, queue);
  ok &= queue_hook::set_unknown_queue_observer(unknown_queue);
  ok &= runtime::manager().set_unknown_list_observer(unknown_list, nullptr);
  ok &= runtime::manager().set_display_submission_planner(plan_display_submission, nullptr);
  for (unsigned i = 0; i < creations.size(); ++i)
    ok &= creations[i].install(device, CreationSlots[i], CreationWrappers[i]);
  ok &= root_creation.install(device, 16, reinterpret_cast<void*>(&root_create));
  ok &= rtv_creation.install(device, 20, reinterpret_cast<void*>(&rtv_create));
  ok &= dsv_creation.install(device, 21, reinterpret_cast<void*>(&dsv_create));
  ok &= descriptor_copy.install(device, 23, reinterpret_cast<void*>(&descriptors));
  ok &= descriptor_copy_simple.install(device, 24, reinterpret_cast<void*>(&descriptors_simple));
  ok &= create_list.install(device, 12, reinterpret_cast<void*>(&list_create));
  ok &= create_list1.install(device, 51, reinterpret_cast<void*>(&list_create1));
  r.ready = ok;
  r.error = ok ? "native_graphics_ready" : "native_hook_installation_failed";
  if (ok) {
    // Late attachment observes the application's existing native D3D12 work.
    // Do not create an unrelated D3D11On12 device or suspend application threads
    // to install instruction patches while the simulator is rendering.
    r.backfill_started_ms = 0;
    r.backfill_inventory_ms = 0;
    r.live_backfill.store(true, std::memory_order_relaxed);
  } else
    ++r.failures;
  return ok;
}
bool initialize_graphics() noexcept {
  const OwnedWork guard;
  ID3D12Device* reported{};
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&reported)))) {
    error("d3d12_device_unavailable");
    return false;
  }
  const bool ok = initialize_graphics(reported);
  reported->Release();
  return ok;
}
bool graphics_ready() noexcept {
  return registry().ready.load(std::memory_order_acquire);
}
LUID graphics_adapter_luid() noexcept {
  auto& r = registry();
  // The device is set once, before ready is published, and never replaced.
  return r.ready.load(std::memory_order_acquire) && r.device ? r.device->GetAdapterLuid() : LUID{};
}
void set_graphics_observation_demand(bool enabled) noexcept {
  auto& r = registry();
  if (observation_enabled() == enabled)
    return;
  const std::lock_guard lock(r.observation_mutex);
  const auto previous = r.observation_epoch.load(std::memory_order_acquire);
  if (!previous || bool(previous & 1u) == enabled)
    return;
  // Suppress new capture insertion without discarding the continuous layout
  // model or previously recorded replay/consumer obligations. The epoch below
  // invalidates only PFD state omitted while idle, until a real native Reset.
  runtime::manager().set_capture_enabled(enabled);
  r.observation_epoch.store(previous == UINT64_MAX ? 0 : previous + 1, std::memory_order_release);
  if (!enabled)
    r.observation_invalidations.fetch_add(1, std::memory_order_relaxed);
}
void set_graphics_diagnostics_enabled(bool enabled) noexcept {
  registry().diagnostics_enabled.store(enabled, std::memory_order_relaxed);
}
void set_tone_capture_enabled(bool enabled) noexcept {
  tone::source().enabled.store(enabled, std::memory_order_relaxed);
}
ToneStatus tone_status() noexcept {
  auto& s = tone::source();
  ToneStatus status;
  status.readback_failed = s.failed.load(std::memory_order_relaxed);
  status.exposure_copies = s.exposure_copies.load(std::memory_order_relaxed);
  status.table_copies = s.table_copies.load(std::memory_order_relaxed);
  status.source_changes = s.source_changes.load(std::memory_order_relaxed);
  auto* buffer = s.readback.load(std::memory_order_acquire);
  if (!buffer || !status.exposure_copies)
    return status;
  // Not fenced (see namespace tone): one aligned float, zero until the first
  // copy completes and refused below until then.
  const D3D12_RANGE range{0, 8};
  void* mapped = nullptr;
  if (FAILED(buffer->Map(0, &range, &mapped)) || !mapped)
    return status;
  float exposure[2]{};
  std::memcpy(exposure, mapped, sizeof(exposure));
  const D3D12_RANGE none{0, 0};
  buffer->Unmap(0, &none);
  status.exposure = exposure[0];
  status.exposure_valid = std::isfinite(exposure[0]) && exposure[0] > 0;
  return status;
}
bool read_tone_table(std::uint32_t* table) noexcept {
  auto& s = tone::source();
  auto* buffer = s.readback.load(std::memory_order_acquire);
  if (!table || !buffer || !s.table_copies.load(std::memory_order_relaxed))
    return false;
  const D3D12_RANGE range{static_cast<SIZE_T>(tone::MarkerOffset), static_cast<SIZE_T>(tone::TableOffset + 2 * tone::TableBytes)};
  void* mapped = nullptr;
  if (FAILED(buffer->Map(0, &range, &mapped)) || !mapped)
    return false;
  const auto* base = static_cast<const unsigned char*>(mapped);
  const auto markers = [&] {
    std::array<std::uint32_t, 2> value{};
    std::memcpy(value.data(), base + tone::MarkerOffset, sizeof(value));
    return value;
  };
  // Only a slot whose completion marker the GPU wrote is read (see namespace
  // tone); markers are zero until then. The newest is never being rewritten.
  const auto before = markers();
  const UINT slot = before[1] > before[0] ? 1u : 0u;
  bool complete = before[slot] != 0;
  if (complete) {
    const auto* source = base + tone::TableOffset + slot * tone::TableBytes;
    std::memcpy(table, source, tone::TableBytes);
    complete = markers() == before && std::memcmp(table, source, tone::TableBytes) == 0;
  }
  const D3D12_RANGE none{0, 0};
  buffer->Unmap(0, &none);
  return complete;
}
FogStatus fog_status() noexcept {
  auto& f = fog::state();
  FogStatus status;
  status.resets = f.resets.load(std::memory_order_relaxed);
  for (auto& v : f.volumes)
    status.volumes += v.resource.load(std::memory_order_relaxed) != nullptr;
  return status;
}
CloudMergeStatus cloud_merge_status() noexcept {
  const auto& r = registry();
  return {r.cloud_merge_redirects.load(std::memory_order_relaxed), r.cloud_merge_refusals.load(std::memory_order_relaxed)};
}
std::uint64_t frame_pulse() noexcept {
  return registry().frame_pulse.load(std::memory_order_relaxed) + queue_hook::total_statistics().calls;
}
void set_graphics_armed(bool armed) noexcept {
  // A halted registry stays disarmed for the process; the watchdog's recovery
  // must not re-open it.
  const bool open = armed && !registry().admission_halted.load(std::memory_order_acquire);
  registry().armed.store(open, std::memory_order_release);
  runtime::manager().set_submission_gate(open);
}
bool graphics_admission_halted() noexcept {
  return registry().admission_halted.load(std::memory_order_acquire);
}
bool graphics_armed() noexcept {
  return registry().armed.load(std::memory_order_acquire);
}
void lock_hold_report(char* out, std::size_t size) noexcept {
  if (!out || !size)
    return;
  out[0] = 0;
  // TSC ticks per microsecond over this interval, from QueryPerformanceCounter.
  static std::uint64_t previous_tsc = 0, previous_us = 0, previous_misses = 0;
  const auto tsc = __rdtsc();
  const auto us = hook_timing::now_us();
  const auto misses = registry().list_misses.load(std::memory_order_relaxed);
  const bool first = !previous_us || us <= previous_us || tsc <= previous_tsc;
  const double per_us = first ? 1.0 : static_cast<double>(tsc - previous_tsc) / static_cast<double>(us - previous_us);
  const double seconds = first ? 0.0 : static_cast<double>(us - previous_us) / 1e6;
  const auto miss_delta = misses - previous_misses;
  previous_tsc = tsc;
  previous_us = us;
  previous_misses = misses;
  std::array<LockHoldStats::Entry, LockHoldStats::Slots + 1> registry_entries{}, manager_entries{};
  const auto registry_count = registry_lock_holds().drain(registry_entries.data(), static_cast<unsigned>(registry_entries.size()));
  const auto manager_count = manager_lock_holds().drain(manager_entries.data(), static_cast<unsigned>(manager_entries.size()));
  if (first)
    return;  // The first call only establishes the interval baseline.
  static const auto module_base = [] {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&lock_hold_report), &module);
    return reinterpret_cast<std::uintptr_t>(module);
  }();
  std::size_t used = 0;
  const auto append = [&](auto... values) {
    if (used >= size)
      return;
    const int written = std::snprintf(out + used, size - used, values...);
    used = written > 0 && static_cast<std::size_t>(written) < size - used ? used + static_cast<std::size_t>(written) : size;
  };
  // Largest total first, then always the longest single hold if it was not listed.
  const auto list = [&](const char* name, LockHoldStats::Entry* entries, unsigned count, bool addresses) {
    std::sort(entries, entries + count, [](const auto& a, const auto& b) { return a.ticks > b.ticks; });
    unsigned longest = 0;
    for (unsigned i = 1; i < count; ++i)
      if (entries[i].max_ticks > entries[longest].max_ticks)
        longest = i;
    append(" %s:", name);
    constexpr unsigned Shown = 8;
    for (unsigned i = 0; i < count; ++i) {
      if (i >= Shown && i != longest)
        continue;
      const auto& e = entries[i];
      const auto total_us = static_cast<double>(e.ticks) / per_us, max_us = static_cast<double>(e.max_ticks) / per_us;
      if (!addresses || e.site == LockHoldStats::OverflowSite)
        append(" %s%llu=%llu/%.0f/%.0f", addresses ? "other" : "L", addresses ? 0ull : static_cast<unsigned long long>(e.site),
               static_cast<unsigned long long>(e.count), total_us, max_us);
      else
        append(" +0x%llx=%llu/%.0f/%.0f", static_cast<unsigned long long>(e.site >= module_base ? e.site - module_base : e.site),
               static_cast<unsigned long long>(e.count), total_us, max_us);
    }
  };
  append("Lock holds (site=count/total_us/max_us) interval_ms=%.0f list_misses=%llu (%.0f/s);", seconds * 1000,
         static_cast<unsigned long long>(miss_delta), seconds > 0 ? static_cast<double>(miss_delta) / seconds : 0.0);
  list("registry", registry_entries.data(), registry_count, false);
  append("%s", ";");
  list("manager", manager_entries.data(), manager_count, true);
  out[size - 1] = 0;
}
GraphicsStatus graphics_status() noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  GraphicsStatus result{r.ready,
                        r.key,
                        r.resources.size(),
                        r.lists.size(),
                        r.draws,
                        r.failures,
                        r.clear_states,
                        r.error,
                        r.selected_draws,
                        r.selected_rt_metadata,
                        r.selected_rt_callbacks,
                        r.selected_pending_matches,
                        r.selected_view_resolved,
                        r.selected_view_rejected,
                        r.copy_attempts,
                        r.copy_rejected,
                        r.copy_error};
  for (unsigned i = 0; i < result.selected_exit_scopes.size(); ++i)
    result.selected_exit_scopes[i] = r.selected_exit_scopes[i].load(std::memory_order_relaxed);
  result.calibration_clears = r.calibration_clears.load(std::memory_order_relaxed);
  result.selected_exit_base = r.selected_exit_base.load(std::memory_order_relaxed);
  result.selected_exit_nonbase = r.selected_exit_nonbase.load(std::memory_order_relaxed);
  result.selected_exit_split = r.selected_exit_split.load(std::memory_order_relaxed);
  result.fallback_attempts = r.fallback_attempts.load();
  result.fallback_stamps = r.fallback_stamps.load();
  result.fallback_query_refused = r.fallback_query_refused.load();
  result.fallback_state_refused = r.fallback_state_refused.load();
  result.preferred_copy_attempts = r.preferred_copy_attempts.load();
  result.preferred_copy_stamps = r.preferred_copy_stamps.load();
  result.preferred_copy_no_proof = r.preferred_copy_no_proof.load();
  result.preferred_copy_reason = r.preferred_copy_reason.load();
  result.carried_covers = r.carried_covers.load(std::memory_order_relaxed);
  result.settlement_skips = r.settlement_skips.load(std::memory_order_relaxed);
  result.settlement_replays = r.settlement_replays.load(std::memory_order_relaxed);
  result.settlement_stale_events = r.settlement_stale_events.load(std::memory_order_relaxed);
  result.carried_refused_stale = r.carried_refused_stale.load(std::memory_order_relaxed);
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    result.shadow_modes[side] = "-qdr"[static_cast<unsigned>(r.shadows[side].mode)];
  result.shadow_saves = r.shadow_saves.load(std::memory_order_relaxed);
  result.shadow_entry_restores = r.shadow_entry_restores.load(std::memory_order_relaxed);
  result.shadow_restores = r.shadow_restores.load(std::memory_order_relaxed);
  result.shadow_lost_writes = r.shadow_lost_writes.load(std::memory_order_relaxed);
  for (unsigned i = 0; i < result.shadow_lost_by.size(); ++i)
    result.shadow_lost_by[i] = r.shadow_lost_by[i].load(std::memory_order_relaxed);
  for (unsigned i = 0; i < result.shadow_drop_sources.size(); ++i)
    result.shadow_drop_sources[i] = r.shadow_drop_sources[i].load(std::memory_order_relaxed);
  result.shadow_held = r.shadow_held.load(std::memory_order_relaxed);
  result.shadow_fallbacks = r.shadow_fallbacks.load(std::memory_order_relaxed);
  result.shadow_baselines = r.shadow_baselines.load(std::memory_order_relaxed);
  result.sample_position_calls = r.sample_position_calls.load();
  result.recording_end_draws = r.recording_end_draws.load();
  result.shader_deferred = r.shader_deferred.load();
  result.close_forward_refused = r.close_forward_refused.load();
  result.dynamic_depth_bias_calls = r.dynamic_depth_bias_calls.load();
  result.dynamic_strip_cut_calls = r.dynamic_strip_cut_calls.load();
  result.observing = observation_enabled();
  result.observation_epoch = r.observation_epoch.load(std::memory_order_relaxed);
  result.observation_invalidations = r.observation_invalidations.load(std::memory_order_relaxed);
  result.list_lookup_calls = r.list_lookup_calls.load(std::memory_order_relaxed);
  result.list_cache_hits = r.list_cache_hits.load(std::memory_order_relaxed);
  result.list_registry_lookups = r.list_registry_lookups.load(std::memory_order_relaxed);
  result.idle_state_bypasses = r.idle_state_bypasses.load(std::memory_order_relaxed);
  result.idle_callback_bypasses = r.idle_callback_bypasses.load(std::memory_order_relaxed);
  result.queue_patch_plans = r.queue_patch_plans.load(std::memory_order_relaxed);
  result.queue_close_verified = r.close_forward_verified;
  result.close_endpoint_module = r.close_endpoint_module;
  result.close_endpoint_location = r.close_endpoint_location;
  result.reset_forward_verified = r.reset_forward_verified;
  result.reset_endpoint_module = r.reset_endpoint_module;
  result.reset_endpoint_location = r.reset_endpoint_location;
  result.reset_endpoint_kind = r.reset_endpoint_kind;
  result.conflicting_addon = r.conflicting_addon;
  result.device_proxied = r.device_proxied;
  for (unsigned i = 0; i < result.queue_outcomes.size(); ++i)
    result.queue_outcomes[i] = r.queue_outcomes[i].load(std::memory_order_relaxed);
  for (unsigned i = 0; i < result.queue_proof_refusals.size(); ++i)
    result.queue_proof_refusals[i] = r.queue_proof_refusals[i].load(std::memory_order_relaxed);
  result.queue_last_proof_flags = r.queue_last_proof_flags.load(std::memory_order_relaxed);
  for (unsigned i = 0; i < result.queue_prefix_blockers.size(); ++i)
    result.queue_prefix_blockers[i] = r.queue_prefix_blockers[i].load(std::memory_order_relaxed);
  for (unsigned i = 0; i < result.contention.size(); ++i)
    result.contention[i] = r.contention[i].load(std::memory_order_relaxed);
  result.deferred_lifecycle = r.deferred_lifecycle.load(std::memory_order_relaxed);
  result.admission_halted = r.admission_halted.load(std::memory_order_acquire);
  result.failure_rate_peak = r.failure_rate_peak.load(std::memory_order_relaxed);
  result.pass_no_targets = r.pass_no_targets.load(std::memory_order_relaxed);
  result.pass_unresolved_targets = r.pass_unresolved_targets.load(std::memory_order_relaxed);
  result.contended_invalidations = r.contended_invalidations.load(std::memory_order_relaxed);
  result.unobserved_admissions = r.unobserved_admissions.load(std::memory_order_relaxed);
  result.armed = r.armed.load(std::memory_order_acquire);
  result.frame_pulse = frame_pulse();
  result.backfill_open = r.live_backfill.load(std::memory_order_relaxed);
  result.backfill_classifications = r.backfill_classifications.load(std::memory_order_relaxed);
  result.backfill_unclassified = r.backfill_unclassified.load(std::memory_order_relaxed);
  result.backfill_unremembered = r.backfill_unremembered.load(std::memory_order_relaxed);
  const auto queues = queue_hook::total_statistics();
  result.queue_calls = queues.calls;
  result.queue_contended = queues.contended;
  result.list_refused_by = r.list_refused_by.load(std::memory_order_acquire);
  result.list_refusal_reason = r.list_refusal_reason.load(std::memory_order_relaxed);
  const auto changed = boundary::last_slot_change();
  result.changed_slot = changed.index;
  result.changed_slot_target = reinterpret_cast<std::uintptr_t>(changed.target);
  result.boundary_chained = r.boundary_chained.load(std::memory_order_relaxed);
  result.boundary_pending = r.boundary_pending.load(std::memory_order_relaxed);
  result.boundary_accepted = r.boundary_accepted.load(std::memory_order_relaxed);
  return result;
}
static std::vector<PfdTargetObservation> pfd_inventory_locked(Registry& r) {
  std::vector<PfdTargetObservation> result;
  for (const auto& [p, item] : r.resources) {
    (void)p;
    if (item->alive && profiles::matches_display(*r.profile, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                                                 static_cast<UINT>(item->desc.Format)))
      result.push_back({item->id, item->draws, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                        static_cast<UINT>(item->desc.Format), item->submission_activity.load()});
  }
  return result;
}
std::vector<DisplayCreationRecord> display_creation_records(std::uint64_t after) {
  std::vector<DisplayCreationRecord> result;
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  for (const auto& record : r.display_creations)
    if (record.serial > after)
      result.push_back(record);
  std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.serial < b.serial; });
  return result;
}
std::vector<std::pair<std::uint64_t, std::uint64_t>> display_feed_pairs() {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> result;
  for (const auto& slot : registry().display_feeds)
    if (const auto value = slot.load(std::memory_order_relaxed))
      result.emplace_back(value >> 32, value & 0xffffffffull);
  return result;
}
void display_snapshot_failure(const char*& step, long& code) noexcept {
  step = registry().snapshot_failure.load(std::memory_order_relaxed);
  code = registry().snapshot_failure_code.load(std::memory_order_relaxed);
}
std::vector<DisplayResourceRecord> display_resource_records() {
  std::vector<DisplayResourceRecord> result;
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  for (const auto& [native, item] : r.resources)
    if (item->alive && item->display_shape)
      result.push_back({item->id, reinterpret_cast<std::uint64_t>(native), item->draws.load(std::memory_order_relaxed),
                        item->submission_activity.load(std::memory_order_relaxed), static_cast<unsigned>(item->desc.Width),
                        item->desc.Height, item->desc.MipLevels, static_cast<unsigned>(item->desc.Format)});
  return result;
}
const RenderTargetSequence& render_target_creation_sequence() noexcept {
  return render_target_sequence();
}
const RenderTargetShapes& render_target_shape_inventory() noexcept {
  return render_target_shapes();
}
std::vector<PfdTargetObservation> pfd_inventory() {
  std::vector<PfdTargetObservation> result;
  {
    auto& r = registry();
    const WorkerRegistryLock lock(r);
    result = pfd_inventory_locked(r);
  }
  // The numeric snapshot owns no native references; UI ranking does not need
  // the registry lock. Never truncate the inventory (the routing choices).
  std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.draws > b.draws; });
  return result;
}
void service_live_backfill(std::uint64_t now, std::size_t) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  if (!r.live_backfill.load(std::memory_order_relaxed))
    return;
  // The registry, not the previous UI snapshot, decides whether the set exists.
  // Cockpit textures often already exist when the bridge attaches and are first
  // used after LiveBackfillAdmitMs. Closing the scan then leaves the dropdown empty.
  if (!backfill_resources_ready(r)) {
    if (!r.backfill_started_ms)
      r.backfill_started_ms = now ? now : 1;
    // LiveBackfillAdmitMs used to stop this scan. Textures first used after
    // that budget never reached the dropdown, so an incomplete set stays open.
    return;
  }
  maybe_stop_live_backfill(r);
  if (!r.live_backfill.load(std::memory_order_relaxed))
    return;
  if (!r.backfill_inventory_ms)
    r.backfill_inventory_ms = now ? now : 1;
  // Set present; keep associating RTVs. Do not freeze stamps or calibration
  // once the profile's displays are visible.
  if (now >= r.backfill_inventory_ms && now - r.backfill_inventory_ms >= LiveBackfillAssociateMs)
    r.live_backfill.store(false, std::memory_order_relaxed);
}
namespace {
void release_shadow_buffer(ID3D12Resource* buffer) noexcept {
  if (!buffer)
    return;
  const OwnedWork guard;
  buffer->Release();
}
// Worker: keeps a shadow buffer for each routed side's camera area, so a camera
// can start on queue copies at once, and frees it when the side has no display
// any more and no shadow uses it. Sends a side back to direct stamps when queue
// copies leave an instrument write uncovered although the camera has a picture
// ready. Buffers are created and released without the registry lock; recorded
// packets hold their own references.
void service_display_shadows(Registry& r, const runtime::QueuePatchConfig& config) noexcept {
  using Mode = Registry::ShadowMode;
  runtime::QueuePatchSnapshot patches;
  runtime::try_snapshot_queue_patches(r.key, config.generation, patches);
  const auto now = GetTickCount64();
  for (unsigned side = 0; side < MaxDisplaySides; ++side) {
    ID3D12Resource* released = nullptr;
    ID3D12Device* device = nullptr;
    D3D12_RECT area{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    {
      const WorkerRegistryLock lock(r);
      auto& shadow = r.shadows[side];
      const auto mode = update_shadow(r, side, now);
      const auto& target = r.selected_resources[side];
      // Only a display that repaints partially keeps a shadow buffer.
      if (target && target->alive && display_item(r, *target) && config.formats[side] != DXGI_FORMAT_UNKNOWN && r.profile &&
          r.profile->partial_repaint[side]) {
        area = shadow_area(r, side, *target);
        format = config.formats[side];
        const auto bytes = std::uint64_t(area.right - area.left) * std::uint64_t(area.bottom - area.top) * 4;
        if (area.right <= area.left || area.bottom <= area.top || bytes > kShadowMaxBytes)
          format = DXGI_FORMAT_UNKNOWN;
      }
      const bool in_use = mode == Mode::queue || mode == Mode::restoring || (mode == Mode::direct && shadow.saved);
      if (shadow.buffer && !in_use && !shadow_fits(shadow, area, format)) {
        released = std::exchange(shadow.buffer, nullptr);
        refresh_planner_fast_state(r);
      }
      if (!shadow.buffer && format != DXGI_FORMAT_UNKNOWN && r.device)
        device = r.device;
      if (shadow.mode == Mode::queue) {
        const bool uncovered =
            shadow.target->content_serial.load(std::memory_order_acquire) != shadow.target->covered_serial.load(std::memory_order_acquire);
        if (!uncovered || !(patches.ready_mask & (1u << side))) {
          shadow.uncovered_ms = 0;
        } else if (!shadow.uncovered_ms) {
          shadow.uncovered_ms = now;
        } else if (now - shadow.uncovered_ms > kShadowCoverMs) {
          r.shadow_fallbacks.fetch_add(1, std::memory_order_relaxed);
          shadow.mode = Mode::direct;
          shadow.fallback = true;
          shadow.clean = false;
          refresh_planner_fast_state(r);
        }
      }
    }
    release_shadow_buffer(released);
    if (!device)
      continue;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = static_cast<UINT64>(area.right - area.left);
    texture.Height = static_cast<UINT>(area.bottom - area.top);
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = format;
    texture.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    ID3D12Resource* buffer = nullptr;
    {
      const OwnedWork guard;
      device->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
      D3D12_HEAP_PROPERTIES heap{};
      heap.Type = D3D12_HEAP_TYPE_DEFAULT;
      heap.CreationNodeMask = heap.VisibleNodeMask = 1;
      D3D12_RESOURCE_DESC desc{};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      desc.Width = bytes;
      desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
      desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      if (bytes && bytes != UINT64_MAX &&
          FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&buffer))))
        buffer = nullptr;
    }
    {
      const WorkerRegistryLock lock(r);
      auto& shadow = r.shadows[side];
      if (buffer && !shadow.buffer && r.device == device) {
        shadow.buffer = std::exchange(buffer, nullptr);
        shadow.footprint = footprint;
        refresh_planner_fast_state(r);
      }
    }
    release_shadow_buffer(buffer);
  }
}
}  // namespace
void service_display_patches() noexcept {
  auto& r = registry();
  runtime::QueuePatchConfig config;
  {
    const WorkerRegistryLock lock(r);
    if (!r.ready)
      return;
    refresh_selected(r);
    config.generation = r.queue_patch_generation.load(std::memory_order_acquire);
    config.profile = r.profile->id;
    for (unsigned side = 0; side < r.profile->sides && side < MaxDisplaySides; ++side) {
      const auto& target = r.selected_resources[side];
      if (!target || !display_item(r, *target))
        continue;
      View owned_encoding;
      owned_encoding.resource = target;
      owned_encoding.recovered = true;
      config.formats[side] = output_format(owned_encoding);
      if (config.formats[side] == DXGI_FORMAT_UNKNOWN)
        continue;
      // A set-up aircraft's patch is the size of the texture each side uses.
      config.sizes[side] = {static_cast<unsigned>(target->desc.Width), target->desc.Height};
      config.camera_mask |= r.active_mask & (1u << side);
      config.waiting_mask |= r.active_mask & r.waiting_mask & (1u << side);
      config.door_mask |= r.active_mask & r.door_mask & (1u << side);
      config.calibration_mask |= r.calibration_mask & (1u << side);
    }
  }
  runtime::configure_queue_patches(r.key, config);
  service_display_shadows(r, config);
}
namespace {
// Typed copy format for an 8-bit display, or UNKNOWN when it cannot be read back.
DXGI_FORMAT snapshot_copy_format(DXGI_FORMAT format, bool& bgra) noexcept {
  switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      bgra = false;
      return format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : format;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      bgra = true;
      return format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM : format;
    default:
      return DXGI_FORMAT_UNKNOWN;
  }
}
// Registry lock held. Clears the request and returns its buffer, which the
// caller releases after the lock; a recorded packet keeps its own lease.
ID3D12Resource* take_snapshot(Registry& r) noexcept {
  auto* buffer = std::exchange(r.snapshot.buffer, nullptr);
  r.snapshot.target.reset();
  r.snapshot.planned_ms = r.snapshot.requested_ms = r.snapshot.plans = 0;
  refresh_planner_fast_state(r);
  return buffer;
}
void release_snapshot_buffer(ID3D12Resource* buffer) noexcept {
  if (!buffer)
    return;
  const OwnedWork guard;
  buffer->Release();
}
}  // namespace
DisplaySnapshotResult request_display_snapshot(std::uint64_t id, std::uint64_t now) noexcept {
  auto& r = registry();
  std::shared_ptr<Resource> target;
  ID3D12Device* device = nullptr;
  ID3D12Resource* previous = nullptr;
  {
    const WorkerRegistryLock lock(r);
    previous = take_snapshot(r);
    device = r.ready && id ? r.device : nullptr;
    for (const auto& [native, item] : r.resources) {
      (void)native;
      if (device && item->alive && item->id == id && item->display_shape) {
        target = item;
        break;
      }
    }
  }
  release_snapshot_buffer(previous);
  if (!target || !device)
    return DisplaySnapshotResult::unavailable;
  auto desc = target->desc;
  bool bgra = false;
  const auto format = snapshot_copy_format(desc.Format, bgra);
  if (format == DXGI_FORMAT_UNKNOWN || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
      desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height || desc.Width * desc.Height * 4 > kDisplaySnapshotMaxBytes)
    return DisplaySnapshotResult::unsupported;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  UINT64 bytes = 0;
  desc.MipLevels = 1;
  device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  if (!bytes || bytes == UINT64_MAX)
    return DisplaySnapshotResult::unsupported;
  footprint.Footprint.Format = format;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC buffer_desc{};
  buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buffer_desc.Width = bytes;
  buffer_desc.Height = buffer_desc.DepthOrArraySize = buffer_desc.MipLevels = buffer_desc.SampleDesc.Count = 1;
  buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ID3D12Resource* buffer = nullptr;
  r.snapshot_failure.store("", std::memory_order_relaxed);
  {
    const OwnedWork guard;
    const auto created = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&buffer));
    if (FAILED(created)) {
      r.snapshot_failure_code.store(created, std::memory_order_relaxed);
      r.snapshot_failure.store("create_readback_buffer", std::memory_order_relaxed);
      return DisplaySnapshotResult::failed;
    }
  }
  {
    const WorkerRegistryLock lock(r);
    previous = take_snapshot(r);
    if (target->alive && r.ready) {
      r.snapshot.target = std::move(target);
      r.snapshot.buffer = std::exchange(buffer, nullptr);
      r.snapshot.footprint = footprint;
      r.snapshot.bgra = bgra;
      r.snapshot.serial = ++r.snapshot_serials;
      r.snapshot.plans = 0;
      r.snapshot.requested_ms = now ? now : 1;
      refresh_planner_fast_state(r);
    }
  }
  // A buffer still held here was not stored: the texture went away meanwhile.
  const auto result = buffer ? DisplaySnapshotResult::lost : DisplaySnapshotResult::pending;
  release_snapshot_buffer(previous);
  release_snapshot_buffer(buffer);
  return result;
}
DisplaySnapshotPoll poll_display_snapshot(std::uint64_t now) noexcept {
  auto& r = registry();
  DisplaySnapshotPoll poll;
  ID3D12Resource* buffer = nullptr;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  bool bgra = false;
  {
    const WorkerRegistryLock lock(r);
    auto& snapshot = r.snapshot;
    if (!snapshot.buffer || !snapshot.target)
      return poll;
    poll.id = snapshot.target->id;
    poll.width = static_cast<unsigned>(snapshot.target->desc.Width);
    poll.height = snapshot.target->desc.Height;
    poll.format = static_cast<unsigned>(snapshot.target->desc.Format);
    poll.plans = snapshot.plans;
    if (snapshot.plans && r.snapshot_completed.load(std::memory_order_acquire) >= (snapshot.serial << 8 | snapshot.plans)) {
      footprint = snapshot.footprint;
      bgra = snapshot.bgra;
      buffer = take_snapshot(r);
    } else if (!snapshot.target->alive || !r.ready) {
      poll.result = DisplaySnapshotResult::lost;
    } else if (now >= snapshot.requested_ms && now - snapshot.requested_ms > kDisplaySnapshotTimeoutMs) {
      poll.result = DisplaySnapshotResult::timeout;
    } else {
      poll.result = DisplaySnapshotResult::pending;
      return poll;
    }
    if (!buffer)
      buffer = take_snapshot(r);
  }
  if (poll.result != DisplaySnapshotResult::none) {
    release_snapshot_buffer(buffer);
    return poll;
  }
  // The covering fence has passed, so the CPU can read the copy without waiting.
  std::uint8_t* bytes = nullptr;
  const auto& layout = footprint.Footprint;
  // The last row has no pitch padding after it: end at its last texel.
  const D3D12_RANGE readable{
      static_cast<SIZE_T>(footprint.Offset),
      static_cast<SIZE_T>(footprint.Offset + std::uint64_t{layout.RowPitch} * (layout.Height - 1) + std::uint64_t{layout.Width} * 4)};
  poll.result = DisplaySnapshotResult::failed;
  const auto mapped = buffer->Map(0, &readable, reinterpret_cast<void**>(&bytes));
  r.snapshot_failure_code.store(mapped, std::memory_order_relaxed);
  r.snapshot_failure.store(FAILED(mapped) || !bytes ? "map" : "downsample", std::memory_order_relaxed);
  if (SUCCEEDED(mapped) && bytes) {
    try {
      poll.image =
          downsample_snapshot(bytes + footprint.Offset, layout.RowPitch, layout.Width, layout.Height, bgra, kDisplaySnapshotMaxEdge);
      // Every picture is also read for panel marks, before it is shrunk.
      LARGE_INTEGER frequency{}, begin{}, end{};
      QueryPerformanceFrequency(&frequency);
      QueryPerformanceCounter(&begin);
      poll.mark_count = panel_marks::find_marks(bytes + footprint.Offset, layout.RowPitch, static_cast<unsigned>(layout.Width),
                                                layout.Height, bgra, poll.marks.data(), poll.marks.size());
      QueryPerformanceCounter(&end);
      poll.mark_us = frequency.QuadPart ? static_cast<std::uint64_t>((end.QuadPart - begin.QuadPart) * 1000000 / frequency.QuadPart) : 0;
      if (poll.image.width)
        poll.result = DisplaySnapshotResult::ready;
    } catch (...) {
      poll.image = {};
    }
    const D3D12_RANGE written{};
    buffer->Unmap(0, &written);
  }
  release_snapshot_buffer(buffer);
  return poll;
}
void set_named_targets(const std::array<std::uint64_t, MaxDisplaySides>& ids) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  if (ids == r.named_targets)
    return;
  const auto previous = r.named_targets;
  r.named_targets = ids;
  bool needs_rtv = false;
  for (unsigned side = 0; r.profile && side < r.profile->sides && side < MaxDisplaySides; ++side) {
    const auto id = ids[side];
    if (!id || id == previous[side])
      continue;
    for (const auto& [native, item] : r.resources) {
      if (!item || item->id != id)
        continue;
      if (!side_display_item(r, side, *item))
        break;
      remember_backfill_display(r, native);
      bool has_rtv = false;
      for (const auto& [handle, view] : r.rtvs) {
        (void)handle;
        if (view.resource == item && !view.mip) {
          has_rtv = true;
          break;
        }
      }
      if (!has_rtv)
        needs_rtv = true;
      break;
    }
  }
  if (needs_rtv) {
    if (!r.live_backfill.load(std::memory_order_relaxed))
      rearm_live_backfill(r);
    else
      r.backfill_inventory_ms = 0;
  } else {
    maybe_stop_live_backfill(r);
  }
}
void set_panel_discovery(bool on, bool hold_backfill) noexcept {
  if (panel_discovery_on.load(std::memory_order_relaxed) == on && panel_backfill_hold.load(std::memory_order_relaxed) == hold_backfill)
    return;
  const bool was_on = panel_discovery_on.exchange(on, std::memory_order_relaxed);
  const bool was_hold = panel_backfill_hold.exchange(hold_backfill, std::memory_order_relaxed);
  if ((on && !was_on) || (hold_backfill && !was_hold)) {
    // Panel textures that already exist join on their next render-target
    // transition: forget what the live scan has seen and reopen it.
    auto& r = registry();
    const WorkerRegistryLock lock(r);
    rearm_live_backfill(r);
  } else if (!hold_backfill && was_hold) {
    auto& r = registry();
    const WorkerRegistryLock lock(r);
    maybe_stop_live_backfill(r);
  }
}
bool panel_discovery() noexcept {
  return panel_discovery_on.load(std::memory_order_relaxed);
}
bool assign_targets(std::uint64_t left, std::uint64_t right, std::uint64_t lower) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  const bool separate = profiles::separate_lower_texture(*r.profile);
  if (!separate)
    lower = 0;
  bool l = !left, rr = !right, lw = !lower;
  const Resource* left_res = nullptr;
  for (const auto& [p, item] : r.resources) {
    (void)p;
    if (!item->alive || !profiles::matches_display(*r.profile, static_cast<UINT>(item->desc.Width), item->desc.Height, item->desc.MipLevels,
                                                   static_cast<UINT>(item->desc.Format)))
      continue;
    if (item->id == left)
      left_res = item.get();
    l |= item->id == left;
    rr |= item->id == right;
    lw |= item->id == lower;
  }
  if (!l || !rr || !lw || (lower && (lower == left || lower == right)))
    return false;
  // One texture holds every single-display side; either id selects it. A
  // separate lower texture is released first so it cannot block that choice.
  const auto previous_lower = r.routes.targets[2];
  const bool previous_explicit = r.routes.lower_explicit();
  if (separate)
    r.routes.select_lower(0);
  const auto fitted_disjoint = [&] {
    if (r.profile->display_layout != profiles::DisplayLayout::fitted || !left || left != right || !left_res)
      return false;
    const auto w = static_cast<unsigned>(left_res->desc.Width), h = left_res->desc.Height;
    return profiles::disjoint_rects(r.profile->areas[0], r.profile->areas[1]) &&
           profiles::disjoint_rects(profiles::side_rect(*r.profile, 0, w, h), profiles::side_rect(*r.profile, 1, w, h));
  };
  bool assigned = r.profile->display_layout == profiles::DisplayLayout::shared_texture
                      ? (!left || !right || left == right) && r.routes.select_single(left ? left : right, separate)
                      : r.routes.select_explicit({left, right}, fitted_disjoint());
  if (separate) {
    assigned = assigned && r.routes.select_lower(lower);
    // A refused choice puts an explicit lower back; a named one returns
    // with the next naming pass.
    if (!assigned && previous_lower && !r.routes.targets[2] && previous_explicit)
      r.routes.select_lower(previous_lower);
  }
  if (assigned && live_display_rtvs(r) != live_display_resources(r))
    rearm_live_backfill(r);
  refresh_selected(r);
  return assigned;
}
void set_calibration(unsigned mask, unsigned budget) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  r.calibration_mask = mask & profiles::side_mask(*r.profile);
  refresh_selected(r);
  r.calibration_budget.set_limit(budget);
}
void set_target_mask(unsigned mask) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  r.active_mask = mask & profiles::side_mask(*r.profile);
  refresh_selected(r);
}
void set_waiting_mask(unsigned mask) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  r.waiting_mask = mask & profiles::side_mask(*r.profile);
  refresh_selected(r);
}
void set_door_mask(unsigned mask) noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  r.door_mask = mask & profiles::side_mask(*r.profile);
  refresh_selected(r);
}
std::array<std::uint64_t, MaxDisplaySides> target_ids() noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  return r.routes.targets;
}
unsigned named_target_mask() noexcept {
  auto& r = registry();
  const WorkerRegistryLock lock(r);
  unsigned mask = 0;
  for (unsigned side = 0; side < MaxDisplaySides; ++side)
    mask |= r.routes.named(side) ? 1u << side : 0u;
  return mask;
}
void reset_display_session() noexcept {
  auto& r = registry();
  // The same order is used by list registration. Do not mutate
  // recording-local proofs from this control thread: atomically exclude old
  // recordings until an actual native Reset observes the new session.
  const std::lock_guard observation_lock(r.observation_mutex);
  runtime::manager().set_capture_enabled(false);
  const auto previous = r.observation_epoch.load(std::memory_order_acquire);
  const auto increment = (previous & 1u) ? 1u : 2u;
  const auto next = previous && previous <= UINT64_MAX - increment ? previous + increment : 0;
  r.observation_epoch.store(next, std::memory_order_release);
  r.session_recording_floor.store(next ? next : UINT64_MAX, std::memory_order_release);
  r.observation_invalidations.fetch_add(1, std::memory_order_relaxed);
  const WorkerRegistryLock lock(r);
  r.active_mask = r.calibration_mask = 0;
  // A new aircraft's displays are not the ones the shadows hold.
  for (auto& shadow : r.shadows)
    forget_shadow(shadow);
  r.routes.reset();
  for (const auto& [native, item] : r.resources) {
    (void)native;
    item->draws.store(0, std::memory_order_relaxed);
    item->submission_activity.store(0, std::memory_order_relaxed);
  }
  for (auto i = r.rtvs.begin(); i != r.rtvs.end();) {
    if (i->second.recovered) {
      account_view(i->second, false);
      i = r.rtvs.erase(i);
    } else
      ++i;
  }
  r.rtv_index.erase_recovered();
  rearm_live_backfill(r);
  // Even an already empty/off setup must invalidate its published patch.
  r.queue_patch_generation.fetch_add(1, std::memory_order_release);
  refresh_selected(r);
}
void set_aircraft_profile(std::uint32_t id) noexcept {
  const auto* profile = profiles::find(id);
  if (!profile)
    return;
  auto& r = registry();
  {
    const WorkerRegistryLock lock(r);
    const bool same_profile = r.ready && r.profile && r.profile->id == id;
    const auto now = GetTickCount64();
    r.active_mask = r.calibration_mask = 0;
    r.named_targets = {};
    // Display-choice updates on the same profile keep confirmed shadows
    // restoring so the old region or panel clears before re-binding.
    for (unsigned side = 0; side < MaxDisplaySides; ++side) {
      auto& shadow = r.shadows[side];
      if (shadow.saved && !shadow.confirmed && r.shadow_completed[side].load(std::memory_order_acquire) >= shadow.first_save_serial)
        shadow.confirmed = true;
      if (same_profile && shadow.mode != Registry::ShadowMode::off && shadow.saved && shadow.confirmed && shadow.target &&
          shadow.target->alive) {
        if (shadow.mode != Registry::ShadowMode::restoring) {
          shadow.mode = Registry::ShadowMode::restoring;
          shadow.started_ms = now ? now : 1;
          shadow.restore_serial = 0;
          shadow.retake_queue = nullptr;
        }
      } else {
        forget_shadow(shadow);
      }
    }
    // This entry point starts an explicit aircraft/profile session, including a
    // reload of the same adapter. Ordinary texture replacement uses forget().
    r.routes.reset();
    r.profile = profile;
    // Retry discovery from fresh activity and fresh late-bind evidence. Keep
    // creation-proven native identities/descriptors: discarding those would
    // turn an otherwise valid resident bridge into another blind late attach.
    for (const auto& [native, item] : r.resources) {
      (void)native;
      if (item->alive) {
        item->draws.store(0, std::memory_order_relaxed);
        item->submission_activity.store(0, std::memory_order_relaxed);
      }
    }
    std::erase_if(r.rtvs, [](const auto& entry) { return entry.second.recovered; });
    r.rtv_index.erase_recovered();
    rearm_live_backfill(r);
    refresh_selected(r);
  }
  if (!runtime::set_patch_profile(r.key, id))
    error("private_patch_profile_failed");
}
// Worker-side completion of lifecycle work a simulator thread skipped.
void drain_deferred_lifecycle(Registry& r) {
  DeferredHandoffRetirement retirement;
  while (r.deferred_handoff.pop(retirement))
    scene_handoff().unregister_resource(retirement.key, retirement.handle);
  if (r.deferred_handoff.take_overflow()) {
    // Unknown retirements: a zero handle is the handoff's global lifecycle
    // event, invalidating every open match and publication without touching a
    // native object. Later creations re-register their own handles.
    scene_handoff().unregister_resource(r.key, 0);
  }
  DeferredSourceCandidate candidate;
  std::array<DeferredSourceCandidate, 8> retry{};
  unsigned retries = 0;
  while (r.deferred_sources.pop(candidate)) {
    const auto found = r.resources.find(candidate.native);
    if (found == r.resources.end() || !found->second->alive || found->second->id != candidate.id)
      continue;  // Retired since; its tombstone already reached the manager.
    if (!runtime::manager().register_source_candidate(r.key, candidate.native, candidate.id, found->second->desc, candidate.initial) &&
        SceneCaptureManager::last_call_contended() && retries < retry.size())
      retry[retries++] = candidate;  // The manager was busy even for the worker's budget; next pass.
  }
  for (unsigned i = 0; i < retries; ++i)
    r.deferred_sources.push(retry[i]);
  (void)r.deferred_sources.take_overflow();  // Lost candidates register on their next use.
  if (r.views_stale.exchange(false, std::memory_order_acq_rel)) {
    // Same recovery as descriptor-range refusal: forget every view and relearn
    // display associations from live binds. No recording proof is touched.
    clear_views(r);
    r.dsvs.clear();
    rearm_live_backfill(r);
  }
  drain_deferred_settlements(r);
  if (r.settlement_stale.exchange(false, std::memory_order_acq_rel)) {
    // Rows were lost: forget every settled display state. covered_serial is
    // left behind content_serial on purpose, so the next observed Close that
    // records a restorable state re-arms the quiet-Execute cover at once
    // instead of leaving the armed instrument uncovered until a new write.
    for (const auto& [native, item] : r.resources) {
      (void)native;
      item->settled_state.store(Resource::kSettledStateUnknown, std::memory_order_release);
    }
  }
}
// Outside the registry lock: the boundary takes its own control lock, as a
// registration does after ensure_list has released the registry.
void service_render_boundary() noexcept {
  auto& r = registry();
  if (!r.ready)
    return;
  const auto chain = boundary::service_chained_slots();
  r.boundary_chained.store(chain.chained, std::memory_order_relaxed);
  r.boundary_pending.store(chain.pending, std::memory_order_relaxed);
  if (chain.accepted)
    r.boundary_accepted.fetch_add(static_cast<std::uint64_t>(__builtin_popcount(chain.accepted)), std::memory_order_relaxed);
}
void discover_pfds(std::uint64_t now) noexcept {
  observe_safely([&] {
    auto& r = registry();
    const WorkerRegistryLock lock(r);
    drain_deferred_lifecycle(r);
    // A map can hold a dead entry only after a retirement of its kind: new
    // entries are live objects or copies of entries still mapped, all under
    // this lock. Each count is loaded before its sweep and that loaded value
    // kept, so a retirement after the load makes the next call sweep.
    const auto retired_since_sweep = [&r](Retired kind) noexcept {
      const auto k = static_cast<unsigned>(kind);
      const auto count = r.retired[k].load(std::memory_order_acquire);
      return std::exchange(r.swept[k], count) != count;
    };
    const bool resources = retired_since_sweep(Retired::resources), roots = retired_since_sweep(Retired::roots),
               lists = retired_since_sweep(Retired::lists);
    for (auto i = r.resources.begin(); resources && i != r.resources.end();) {
      if (!i->second->alive) {
        r.routes.forget(i->second->id);
        i = r.resources.erase(i);
      } else
        ++i;
    }
    if (roots)
      std::erase_if(r.roots, [](const auto& p) { return !p.second->alive; });
    if (lists) {
      std::erase_if(r.lists, [](const auto& p) { return !p.second->alive; });
      r.list_index.erase_retired();
    }
    if (resources)
      r.resource_index.erase_retired();
    for (auto i = r.rtvs.begin(); resources && i != r.rtvs.end();) {
      if (!i->second.resource || !i->second.resource->alive) {
        account_view(i->second, false);
        i = r.rtvs.erase(i);
      } else
        ++i;
    }
    if (resources)
      r.rtv_index.erase_retired();
    // Displays are named by their panel marks only (bridge_main.cpp
    // service_mark_identity): live textures of this profile's display shape,
    // adopted per live named side as each resolves. Naming is automatic selection,
    // so Auto detect off (now == 0) leaves it out.
    if (now) {
      std::array<std::uint64_t, MaxDisplaySides> named{};
      std::array<const Resource*, MaxDisplaySides> named_resources{};
      bool usable = false;
      for (unsigned side = 0; side < r.profile->sides && side < MaxDisplaySides; ++side) {
        if (!r.profile->panel_textures[side][0])
          continue;
        const auto id = r.named_targets[side];
        bool live = false;
        const Resource* live_res = nullptr;
        if (id)
          for (const auto& [native, item] : r.resources) {
            (void)native;
            if (item->id == id) {
              live = side_display_item(r, side, *item);
              if (live)
                live_res = item.get();
              break;
            }
          }
        named[side] = live ? id : 0;
        named_resources[side] = live_res;
        usable = usable || live;
      }
      if (usable) {
        if (r.profile->display_layout == profiles::DisplayLayout::fitted) {
          for (unsigned side = 1; side < r.profile->sides && side < MaxDisplaySides; ++side) {
            if (!named[side] || !named_resources[side])
              continue;
            const auto w = static_cast<unsigned>(named_resources[side]->desc.Width), h = named_resources[side]->desc.Height;
            for (unsigned earlier = 0; earlier < side; ++earlier) {
              if (named[earlier] != named[side])
                continue;
              if (!profiles::disjoint_rects(r.profile->areas[earlier], r.profile->areas[side]) ||
                  !profiles::disjoint_rects(profiles::side_rect(*r.profile, earlier, w, h), profiles::side_rect(*r.profile, side, w, h))) {
                named[side] = 0;
                break;
              }
            }
          }
        }
        r.routes.adopt_named(named, r.profile->sides);
      }
    }
    refresh_selected(r);
  });
}
}  // namespace taxi_camera::standalone
