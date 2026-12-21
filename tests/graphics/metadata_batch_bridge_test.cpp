// Exercise actual production metadata handlers without a simulator or GPU.
#define TAXI_METADATA_BATCH_VALIDATION
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>
#include "../../src/bridge/d3d12_bridge.cpp"
#include "../../src/profiles/discovered.hpp"

namespace {
unsigned checks{};
void require(bool value, const char* message) {
  ++checks;
  if (!value)
    throw std::runtime_error(message);
}

// Only the three IUnknown ABI slots are exercised by device identity checks.
// Own stand-ins let the CPU fixture count COM traffic without a native device.
struct Identity final : IUnknown {
  Identity* canonical = this;
  unsigned queries = 0;
  ULONG references = 1;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    ++queries;
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown))
      return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(canonical);
    canonical->AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
  ULONG STDMETHODCALLTYPE Release() override { return --references; }
  ID3D12Device* device() { return reinterpret_cast<ID3D12Device*>(static_cast<IUnknown*>(this)); }
};
unsigned simple_forwards{}, range_forwards{};
void STDMETHODCALLTYPE
forward_simple(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE) {
  ++simple_forwards;
}
void STDMETHODCALLTYPE forward_ranges(ID3D12Device*,
                                      UINT,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                      const UINT*,
                                      UINT,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                      const UINT*,
                                      D3D12_DESCRIPTOR_HEAP_TYPE) {
  ++range_forwards;
}
void descriptor_identity_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  Identity expected, alias, foreign;
  alias.canonical = &expected;
  r.device = expected.device();
  r.ready = true;
  require(win::same_device(expected.device()) && expected.queries == 0, "Exact retained interface incurred COM identity traffic");
  require(win::same_device(alias.device()) && alias.queries == 1 && expected.queries == 1,
          "Alternate interface did not retain canonical IUnknown identity proof");
  require(!win::same_device(foreign.device()) && !win::same_device(nullptr), "Foreign/null device admitted");
  require(expected.references == 1 && alias.references == 1 && foreign.references == 1, "Identity checks leaked COM references");
  win::descriptor_copy_simple.original = reinterpret_cast<void*>(&forward_simple);
  win::descriptor_copy.original = reinterpret_cast<void*>(&forward_ranges);
  const auto expected_queries = expected.queries, foreign_queries = foreign.queries;
  for (auto type : {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER}) {
    win::descriptors_simple(foreign.device(), 1, {0x100}, {0x200}, type);
    win::descriptors(foreign.device(), 0, nullptr, nullptr, 0, nullptr, nullptr, type);
  }
  require(simple_forwards == 2 && range_forwards == 2, "Irrelevant descriptor calls were not forwarded exactly once");
  require(expected.queries == expected_queries && foreign.queries == foreign_queries,
          "Irrelevant descriptor heaps incurred COM identity queries");
  r.dsv_stride = 32;
  r.dsvs[0x200] = DXGI_FORMAT_D32_FLOAT;
  win::descriptors_simple(expected.device(), 1, {0x100}, {0x200}, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  require(r.dsvs[0x100] == DXGI_FORMAT_D32_FLOAT, "Fast identity path lost selected-device DSV metadata");
  r.dsvs.erase(0x100);
  win::descriptors_simple(foreign.device(), 1, {0x100}, {0x200}, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  require(!r.dsvs.contains(0x100), "Foreign descriptor copy contaminated metadata");
  const D3D12_CPU_DESCRIPTOR_HANDLE destination{0x100}, source{0x200};
  win::descriptors(alias.device(), 1, &destination, nullptr, 1, &source, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  require(r.dsvs[0x100] == DXGI_FORMAT_D32_FLOAT, "Alternate canonical interface lost range-copy metadata");
  require(simple_forwards == 4 && range_forwards == 3, "Relevant descriptor calls were not forwarded exactly once");
  require(expected.references == 1 && alias.references == 1 && foreign.references == 1, "Descriptor observation leaked COM references");
  r.dsvs.clear();
  r.ready = false;
  r.device = nullptr;
  win::descriptor_copy_simple.original = nullptr;
  win::descriptor_copy.original = nullptr;
}
void submission_close_endpoint_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_verified = r.close_forward_verified;
  const auto old_key = r.key;
  const auto* old_profile = r.profile;
  auto item = std::make_shared<win::List>();
  item->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x770000);
  item->id = 770;
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x880000);
  target->id = 880;
  target->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->desc.DepthOrArraySize = 1;
  target->desc.MipLevels = 5;
  target->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  target->desc.SampleDesc.Count = 1;
  target->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  item->submission_proof.reset(1, true);
  item->submission_proof.observe_legacy({reinterpret_cast<std::uint64_t>(target->native), target->id}, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_COMMON, 0);
  item->submission_proof.gpu_work();  // Same original list consumes the display after the leading exit.
  item->submission_proof.close(1, true);
  item->closed_recording.store(1, std::memory_order_release);
  r.lists[item->native] = item;
  target->display_shape = target->display_shape || win::display_shaped(target->desc);  // As admission decides it.
  r.resources[target->native] = target;
  r.profile = &taxi_camera::profiles::A380;
  r.ready = true;
  r.key = 0;  // No runtime device/patch exists. Tokens above must never reach COM.
  ID3D12CommandList* batch[]{item->native};
  const auto previous_plans = r.queue_patch_plans.load();
  {
    r.close_forward_verified = false;
    taxi_camera::SceneCaptureManager::DisplaySubmissionPlan plan;
    win::plan_display_submission(nullptr, nullptr, 1, batch, plan);
    require(!plan.count && !plan.current() && !target->submission_activity && r.queue_patch_plans == previous_plans,
            "Unverified downstream Close admitted a plan or submission activity despite incomplete final-work proof");
  }
  {
    r.close_forward_verified = true;
    taxi_camera::SceneCaptureManager::DisplaySubmissionPlan plan;
    win::plan_display_submission(nullptr, nullptr, 1, batch, plan);
    require(target->submission_activity == 1 && !target->draws,
            "Verified native Close did not credit leading-exit evidence before later work independently of native draws");
    require(!plan.count && !plan.current() && r.queue_patch_plans == previous_plans,
            "Metadata-only fixture manufactured an owned GPU plan without a ready patch");
  }
  r.lists.erase(item->native);
  r.resources.erase(target->native);
  r.key = old_key;
  r.profile = old_profile;
  r.close_forward_verified = old_verified;
  r.ready = old_ready;
  std::puts("PASS submission Close endpoint: unknown forwarding chain refuses plans/activity; native endpoint credits proven exits.");
}
void submission_profile_filter_checks() {
  namespace win = taxi_camera::standalone;
  using Proof = win::PfdSubmissionProof;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_backfill = r.live_backfill.exchange(false);
  const auto old_epoch = r.observation_epoch.load();
  r.observation_epoch = 2;  // Metadata remains observed without PFD runtime/COM traffic.
  r.ready = true;
  std::array<std::uint64_t, win::Registry::DisplayFilterWords> old_filter{};
  for (std::size_t i = 0; i < old_filter.size(); ++i)
    old_filter[i] = r.display_filter[i].exchange(UINT64_MAX);  // Force every negative-filter lookup to collide.
  auto list = std::make_shared<win::List>();
  list->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x991000);
  list->id = 991;
  list->ready = true;
  r.lists[list->native] = list;
  std::vector<std::shared_ptr<win::Resource>> resources;
  const auto make_resource = [&](UINT16 mips, DXGI_FORMAT format) {
    auto item = std::make_shared<win::Resource>();
    item->id = 10000 + resources.size();
    item->native = reinterpret_cast<ID3D12Resource*>(0xa00000 + resources.size() * 0x100);
    item->desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D,     0, 768, 1024, 1, mips, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    item->display_shape = item->display_shape || win::display_shaped(item->desc);  // As admission decides it.
    r.resources[item->native] = item;
    resources.push_back(item);
    return item;
  };
  const auto target = make_resource(5, DXGI_FORMAT_R8G8B8A8_UNORM);
  const Proof::Key key{reinterpret_cast<std::uint64_t>(target->native), target->id};
  const auto observe = [&](const std::shared_ptr<win::Resource>& resource, UINT mip,
                           D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = flags;
    barrier.Transition = {resource->native, mip, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    win::observe_legacy(nullptr, list->native, list->id, barrier, win::boundary::ScopeEnabled);
  };
  list->submission_proof.reset(1, true);
  for (unsigned i = 0; i < Proof::maximum_resources + 1; ++i) {
    const auto unrelated = make_resource(i & 1 ? 2 : 5, i & 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT);
    observe(unrelated, 0);
  }
  observe(target, 0);
  list->submission_proof.close(1, true);
  require(list->submission_proof.complete(1) && list->submission_proof.prefix_candidate(key, 1) &&
              list->submission_proof.prefix_candidate(0u, 1).key == key && !list->submission_proof.prefix_candidate(1u, 1),
          "Bloom collisions with nonprofile mip/format consumed bounded candidate slots or invalidated exact display proof");
  list->submission_proof.reset(2, true);
  for (UINT mip = 1; mip < 5; ++mip)
    observe(target, mip);
  observe(target, 0);
  list->submission_proof.close(2, true);
  require(list->submission_proof.candidate(key, 2) && list->submission_proof.prefix_candidate(key, 2),
          "Valid independent FBW lower-mip transitions poisoned exact base-mip exit proof");
  list->submission_proof.reset(3, true);
  observe(target, 4);
  list->submission_proof.close(3, true);
  require(
      list->submission_proof.complete(3) && !list->submission_proof.prefix_candidate(key, 3) && !list->submission_proof.candidate(key, 3),
      "Lower-mip-only activity became base-mip evidence");
  list->submission_proof.reset(4, true);
  observe(target, 0);
  observe(target, 5);  // Outside the admitted resource's real mip range.
  list->submission_proof.close(4, true);
  require(!list->submission_proof.complete(4), "Out-of-range mip was silently treated as harmless lower-mip metadata");
  list->submission_proof.reset(5, true);
  observe(target, 0);
  observe(target, 4, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
  list->submission_proof.close(5, true);
  require(!list->submission_proof.complete(5), "Lower-mip filtering erased split-barrier uncertainty");
  list->submission_proof.reset(6, true);
  observe(target, 0);
  D3D12_RESOURCE_BARRIER alias{};
  alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  win::observe_legacy(nullptr, list->native, list->id, alias, win::boundary::ScopeEnabled);
  list->submission_proof.close(6, true);
  require(!list->submission_proof.complete(6), "Exact profile filtering erased wildcard alias uncertainty");
  // Exercise 16,384-bit 2-hash display_filter and its helpers directly.
  {
    win::Registry filter_registry;
    static_assert(win::Registry::DisplayFilterWords == 256 && win::Registry::DisplayFilterBits == 16384);
    std::vector<ID3D12Resource*> displays;
    for (unsigned i = 0; i < 64; ++i) {
      auto* p = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x10000000 + i * 0x1000));
      displays.push_back(p);
      filter_registry.remember_display(p);
    }
    for (auto* p : displays)
      require(filter_registry.may_be_display(p), "2-hash display_filter dropped a remembered display pointer");
    unsigned false_positives = 0;
    for (unsigned i = 0; i < 4096; ++i) {
      auto* p = reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x20000000 + i * 0x1000));
      false_positives += filter_registry.may_be_display(p) ? 1u : 0u;
    }
    require(false_positives < 16, "2-hash 16,384-bit display_filter had unexpectedly high false-positive rate");
  }
  r.lists.erase(list->native);
  for (const auto& resource : resources)
    r.resources.erase(resource->native);
  for (std::size_t i = 0; i < old_filter.size(); ++i)
    r.display_filter[i] = old_filter[i];
  r.observation_epoch = old_epoch;
  r.live_backfill = old_backfill;
  r.ready = old_ready;
  win::known_lists = {};
  std::puts("PASS submission metadata filtering: exact profile admission, FBW lower mips, split/alias and bounds.");
}
unsigned work_forwards{};
template <unsigned Slot, class Signature, class Action>
struct WorkCall;
template <unsigned Slot, class C, class... Args, class Action>
struct WorkCall<Slot, void (STDMETHODCALLTYPE C::*)(Args...), Action> {
  using Hook = taxi_camera::standalone::StateHook<Slot, void (STDMETHODCALLTYPE C::*)(Args...), Action>;
  static void STDMETHODCALLTYPE forward(C*, Args...) { ++work_forwards; }
  static void run(ID3D12GraphicsCommandList* native) { Hook::invoke(forward, static_cast<C*>(native), Args{}...); }
};
void submission_gpu_classification_checks() {
  namespace win = taxi_camera::standalone;
  using Proof = win::PfdSubmissionProof;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_epoch = r.observation_epoch.load();
  const auto old_backfill = r.live_backfill.exchange(false);
  r.ready = true;
  r.observation_epoch = 2;  // Discovery must keep this proof even while camera capture is idle.
  auto list = std::make_shared<win::List>();
  list->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x992000);
  list->id = 992;
  list->ready = true;
  r.lists[list->native] = list;
  const Proof::Key key{0xa10000, 20000};
  const auto run = [&](UINT operation, bool disjoint, auto call, bool native_forward = true) {
    const auto generation = ++list->recording;
    list->submission_proof.reset(generation, true);
    list->queries.reset(true);
    const auto previous_forwards = work_forwards;
    call();
    require(work_forwards == previous_forwards + (native_forward ? 1 : 0) && !win::owned_depth,
            "GPU hook did not forward once or retained its reentry guard");
    list->submission_proof.observe_legacy(
        key, D3D12_RESOURCE_STATE_RENDER_TARGET,
        static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    list->submission_proof.close(generation, true);
    const Proof::Recording batch[]{{&list->submission_proof, generation}};
    require(Proof::batch_allows(batch, 1) && static_cast<bool>(list->submission_proof.prefix_candidate(key, generation)) == disjoint,
            "Actual idle GPU handler misclassified interference before a leading RT exit");
    require(!list->submission_proof.candidate(key, generation), "Actual GPU handler admitted a barrier-only tail copy");
    require(list->submission_proof.first_gpu_work() == operation &&
                list->submission_proof.prefix_blocker() == (disjoint ? UINT_MAX : operation),
            "Actual GPU handler lost the first-operation/blocker distinction");
  };
#define WORK_CASE(Slot, Interface, Method, Action, Disjoint) \
  run(Slot, Disjoint, [&] { WorkCall<Slot, decltype(&Interface::Method), win::Action>::run(list->native); })
  WORK_CASE(14, ID3D12GraphicsCommandList, Dispatch, ComputeGpuWork, true);
  WORK_CASE(15, ID3D12GraphicsCommandList, CopyBufferRegion, StateDisjointGpuWork, true);
  WORK_CASE(18, ID3D12GraphicsCommandList, CopyTiles, StateDisjointGpuWork, true);
  WORK_CASE(19, ID3D12GraphicsCommandList, ResolveSubresource, StateDisjointGpuWork, true);
  WORK_CASE(47, ID3D12GraphicsCommandList, ClearDepthStencilView, StateDisjointGpuWork, true);
  WORK_CASE(48, ID3D12GraphicsCommandList, ClearRenderTargetView, ClearRenderTarget, false);
  WORK_CASE(49, ID3D12GraphicsCommandList, ClearUnorderedAccessViewUint, ClearUnorderedAccess<49>, true);
  WORK_CASE(50, ID3D12GraphicsCommandList, ClearUnorderedAccessViewFloat, ClearUnorderedAccess<50>, true);
  WORK_CASE(54, ID3D12GraphicsCommandList, ResolveQueryData, StateDisjointGpuWork, true);
  WORK_CASE(60, ID3D12GraphicsCommandList1, AtomicCopyBufferUINT, GpuWork, false);
  WORK_CASE(61, ID3D12GraphicsCommandList1, AtomicCopyBufferUINT64, GpuWork, false);
  WORK_CASE(64, ID3D12GraphicsCommandList1, ResolveSubresourceRegion, StateDisjointGpuWork, true);
  WORK_CASE(66, ID3D12GraphicsCommandList2, WriteBufferImmediate, StateDisjointGpuWork, true);
  WORK_CASE(72, ID3D12GraphicsCommandList4, BuildRaytracingAccelerationStructure, StateDisjointGpuWork, true);
  WORK_CASE(73, ID3D12GraphicsCommandList4, EmitRaytracingAccelerationStructurePostbuildInfo, StateDisjointGpuWork, true);
  WORK_CASE(74, ID3D12GraphicsCommandList4, CopyRaytracingAccelerationStructure, StateDisjointGpuWork, true);
  WORK_CASE(76, ID3D12GraphicsCommandList4, DispatchRays, ComputeGpuWork, true);
  WORK_CASE(79, ID3D12GraphicsCommandList6, DispatchMesh, GpuWork, false);
#undef WORK_CASE
  using Begin = WorkCall<52, decltype(&ID3D12GraphicsCommandList::BeginQuery), win::QueryBegin>;
  using End = WorkCall<53, decltype(&ID3D12GraphicsCommandList::EndQuery), win::QueryEnd>;
  auto* heap = reinterpret_cast<ID3D12QueryHeap*>(0xb10000);  // Comparison only; never dereferenced.
  run(53, true, [&] {
    End::Hook::invoke(End::forward, list->native, heap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    require(list->queries.known_empty(), "Timestamp EndQuery changed independent query admission");
  });
  for (const auto type : {D3D12_QUERY_TYPE_OCCLUSION, D3D12_QUERY_TYPE_PIPELINE_STATISTICS}) {
    run(52, true, [&] {
      Begin::Hook::invoke(Begin::forward, list->native, heap, type, 0);
      require(list->queries.active_count() == 1, "Paired query scope was lost during submission proof classification");
    });
    run(53, true, [&] {
      list->queries.begin(reinterpret_cast<std::uint64_t>(heap), type, 0);
      End::Hook::invoke(End::forward, list->native, heap, type, 0);
      require(list->queries.known_empty(), "Completed paired query retained an active scope");
    });
  }
  run(16, true, [&] { win::copy_texture(nullptr, list->native, list->id, nullptr, 0, 0, 0, nullptr, nullptr, false); }, false);
  run(17, true, [&] { win::copy_resource(nullptr, list->native, list->id, nullptr, nullptr, false); }, false);
  run(12, false, [&] { win::after_draw(nullptr, list->native, list->id, false); }, false);
  r.lists.erase(list->native);
  r.live_backfill = old_backfill;
  r.observation_epoch = old_epoch;
  r.ready = old_ready;
  win::known_lists = {};
  std::puts("PASS idle submission GPU handlers: timestamp/paired queries, state-disjoint work, RT writers and exact forwarding.");
}
using ClearHook =
    taxi_camera::standalone::StateHook<11, decltype(&ID3D12GraphicsCommandList::ClearState), taxi_camera::standalone::ClearState>;
unsigned outer_clears{}, inner_clears{};
void STDMETHODCALLTYPE inner_clear(ID3D12GraphicsCommandList*, ID3D12PipelineState*) {
  ++inner_clears;
}
void STDMETHODCALLTYPE outer_clear(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline) {
  ++outer_clears;
  // Model a native runtime forwarding through the patched method again.
  ClearHook::invoke(inner_clear, list, pipeline);
}
void state_reentry_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x5000);
  auto item = std::make_shared<win::List>();
  item->native = native;
  item->id = 50;
  item->ready = true;
  item->pfd_dirty = true;
  item->pending_rt = {true, true};
  item->count = 2;
  r.lists[native] = item;
  r.ready = true;
  const auto before = r.clear_states.load();
  ClearHook::invoke(outer_clear, native, nullptr);
  require(outer_clears == 1 && inner_clears == 1, "Reentrant runtime chain forwards each implementation exactly once");
  require(r.clear_states == before + 1, "Reentrant ClearState is observed once, not once per runtime layer");
  require(!item->pfd_dirty && !item->pending_rt[0] && !item->pending_rt[1] && !item->count && item->recording == 1,
          "Outer ClearState clears pending bindings without starting another recording");
  require(!win::owned_depth, "Reentrant state-call guard is released");
  {
    const win::OwnedWork owned;
    ClearHook::invoke(outer_clear, native, nullptr);
    require(win::owned_depth == 1, "Caller-owned state-call guard is preserved");
  }
  r.ready = false;
  ClearHook::invoke(outer_clear, native, nullptr);
  require(outer_clears == 3 && inner_clears == 3 && r.clear_states == before + 1 && !win::owned_depth,
          "Owned or inactive forwarding cannot create observations or leak nesting depth");
  r.lists.erase(native);
  std::puts("PASS state-hook reentry: one observation, exact forwarding, pending bindings cleared, guards retained.");
}
using PipelineHook =
    taxi_camera::standalone::StateHook<25, decltype(&ID3D12GraphicsCommandList::SetPipelineState), taxi_camera::standalone::Pipeline>;
unsigned pipeline_forwards{}, reset_forwards{};
unsigned target_forwards{};
unsigned unsafe_forwards{};
using TargetsHook =
    taxi_camera::standalone::StateHook<46, decltype(&ID3D12GraphicsCommandList::OMSetRenderTargets), taxi_camera::standalone::Targets>;
void STDMETHODCALLTYPE
forward_targets(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*) {
  ++target_forwards;
}
using UnsupportedHook =
    taxi_camera::standalone::StateHook<27, decltype(&ID3D12GraphicsCommandList::ExecuteBundle), taxi_camera::standalone::Unsupported>;
using PredicationHook =
    taxi_camera::standalone::StateHook<55, decltype(&ID3D12GraphicsCommandList::SetPredication), taxi_camera::standalone::Predication>;
void STDMETHODCALLTYPE forward_bundle(ID3D12GraphicsCommandList*, ID3D12GraphicsCommandList*) {
  ++unsafe_forwards;
}
void STDMETHODCALLTYPE forward_predication(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP) {
  ++unsafe_forwards;
}
void STDMETHODCALLTYPE forward_pipeline(ID3D12GraphicsCommandList*, ID3D12PipelineState*) {
  ++pipeline_forwards;
}
enum class ResetResult { success, fail, cross_idle };
ResetResult reset_result{};
HRESULT STDMETHODCALLTYPE forward_reset(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*) {
  ++reset_forwards;
  if (reset_result == ResetResult::cross_idle) {
    taxi_camera::standalone::set_graphics_observation_demand(false);
    taxi_camera::standalone::set_graphics_observation_demand(true);
  }
  return reset_result == ResetResult::fail ? E_FAIL : S_OK;
}
void lookup_benchmark(ID3D12GraphicsCommandList* native) {
  namespace win = taxi_camera::standalone;
  constexpr unsigned iterations = 250000;
  win::set_graphics_diagnostics_enabled(false);
  std::array<std::array<double, 4>, 2> samples{};
  std::array<unsigned, 2> counts{};
  std::uint64_t checksum = 0;
  for (bool uncached : {true, false}) {
    win::bypass_known_list_cache = uncached;
    for (unsigned i = 0; i < 20000; ++i)
      checksum += win::find_list(native)->id;
  }
  // A is the actual registry path with cache reuse disabled only in this CPU
  // fixture. B is the unchanged production cache. ABBA repeats reduce drift;
  // no wall-time threshold is a correctness assertion or simulator FPS claim.
  for (const auto uncached : {true, false, false, true, true, false, false, true}) {
    win::bypass_known_list_cache = uncached;
    const auto before = win::registry_lookup_calls;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < iterations; ++i)
      checksum += win::find_list(native)->id;
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto locks = win::registry_lookup_calls - before;
    require(locks == (uncached ? iterations : 0), "Lookup benchmark must exercise all registry locks or all validated cache hits");
    samples[uncached][counts[uncached]++] = elapsed;
    std::printf("{\"lookupMode\":\"%s\",\"operations\":%u,\"registryLocks\":%llu,\"elapsedMs\":%.6f,\"diagnostics\":false}\n",
                uncached ? "locked" : "cached", iterations, locks, elapsed);
  }
  for (auto& sample : samples)
    std::sort(sample.begin(), sample.end());
  std::printf(
      "{\"lookupBenchmark\":\"isolated_ABBA_ABBA\",\"operationsPerBatch\":%u,\"lockedMedianMs\":%.6f,"
      "\"cachedMedianMs\":%.6f,\"checksum\":%llu}\n",
      iterations, (samples[1][1] + samples[1][2]) / 2, (samples[0][1] + samples[0][2]) / 2, checksum);
  win::bypass_known_list_cache = false;
  win::known_lists = {};
}
void known_list_and_idle_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x6000);
  auto item = std::make_shared<win::List>();
  item->native = native;
  item->id = 60;
  item->ready = true;
  item->observation_epoch = r.observation_epoch.load();
  r.lists[native] = item;
  r.ready = true;
  win::known_lists = {};
  lookup_benchmark(native);
  win::set_graphics_diagnostics_enabled(true);
  constexpr unsigned iterations = 100000;
  win::metadata_lookup_calls = win::registry_lookup_calls = 0;
  const auto active_start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < iterations; ++i)
    PipelineHook::invoke(forward_pipeline, native, nullptr);
  const auto active_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - active_start).count();
  // One lookup per operation (list_lookup_calls counts raw and shared ones);
  // only the first, uncached one takes the shared find_list path.
  require(pipeline_forwards == iterations && r.list_lookup_calls == iterations && win::metadata_lookup_calls == 1 &&
              win::registry_lookup_calls == 1,
          "Known production setters must forward each operation and acquire registry once per stable cached recording");
  require(r.list_cache_hits == iterations - 1 && r.list_registry_lookups == 1, "Opt-in cache diagnostics disagree with lock acquisitions");
  ++item->recording;
  require(win::find_list(native) == item && win::registry_lookup_calls == 2, "Reset must invalidate the cached recording generation");
  std::uint64_t thread_locks = 0;
  std::thread other([&] {
    win::find_list(native);
    win::find_list(native);
    thread_locks = win::registry_lookup_calls;
  });
  other.join();
  require(thread_locks == 1, "Known-list cache must be thread-local and independently populate");
  // A cache hit may inspect a generation while another observer sees a Reset.
  // No non-atomic recording fields are touched by this lookup-only worker.
  std::thread reset_observer([&] {
    for (unsigned i = 0; i < 10000; ++i)
      win::find_list(native);
  });
  for (unsigned i = 0; i < 10000; ++i)
    item->recording.fetch_add(1, std::memory_order_release);
  reset_observer.join();
  require(win::find_list(native) == item, "Atomic generation changes must retain the same live object identity");

  const auto old_epoch = item->observation_epoch.load();
  const auto invalidations = r.observation_invalidations.load();
  win::set_graphics_observation_demand(false);
  win::set_graphics_observation_demand(false);
  require(!win::recording_observed(*item) && r.observation_invalidations == invalidations + 1,
          "One idle transition must invalidate old recordings, and repeated idle publication must be a no-op");
  const auto idle_lookups = win::metadata_lookup_calls, idle_locks = win::registry_lookup_calls;
  const auto idle_start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < iterations; ++i)
    PipelineHook::invoke(forward_pipeline, native, nullptr);
  const auto idle_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - idle_start).count();
  require(pipeline_forwards == iterations * 2 && win::metadata_lookup_calls == idle_lookups && win::registry_lookup_calls == idle_locks &&
              r.idle_state_bypasses == iterations,
          "Settled idle production setters must forward exactly once without any list lookup or registry lock");
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x6100);
  target->id = 61;
  target->display_shape = true;
  constexpr D3D12_CPU_DESCRIPTOR_HANDLE handle{0x6120};
  win::replace_view(r, handle.ptr, {target, DXGI_FORMAT_R8G8B8A8_UNORM, 0, handle.ptr});
  TargetsHook::invoke(forward_targets, native, 1, &handle, FALSE, nullptr);
  require(target_forwards == 1 && item->count == 1 && item->targets[0].resource == target && !item->snapshot_rtvs,
          "Idle OM state must retain real target binding for discovery without creating descriptor snapshots");
  const auto old_sources = win::runtime::manager().statistics().source_draws;
  const auto old_draws = r.draws.load();
  win::after_draw(nullptr, native, item->id, true);
  require(
      target->draws == 1 && r.draws == old_draws && !item->pfd_dirty && win::runtime::manager().statistics().source_draws == old_sources,
      "Idle draw must retain autodetection activity without dirty PFD admission or unrelated source counters");
  // Shared scene targets are never PFD candidates, so their draws are not counted.
  auto scene = std::make_shared<win::Resource>();
  scene->native = reinterpret_cast<ID3D12Resource*>(0x6200);
  scene->id = 62;
  constexpr D3D12_CPU_DESCRIPTOR_HANDLE scene_handle{0x6220};
  win::replace_view(r, scene_handle.ptr, {scene, DXGI_FORMAT_R8G8B8A8_UNORM, 0, scene_handle.ptr});
  TargetsHook::invoke(forward_targets, native, 1, &scene_handle, FALSE, nullptr);
  win::after_draw(nullptr, native, item->id, true);
  require(scene->draws == 0 && target->draws == 1, "Draws to a non-display target must not count PFD activity");
  TargetsHook::invoke(forward_targets, native, 1, &handle, FALSE, nullptr);
  ClearHook::invoke(inner_clear, native, nullptr);
  win::after_draw(nullptr, native, item->id, true);
  require(item->count == 0 && target->draws == 1, "Idle ClearState must end target activity without retaining stale RTV bindings");
  {
    // While another thread holds the global registry lock, untracked handles,
    // idle tracked handles (even display_shape), and observed non-display
    // handles must all resolve via rtv_filter / rtv_index without contending.
    // An observed display_shape handle must still take the locked lookup and
    // report the expired wait.
    const auto contention = [&] { return r.contention[static_cast<unsigned>(win::ContentionSite::registry_recording)].load(); };
    constexpr D3D12_CPU_DESCRIPTOR_HANDLE untracked{0x7770};
    require(!r.may_track_rtv(untracked.ptr), "Fixture handle unexpectedly shares the tracked handle's filter bit");
    std::atomic<bool> held{false}, release{false};
    std::thread holder([&] {
      const std::lock_guard lock(r.mutex);
      held = true;
      while (!release)
        std::this_thread::yield();
    });
    while (!held)
      std::this_thread::yield();
    const auto before = contention();
    TargetsHook::invoke(forward_targets, native, 1, &untracked, FALSE, nullptr);
    const bool skipped = contention() == before && item->count == 1 && !item->targets[0].resource;
    TargetsHook::invoke(forward_targets, native, 1, &handle, FALSE, nullptr);
    const bool idle_tracked = contention() == before && item->count == 1 && item->targets[0].resource == target;
    ClearHook::invoke(inner_clear, native, nullptr);
    const auto saved_reg_epoch = r.observation_epoch.load(std::memory_order_acquire);
    const auto saved_item_epoch = item->observation_epoch.load(std::memory_order_acquire);
    const auto active_epoch = (saved_reg_epoch | 1u);
    r.observation_epoch.store(active_epoch, std::memory_order_release);
    item->observation_epoch.store(active_epoch, std::memory_order_release);
    TargetsHook::invoke(forward_targets, native, 1, &scene_handle, FALSE, nullptr);
    const bool observed_scene = contention() == before && item->count == 1 && item->targets[0].resource == scene;
    ClearHook::invoke(inner_clear, native, nullptr);
    TargetsHook::invoke(forward_targets, native, 1, &handle, FALSE, nullptr);
    const bool observed_display_locked = contention() == before + 1 && item->count == 0;
    item->observation_epoch.store(saved_item_epoch, std::memory_order_release);
    r.observation_epoch.store(saved_reg_epoch, std::memory_order_release);
    release = true;
    holder.join();
    require(skipped, "Idle binding of untracked RTV handles waited on the registry lock");
    require(idle_tracked, "Idle binding of a tracked RTV handle did not resolve lock-free via rtv_index");
    require(observed_scene, "Observed binding of a non-display RTV handle waited on the registry lock");
    require(observed_display_locked, "An observed display_shape RTV handle bypassed the registry lookup");
    TargetsHook::invoke(forward_targets, native, 1, &handle, FALSE, nullptr);
    require(item->count == 1 && item->targets[0].resource == target, "Tracked idle binding was lost after the filter check");
    ClearHook::invoke(inner_clear, native, nullptr);
  }
  win::replace_view(r, scene_handle.ptr, {});
  win::replace_view(r, handle.ptr, {});
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {target->native, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
  const auto before_metadata = win::metadata_lookup_calls;
  for (unsigned i = 0; i < 1000; ++i)
    win::observe_legacy(nullptr, native, item->id, barrier, win::boundary::ScopeEnabled);
  require(win::metadata_lookup_calls == before_metadata && r.idle_callback_bypasses >= 1000,
          "Idle source-only barrier callbacks must bypass all bridge PFD list lookups");
  const win::PfdCopyProof::Key target_key{0x6100, 61};
  const auto seed_proof = [&] {
    item->copy_proof.reset(true);
    item->copy_proof.observe_transition(target_key, win::PfdCopyProof::Mode::legacy_rt, "test_rt");
    item->copy_proof.after_draw(target_key);
  };
  seed_proof();
  UnsupportedHook::invoke(forward_bundle, native, nullptr);
  require(unsafe_forwards == 1 && item->copy_proof.mode(target_key) == win::PfdCopyProof::Mode::unknown,
          "Idle unsupported work must still reach conservative invalidation and forward once");
  seed_proof();
  PredicationHook::invoke(forward_predication, native, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  require(unsafe_forwards == 2 && item->copy_proof.mode(target_key) == win::PfdCopyProof::Mode::legacy_rt,
          "Idle null predication must preserve unconditional-work semantics");
  PredicationHook::invoke(forward_predication, native, target->native, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  require(unsafe_forwards == 3 && item->copy_proof.mode(target_key) == win::PfdCopyProof::Mode::unknown,
          "Idle actual predication must still invalidate recording safety and forward once");
  win::set_graphics_observation_demand(true);
  require(!win::recording_observed(*item) && item->observation_epoch == old_epoch,
          "Resume alone must not revive recording state omitted while idle");
  ClearHook::invoke(inner_clear, native, nullptr);
  require(!win::recording_observed(*item), "ClearState must not renew an idle recording's native Reset proof");
  item->pfd_dirty = true;
  item->pending_rt = {true, true};
  win::stage_pfd(*item, item->id);
  win::drain_pfds(*item, item->id, true);
  require(item->pfd_dirty, "Stale recording admission must return before consuming any pending shader state");
  win::list_reset.original = reinterpret_cast<void*>(&forward_reset);
  reset_result = ResetResult::success;
  require(win::reset(native, nullptr, nullptr) == S_OK && win::recording_observed(*item),
          "Observed successful native Reset must renew proof");
  reset_result = ResetResult::cross_idle;
  require(win::reset(native, nullptr, nullptr) == S_OK && !win::recording_observed(*item),
          "A native Reset spanning idle and resume must remain stale");
  reset_result = ResetResult::success;
  require(win::reset(native, nullptr, nullptr) == S_OK && win::recording_observed(*item), "Next wholly observed Reset must recover");
  {
    // With the registry lock held elsewhere: mirrored lists and resources are
    // found without it, a retired mirror entry is not trusted, and an observed
    // recording binds untracked handles without it unless a PFD draw is pending.
    const auto contention = [&] { return r.contention[static_cast<unsigned>(win::ContentionSite::registry_recording)].load(); };
    std::atomic<bool> held{false}, release{false};
    std::thread holder([&] {
      const std::lock_guard lock(r.mutex);
      held = true;
      while (!release)
        std::this_thread::yield();
    });
    while (!held)
      std::this_thread::yield();
    const auto before = contention();
    win::bypass_known_list_cache = true;
    const auto locks_before = win::registry_lookup_calls;
    const bool unmirrored_refused = !win::find_list(native) && win::lookup_contended;
    r.list_index.assign(native, item);
    const bool mirrored = win::find_list(native) == item && win::registry_lookup_calls == locks_before + 1;
    auto mirrored_resource = std::make_shared<win::Resource>();
    mirrored_resource->native = reinterpret_cast<ID3D12Resource*>(0x6300);
    mirrored_resource->id = 63;
    r.resource_index.assign(mirrored_resource->native, mirrored_resource);
    const bool resource_found = win::resource(mirrored_resource->native) == mirrored_resource;
    mirrored_resource->alive = false;
    const auto after_lookups = contention();
    const bool retired_refused = !win::resource(mirrored_resource->native);
    const bool retired_used_registry = contention() == after_lookups + 1;
    win::bypass_known_list_cache = false;
    constexpr D3D12_CPU_DESCRIPTOR_HANDLE untracked{0x7780};
    const auto observed_before = contention();
    TargetsHook::invoke(forward_targets, native, 1, &untracked, FALSE, nullptr);
    const bool observed_skipped = contention() == observed_before && item->count == 1 && !item->targets[0].resource;
    item->pending_rt = {true, false};
    TargetsHook::invoke(forward_targets, native, 1, &untracked, FALSE, nullptr);
    const bool pending_locked = contention() == observed_before + 1;
    item->pending_rt = {};
    release = true;
    holder.join();
    require(unmirrored_refused && contention() >= before + 1, "An unmirrored list lookup bypassed the registry");
    require(mirrored, "A mirrored list still needed the registry lock");
    require(resource_found, "A mirrored resource still needed the registry lock");
    require(retired_refused && retired_used_registry, "A retired mirror entry was trusted");
    require(observed_skipped, "An observed recording took the registry lock to bind untracked handles");
    require(pending_locked, "A pending PFD draw skipped the locked binding and its descriptor snapshots");
    r.resource_index.erase(mirrored_resource->native, mirrored_resource.get());
    r.list_index.erase(native, item.get());
  }
  reset_result = ResetResult::fail;
  require(win::reset(native, nullptr, nullptr) == E_FAIL && !item->ready, "Failed native Reset cannot admit a recording");
  require(reset_forwards == 4, "Native Reset must forward exactly once per request");
  win::list_reset.original = nullptr;

  auto replacement = std::make_shared<win::List>();
  replacement->native = native;
  replacement->id = 62;
  item->alive = false;
  r.lists[native] = replacement;
  require(win::find_list(native) == replacement, "Retirement/address reuse must reject cached metadata even while old object is retained");
  std::weak_ptr<win::List> dead = replacement;
  replacement->alive = false;
  r.lists.erase(native);
  replacement.reset();
  require(dead.expired() && !win::find_list(native), "Known-list cache must not retain list metadata after retirement and cleanup");
  item->alive = true;
  r.lists[native] = item;
  require(win::find_list(native) == item, "A previous lookup miss must not hide a newly registered incarnation");
  r.lists.erase(native);
  std::array<std::shared_ptr<win::List>, 9> many{};
  win::known_lists = {};
  for (unsigned i = 0; i < many.size(); ++i) {
    many[i] = std::make_shared<win::List>();
    many[i]->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x7000 + 0x100 * i);
    many[i]->id = 70 + i;
    r.lists[many[i]->native] = many[i];
    win::find_list(many[i]->native);
  }
  const auto before_eviction = win::registry_lookup_calls;
  require(win::find_list(many[0]->native) == many[0] && win::registry_lookup_calls == before_eviction + 1,
          "Bounded cache eviction must use a fresh registry lookup");
  for (const auto& list : many)
    r.lists.erase(list->native);
  win::known_lists = {};
  win::set_graphics_diagnostics_enabled(false);
  r.ready = false;
  std::printf(
      "{\"stateCallsPerMode\":%u,\"activeRegistryLocks\":1,\"idleRegistryLocks\":0,\"activeMs\":%.3f,\"idleMs\":%.3f,"
      "\"timingDiagnosticOnly\":true,\"nativeGpuCalls\":0}\n",
      iterations, active_ms, idle_ms);
}
void display_session_reset_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_verified = r.close_forward_verified;
  const auto old_epoch = r.observation_epoch.load();
  const auto old_floor = r.session_recording_floor.load();
  const auto old_key = r.key;
  const auto* old_profile = r.profile;
  auto item = std::make_shared<win::List>();
  item->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x790000);
  item->id = 790;
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x890000);
  target->id = 890;
  target->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->desc.DepthOrArraySize = 1;
  target->desc.MipLevels = 5;
  target->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  target->desc.SampleDesc.Count = 1;
  target->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  r.ready = r.close_forward_verified = true;
  r.key = 0;
  r.profile = &taxi_camera::profiles::A380;
  r.observation_epoch = 10;  // Already idle: a full reset must still invalidate the recording.
  item->observation_epoch = 10;
  item->submission_proof.reset(1, true);
  item->submission_proof.observe_legacy({reinterpret_cast<std::uint64_t>(target->native), target->id}, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_COMMON, 0);
  item->submission_proof.close(1, true);
  item->closed_recording = 1;
  r.lists[item->native] = item;
  target->display_shape = target->display_shape || win::display_shaped(target->desc);  // As admission decides it.
  r.resources[target->native] = target;
  r.routes.select_explicit({target->id, 0});
  r.active_mask = r.calibration_mask = 1;
  target->draws = 8;
  target->submission_activity = 9;
  win::refresh_selected(r);
  const auto generation = r.queue_patch_generation.load();
  win::reset_display_session();
  require(!r.routes.targets[0] && !r.active_mask && !r.calibration_mask && !r.selected_resources[0] && !target->draws &&
              !target->submission_activity && r.queue_patch_generation > generation,
          "Full session reset kept routes, activity or display demand from the previous flight");
  require(
      r.resources.at(target->native) == target && r.lists.at(item->native) == item && target->alive && item->submission_proof.complete(1),
      "Control-thread reset destroyed native lifetime metadata or mutated a replayable recording");
  ID3D12CommandList* batch[]{item->native};
  const auto outcome = static_cast<unsigned>(win::DisplaySubmissionOutcome::generation_changed);
  const auto rejected = r.queue_outcomes[outcome].load();
  taxi_camera::SceneCaptureManager::DisplaySubmissionPlan old_plan;
  win::plan_display_submission(nullptr, nullptr, 1, batch, old_plan);
  require(!old_plan.count && !target->submission_activity && r.queue_outcomes[outcome] == rejected + 1,
          "Old closed display proof survived full reset and credited new-flight activity");
  // Model the proof published by a wholly observed new native Reset/Close.
  item->observation_epoch = r.observation_epoch.load();
  taxi_camera::SceneCaptureManager::DisplaySubmissionPlan fresh_plan;
  win::plan_display_submission(nullptr, nullptr, 1, batch, fresh_plan);
  require(target->submission_activity == 1 && r.queue_outcomes[outcome] == rejected + 1,
          "Fresh-session recording could not rediscover a retained live display");
  win::reset_display_session();
  require(!target->submission_activity && item->observation_epoch < r.session_recording_floor,
          "Repeated reset while idle failed to invalidate the next recording");
  r.lists.erase(item->native);
  r.resources.erase(target->native);
  r.observation_epoch = old_epoch;
  r.session_recording_floor = old_floor;
  r.key = old_key;
  r.profile = old_profile;
  r.ready = old_ready;
  r.close_forward_verified = old_verified;
}
// The planner runs on the application's submit thread while other recording
// threads take the registry for short hook calls. An Execute planned without
// it carries no camera copy, so it waits within the submit budget: a holder
// that lets go in time is waited for, one that does not is given up on.
void submission_registry_wait_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_verified = r.close_forward_verified;
  const auto old_key = r.key;
  const auto* old_profile = r.profile;
  auto item = std::make_shared<win::List>();
  item->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x7a0000);
  item->id = 795;
  item->observation_epoch = r.observation_epoch.load();
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x8a0000);
  target->id = 895;
  target->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->desc.DepthOrArraySize = 1;
  target->desc.MipLevels = 5;
  target->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  target->desc.SampleDesc.Count = 1;
  target->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  item->submission_proof.reset(1, true);
  item->submission_proof.observe_legacy({reinterpret_cast<std::uint64_t>(target->native), target->id}, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_COMMON, 0);
  item->submission_proof.close(1, true);
  item->closed_recording = 1;
  r.lists[item->native] = item;
  target->display_shape = target->display_shape || win::display_shaped(target->desc);  // As admission decides it.
  r.resources[target->native] = target;
  r.profile = &taxi_camera::profiles::A380;
  r.ready = r.close_forward_verified = true;
  r.key = 0;  // No runtime device/patch exists. Tokens above must never reach COM.
  ID3D12CommandList* batch[]{item->native};
  const auto busy = static_cast<unsigned>(win::DisplaySubmissionOutcome::registry_busy);
  const auto plan_while_held = [&](std::uint64_t hold_us) {
    std::atomic<bool> held{false};
    std::thread owner([&] {
      const std::lock_guard guard(r.mutex);
      held.store(true, std::memory_order_release);
      const auto until = taxi_camera::bounded_lock_now_us() + hold_us;
      while (taxi_camera::bounded_lock_now_us() < until)
        SwitchToThread();
    });
    while (!held.load(std::memory_order_acquire))
      SwitchToThread();
    const auto started = taxi_camera::bounded_lock_now_us();
    taxi_camera::SceneCaptureManager::DisplaySubmissionPlan plan;
    win::plan_display_submission(nullptr, nullptr, 1, batch, plan);
    const auto waited = taxi_camera::bounded_lock_now_us() - started;
    owner.join();
    return waited;
  };
  // A short hold, as a recording thread's hook call: the planner reads the
  // batch (crediting the display's activity) instead of reporting busy.
  auto busy_before = r.queue_outcomes[busy].load();
  auto activity_before = target->submission_activity.load();
  plan_while_held(taxi_camera::wait_budget::submit_us / 10);
  require(r.queue_outcomes[busy] == busy_before && target->submission_activity == activity_before + 1,
          "A registry hold shorter than the submit budget left the Execute unplanned");
  // A hold past the budget: the submit thread gives up in bounded time.
  busy_before = r.queue_outcomes[busy].load();
  activity_before = target->submission_activity.load();
  const auto waited = plan_while_held(taxi_camera::wait_budget::submit_us * 50);
  require(r.queue_outcomes[busy] == busy_before + 1 && target->submission_activity == activity_before,
          "A registry hold past the submit budget was not reported busy");
  require(waited >= taxi_camera::wait_budget::submit_us / 2 && waited < taxi_camera::wait_budget::submit_us * 40,
          "The planner's registry wait did not respect the submit budget");
  r.lists.erase(item->native);
  r.resources.erase(target->native);
  r.key = old_key;
  r.profile = old_profile;
  r.close_forward_verified = old_verified;
  r.ready = old_ready;
}
// A shadow saved on one queue while the instrument writes the display on
// another is taken again there once every copy on the old queue completed. A
// copy dropped there never completes: the side must not keep missing every
// write for the rest of the camera period, so it goes to direct stamps once
// the misses have gone on past the confirm window, and not before. Misses
// that stopped that long ago are forgotten. The worker's tick can predate a
// miss the submit thread just recorded.
void shadow_retake_fallback_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto* old_profile = r.profile;
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x8b0000);
  target->id = 896;
  target->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->desc.DepthOrArraySize = 1;
  target->desc.MipLevels = 5;
  target->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  target->desc.SampleDesc.Count = 1;
  target->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  target->display_shape = win::display_shaped(target->desc);
  r.resources[target->native] = target;
  r.profile = &taxi_camera::profiles::A380;
  r.ready = true;
  r.routes.select_explicit({target->id, 0});
  r.active_mask = 1;
  r.calibration_mask = 0;
  win::refresh_selected(r);
  auto* const old_queue = reinterpret_cast<ID3D12CommandQueue*>(0x8c0000);
  auto* const writer = reinterpret_cast<ID3D12CommandQueue*>(0x8d0000);
  const auto completed = r.shadow_completed[0].load();
  const auto prepare = [&](std::uint64_t retake_ms, std::uint64_t seen_ms) {
    auto& shadow = r.shadows[0];
    shadow = {};
    shadow.mode = win::Registry::ShadowMode::queue;
    shadow.target = target;
    shadow.area = win::shadow_area(r, 0, *target);
    shadow.queue = old_queue;
    shadow.retake_queue = writer;
    shadow.retake_ms = retake_ms;
    shadow.retake_seen_ms = seen_ms;
    shadow.saved = shadow.confirmed = true;
    shadow.first_save_serial = shadow.serial = completed + 2;  // A copy on the old queue is still outstanding.
    shadow.handled_drop = r.shadow_dropped[0].load();
  };
  const auto fallbacks = r.shadow_fallbacks.load();
  std::uint64_t now = std::max<std::uint64_t>(GetTickCount64(), 100000);
  const auto& shadow = r.shadows[0];
  prepare(now - 100, now);
  require(
      win::update_shadow(r, 0, now) == win::Registry::ShadowMode::queue && r.shadow_fallbacks == fallbacks && shadow.retake_queue == writer,
      "A retake still inside the confirm window gave up on the shadow");
  prepare(now + 50, now + 50);
  require(
      win::update_shadow(r, 0, now) == win::Registry::ShadowMode::queue && r.shadow_fallbacks == fallbacks && shadow.retake_queue == writer,
      "A miss recorded after the worker's tick wrapped around and dropped the shadow");
  prepare(now - 3 * win::kShadowConfirmMs, now - win::kShadowConfirmMs - 1);
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::queue && r.shadow_fallbacks == fallbacks && shadow.saved &&
              shadow.queue == old_queue && !shadow.retake_queue,
          "Misses that stopped past the confirm window were not forgotten");
  prepare(now - win::kShadowConfirmMs - 1, now - 10);
  const auto mode = win::update_shadow(r, 0, now);
  require(mode == win::Registry::ShadowMode::direct && shadow.fallback && r.shadow_fallbacks == fallbacks + 1 && !shadow.saved &&
              !shadow.queue && !shadow.retake_queue,
          "Misses going on past the confirm window kept the side on queue copies");
  const auto old_verified = r.close_forward_verified;
  const auto old_key = r.key;
  const auto old_window_count = r.failure_window_count.load();
  const auto old_window_ms = r.failure_window_ms.load();
  const auto old_failures = r.failures.load();
  const auto old_error = r.error.load();
  const auto old_halted = r.admission_halted.load();
  const auto old_armed = r.armed.load();
  const auto old_backfill = r.live_backfill.load();
  const auto old_full_window = r.backfill_full_window;
  auto* const mock_shadow_buffer = reinterpret_cast<ID3D12Resource*>(0x8e0000);
  r.close_forward_verified = true;
  r.shadows[0].buffer = mock_shadow_buffer;
  r.shadows[0].footprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  r.shadows[0].footprint.Footprint.Width = 768;
  r.shadows[0].footprint.Footprint.Height = 763;
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::direct,
          "Retake fallback did not stay in direct mode with queue_ready() true");
  // Confirm-timeout fallback sets shadow.fallback and keeps direct mode when queue_ready() is true.
  r.shadows[0] = {};
  r.shadows[0].mode = win::Registry::ShadowMode::queue;
  r.shadows[0].target = target;
  r.shadows[0].area = win::shadow_area(r, 0, *target);
  r.shadows[0].buffer = mock_shadow_buffer;
  r.shadows[0].footprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  r.shadows[0].footprint.Footprint.Width = 768;
  r.shadows[0].footprint.Footprint.Height = 763;
  r.shadows[0].saved = true;
  r.shadows[0].confirmed = false;
  r.shadows[0].first_save_serial = completed + 1;
  r.shadows[0].planned_ms = now - win::kShadowConfirmMs - 1;
  r.shadows[0].handled_drop = r.shadow_dropped[0].load();
  require(
      win::update_shadow(r, 0, now) == win::Registry::ShadowMode::direct && r.shadows[0].fallback && r.shadow_fallbacks == fallbacks + 2,
      "Confirm timeout did not fall back with shadow.fallback set");
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::direct,
          "Confirm-timeout fallback did not stay in direct mode with queue_ready() true");
  // Cover-timeout fallback in service_display_shadows sets shadow.fallback and stays in direct mode.
  {
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter* adapter = nullptr;
    ID3D12Device* warp_device = nullptr;
    require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) &&
                SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&warp_device))),
            "Create WARP device for cover-timeout shadow check");
    constexpr std::uint64_t cover_key = 9401;
    require(win::runtime::init_device(cover_key, warp_device) &&
                win::runtime::set_patch_profile(cover_key, taxi_camera::profiles::A380.id) && win::runtime::prepare(cover_key),
            "Prepare runtime for cover-timeout shadow check");
    win::runtime::QueuePatchConfig config{1, taxi_camera::profiles::A380.id, 1, 0, {DXGI_FORMAT_R8G8B8A8_UNORM}, {}, 1, 0};
    require(win::runtime::configure_queue_patches(cover_key, config), "Configure queue patches for cover-timeout check");
    win::runtime::service();
    win::runtime::QueuePatchSnapshot snapshot;
    require(win::runtime::try_snapshot_queue_patches(cover_key, 1, snapshot) && (snapshot.ready_mask & 1u) != 0,
            "Publish ready waiting patch for cover-timeout check");
    r.key = cover_key;
    r.device = nullptr;
    r.queue_patch_generation.store(1);
    target->content_serial.store(1);
    target->covered_serial.store(0);
    r.shadows[0] = {};
    r.shadows[0].mode = win::Registry::ShadowMode::queue;
    r.shadows[0].target = target;
    r.shadows[0].area = win::shadow_area(r, 0, *target);
    r.shadows[0].buffer = mock_shadow_buffer;
    r.shadows[0].footprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    r.shadows[0].footprint.Footprint.Width = 768;
    r.shadows[0].footprint.Footprint.Height = 763;
    r.shadows[0].saved = r.shadows[0].confirmed = true;
    r.shadows[0].first_save_serial = r.shadows[0].serial = completed;
    r.shadows[0].handled_drop = r.shadow_dropped[0].load();
    win::service_display_shadows(r, config);
    require(r.shadows[0].mode == win::Registry::ShadowMode::queue && r.shadows[0].uncovered_ms != 0,
            "Uncovered shadow did not record uncovered_ms");
    r.shadows[0].uncovered_ms = GetTickCount64() - win::kShadowCoverMs - 10;
    win::service_display_shadows(r, config);
    require(r.shadows[0].mode == win::Registry::ShadowMode::direct && r.shadows[0].fallback && r.shadow_fallbacks == fallbacks + 3,
            "Cover timeout did not fall back with shadow.fallback set");
    require(win::update_shadow(r, 0, GetTickCount64()) == win::Registry::ShadowMode::direct,
            "Cover-timeout fallback did not stay in direct mode with queue_ready() true");
    target->content_serial.store(0);
    r.shadows[0].buffer = nullptr;
    r.shadows[0] = {};
    r.key = old_key;
    win::runtime::destroy_device(cover_key);
    warp_device->Release();
    adapter->Release();
    factory->Release();
  }
  // Resizing or moving the display area while active restores the confirmed
  // old region first before switching to the new area.
  taxi_camera::profiles::DiscoveredLayout layout{};
  std::strcpy(layout.key, "SimObjects/Airplanes/Test737");
  layout.sides = 2;
  std::strcpy(layout.textures[0], "@DU_Upper");
  std::strcpy(layout.textures[1], "@DU_Upper");
  layout.shapes[0] = {2048, 2048, 5};
  layout.shapes[1] = {2048, 2048, 5};
  taxi_camera::profiles::DiscoveredProfile discovered{};
  discovered.layout = layout;
  taxi_camera::profiles::build_discovered(discovered);
  taxi_camera::profiles::DisplayOverride override_areas{};
  override_areas.areas[0] = {1067, 0, 2048, 973};
  taxi_camera::profiles::AircraftProfile active_profile = discovered.profile;
  taxi_camera::profiles::apply_choices(active_profile, discovered.profile, override_areas);
  r.profile = &active_profile;
  target->desc.Width = 2048;
  target->desc.Height = 2048;
  r.shadows[0] = {};
  r.shadows[0].mode = win::Registry::ShadowMode::queue;
  r.shadows[0].target = target;
  r.shadows[0].area = win::shadow_area(r, 0, *target);
  r.shadows[0].saved = r.shadows[0].confirmed = true;
  r.shadows[0].first_save_serial = r.shadows[0].serial = r.shadow_completed[0].load() + 1;
  r.shadow_completed[0].store(r.shadows[0].serial);
  active_profile.areas[0] = {1083, 35, 2018, 970};
  active_profile.display_regions[0] = active_profile.areas[0];
  const auto resized = win::shadow_area(r, 0, *target);
  const D3D12_RECT old_area{1067, 0, 2048, 973};
  now = GetTickCount64();
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::restoring && r.shadows[0].area.left == old_area.left &&
              r.shadows[0].area.top == old_area.top && r.shadows[0].area.right == old_area.right &&
              r.shadows[0].area.bottom == old_area.bottom,
          "Resizing area while active forgot confirmed shadow instead of restoring the old region");
  win::List dummy_list{};
  require(win::shadow_holds_stamp(r, dummy_list, 0), "Direct stamp was not held while restoring earlier display area");
  r.shadows[0].restore_serial = ++r.shadows[0].serial;
  r.shadow_completed[0].store(r.shadows[0].restore_serial);
  const auto after_restore = win::update_shadow(r, 0, now);
  require(after_restore != win::Registry::ShadowMode::restoring && r.shadows[0].area.left == resized.left &&
              r.shadows[0].area.top == resized.top && r.shadows[0].area.right == resized.right &&
              r.shadows[0].area.bottom == resized.bottom,
          "Completed area restore did not transition to the resized area");
  // Same-profile display-choice updates keep confirmed shadows restoring so
  // the earlier display area clears before the new region activates; changing
  // profile forgets them.
  r.key = 0;
  r.close_forward_verified = true;
  r.failure_window_count = 0;
  r.shadows[0].buffer = mock_shadow_buffer;
  r.shadows[0].footprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  r.shadows[0].footprint.Footprint.Width = 935;
  r.shadows[0].footprint.Footprint.Height = 935;
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::queue,
          "Direct shadow did not upgrade to queue copies once its buffer fitted");
  r.shadows[0].mode = win::Registry::ShadowMode::direct;
  r.shadows[0].fallback = true;
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::direct,
          "A fallen-back shadow skipped its fallback guard and re-entered queue mode");
  r.shadows[0].fallback = false;
  r.shadows[0].mode = win::Registry::ShadowMode::queue;
  r.shadows[0].saved = r.shadows[0].confirmed = true;
  r.shadows[0].target = target;
  r.shadows[0].area = resized;
  require(taxi_camera::profiles::publish_discovered(layout) != nullptr, "Publish discovered layout for profile reload check");
  r.profile = taxi_camera::profiles::find(taxi_camera::profiles::DiscoveredProfileId);
  win::set_aircraft_profile(taxi_camera::profiles::DiscoveredProfileId);
  require(r.shadows[0].mode == win::Registry::ShadowMode::restoring && r.shadows[0].target == target &&
              win::same_rect(r.shadows[0].area, resized),
          "Same-profile display choice reload forgot confirmed shadow instead of restoring it");
  // An area-only change on the same texture also unblocks after the confirm
  // timeout if no restore completes while the side stays active.
  r.shadows[0].mode = win::Registry::ShadowMode::queue;
  r.shadows[0].saved = r.shadows[0].confirmed = true;
  r.shadows[0].first_save_serial = r.shadows[0].serial = r.shadow_completed[0].load() + 1;
  r.shadow_completed[0].store(r.shadows[0].serial);
  r.shadows[0].target = target;
  r.shadows[0].area = resized;
  r.active_mask = 1;
  r.routes.select_explicit({target->id, 0});
  win::refresh_selected(r);
  r.profile = &active_profile;
  active_profile.areas[0] = {35, 35, 970, 970};
  active_profile.display_regions[0] = active_profile.areas[0];
  require(win::update_shadow(r, 0, now) == win::Registry::ShadowMode::restoring && win::same_rect(r.shadows[0].area, resized),
          "Area-only change on same texture did not enter restoring on old region");
  require(win::update_shadow(r, 0, now + win::kShadowConfirmMs) == win::Registry::ShadowMode::restoring,
          "Area-only restore unblocked before the confirm timeout");
  require(win::update_shadow(r, 0, now + win::kShadowConfirmMs + 1) != win::Registry::ShadowMode::restoring &&
              r.shadows[0].target == target && win::same_rect(r.shadows[0].area, D3D12_RECT{35, 35, 970, 970}),
          "Stuck area-only restore on the same texture did not unblock after the confirm timeout");
  // assign_targets accepts duplicate texture IDs on fitted layouts only when
  // both sides have non-empty, disjoint areas, and refuses duplicates on
  // non-fitted layouts.
  active_profile.areas[0] = {};
  active_profile.areas[1] = {};
  require(!win::assign_targets(target->id, target->id), "assign_targets accepted duplicate fitted texture while areas were empty");
  active_profile.areas[0] = {35, 35, 970, 970};
  active_profile.areas[1] = {500, 500, 1500, 1500};
  require(!win::assign_targets(target->id, target->id), "assign_targets accepted duplicate fitted texture with overlapping areas");
  active_profile.areas[1] = {1083, 35, 2018, 970};
  require(win::assign_targets(target->id, target->id) &&
              r.routes.targets == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{target->id, target->id, 0},
          "assign_targets rejected duplicate fitted texture with disjoint areas");
  // An active side switching to another texture does not stay blocked forever
  // if the old texture stops submitting.
  auto target2 = std::make_shared<win::Resource>();
  target2->native = reinterpret_cast<ID3D12Resource*>(0x8b1000);
  target2->id = 897;
  target2->desc = target->desc;
  target2->display_shape = win::display_shaped(target2->desc);
  r.resources[target2->native] = target2;
  r.active_mask = 1;
  r.routes.select_explicit({target2->id, 0}, true);
  win::refresh_selected(r);
  active_profile.areas[0] = {35, 35, 970, 970};
  active_profile.display_regions[0] = active_profile.areas[0];
  r.profile = &active_profile;
  r.shadows[0].started_ms = now;
  require(win::update_shadow(r, 0, now + win::kShadowConfirmMs + 1) != win::Registry::ShadowMode::restoring &&
              r.shadows[0].target == target2 && win::same_rect(r.shadows[0].area, D3D12_RECT{35, 35, 970, 970}),
          "Stuck restore did not unblock after the confirm timeout while active on a new target");
  r.resources.erase(target2->native);
  win::set_aircraft_profile(taxi_camera::profiles::A380.id);
  require(r.shadows[0].mode == win::Registry::ShadowMode::off && !r.shadows[0].target,
          "Switching aircraft profile did not forget previous display shadow");
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->display_shape = win::display_shaped(target->desc);
  require(!win::assign_targets(target->id, target->id), "assign_targets accepted duplicate texture on non-fitted profile");
  require(2048ull * 2048ull * 4ull <= win::kShadowMaxBytes, "2048x2048 combined display atlas must fit within shadow bounds");
  r.shadows[0].buffer = nullptr;
  r.shadows[0] = {};
  r.routes.reset();
  r.active_mask = 0;
  win::refresh_selected(r);
  r.resources.erase(target->native);
  r.close_forward_verified = old_verified;
  r.key = old_key;
  r.failure_window_count = old_window_count;
  r.failure_window_ms = old_window_ms;
  r.failures = old_failures;
  r.error = old_error;
  r.admission_halted = old_halted;
  win::set_graphics_armed(old_armed);
  r.live_backfill = old_backfill;
  r.backfill_full_window = old_full_window;
  r.profile = old_profile;
  r.ready = old_ready;
}
void inventory_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  std::array<std::shared_ptr<win::Resource>, 40> resources{};
  for (unsigned i = 0; i < resources.size(); ++i) {
    auto item = std::make_shared<win::Resource>();
    item->native = reinterpret_cast<ID3D12Resource*>(0x10000 + i * 0x100);
    item->id = 100 + i;
    item->draws = (i * 17) % resources.size();
    item->desc.Width = r.profile->width;
    item->desc.Height = r.profile->height;
    item->desc.MipLevels = static_cast<UINT16>(r.profile->mips ? r.profile->mips : 1);
    item->desc.Format = static_cast<DXGI_FORMAT>(r.profile->formats[0]);
    item->display_shape = item->display_shape || win::display_shaped(item->desc);  // As admission decides it.
    r.resources[item->native] = item;
    resources[i] = std::move(item);
  }
  const auto complete = win::pfd_inventory();
  require(complete.size() == resources.size(), "UI inventory must retain the full resource set beyond the IPC display limit");
  require(std::is_sorted(complete.begin(), complete.end(), [](const auto& a, const auto& b) { return a.draws > b.draws; }),
          "Inventory must preserve descending draw ranking after sorting outside the lock");
  for (const auto& item : resources)
    r.resources.erase(item->native);
}
void unbound_clear_suffix_checks() {
  namespace win = taxi_camera::standalone;
  using Proof = win::PfdSubmissionProof;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_mask = r.selected_mask.load();
  const auto old_native = r.selected_native[0].load();
  r.ready = true;
  auto list = std::make_shared<win::List>();
  list->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x993000);
  list->id = 993;
  list->ready = true;
  r.lists[list->native] = list;
  auto resource = std::make_shared<win::Resource>();
  resource->native = reinterpret_cast<ID3D12Resource*>(0xa20000);
  resource->id = 21000;
  const SIZE_T handle = 0x441000;
  win::View view;
  view.resource = resource;
  view.rtv = handle;
  win::replace_view(r, handle, view);
  r.selected_native[0].store(resource->native);
  r.selected_mask.store(1);
  const Proof::Key key{reinterpret_cast<std::uint64_t>(resource->native), resource->id};
  const auto clear_generation = ++list->recording;
  list->submission_proof.reset(clear_generation, true);
  list->count = 0;
  using Hook = win::StateHook<48, decltype(&ID3D12GraphicsCommandList::ClearRenderTargetView), win::ClearRenderTarget>;
  Hook::invoke([](ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*) {}, list->native,
               D3D12_CPU_DESCRIPTOR_HANDLE{handle}, nullptr, 0u, nullptr);
  list->submission_proof.close(clear_generation, true);
  require(list->submission_proof.suffix_candidate(key, clear_generation).state_after == D3D12_RESOURCE_STATE_RENDER_TARGET,
          "Unbound ClearRenderTargetView of a selected display did not become a suffix");
  const auto pass_generation = ++list->recording;
  list->submission_proof.reset(pass_generation, true);
  D3D12_RENDER_PASS_RENDER_TARGET_DESC target{};
  target.cpuDescriptor = {handle};
  target.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
  target.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
  win::pass_targets(nullptr, list->native, list->id, 1, &target, nullptr);
  list->submission_proof.close(pass_generation, true);
  require(list->submission_proof.suffix_candidate(key, pass_generation).state_after == D3D12_RESOURCE_STATE_RENDER_TARGET,
          "Render-pass clear of a selected display did not become a suffix");
  const auto preserve_generation = ++list->recording;
  list->submission_proof.reset(preserve_generation, true);
  target.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
  win::pass_targets(nullptr, list->native, list->id, 1, &target, nullptr);
  list->submission_proof.close(preserve_generation, true);
  require(!list->submission_proof.suffix_candidate(key, preserve_generation),
          "A preserving render pass invented a suffix for the selected display");
  win::replace_view(r, handle, {});
  r.lists.erase(list->native);
  r.selected_mask.store(old_mask);
  r.selected_native[0].store(old_native);
  r.ready = old_ready;
}
// Part 10: a Close that cannot record its display settlement within budget
// defers the rows instead of refusing every carried cover; the next lock holder
// replays them in Close order. Only ring overflow marks settlements stale, and
// the stale reset no longer advances covered_serial.
void deferred_settlement_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto* old_profile = r.profile;
  auto item = std::make_shared<win::List>();
  item->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x7a0000);
  item->id = 7100;
  auto target = std::make_shared<win::Resource>();
  target->native = reinterpret_cast<ID3D12Resource*>(0x8a0000);
  target->id = 8100;
  target->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  target->desc.Width = 768;
  target->desc.Height = 1024;
  target->desc.DepthOrArraySize = 1;
  target->desc.MipLevels = 5;
  target->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  target->desc.SampleDesc.Count = 1;
  target->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  r.profile = &taxi_camera::profiles::A380;
  r.ready = true;
  r.lists[item->native] = item;
  target->display_shape = target->display_shape || win::display_shaped(target->desc);  // As admission decides it.
  r.resources[target->native] = target;
  const win::PfdSubmissionProof::Key key{reinterpret_cast<std::uint64_t>(target->native), target->id};
  // A carried RT write: restorable settlement in RENDER_TARGET that wrote the display.
  const auto write = [&] {
    const auto generation = ++item->recording;
    item->submission_proof.reset(generation, true);
    item->submission_proof.note_render_target_write(key, 12);
    item->submission_proof.close(generation, true);
  };
  const auto hold_registry = [&](auto&& body) {
    std::atomic<bool> release{false}, held{false};
    std::thread owner([&] {
      const std::lock_guard guard(r.mutex);
      held.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire))
        SwitchToThread();
    });
    while (!held.load(std::memory_order_acquire))
      SwitchToThread();
    body();
    release.store(true, std::memory_order_release);
    owner.join();
  };
  require(!r.settlement_stale.load(), "Fixture starts with fresh settlements");
  const auto skips_before = r.settlement_skips.load(), replays_before = r.settlement_replays.load();
  const auto stale_before = r.settlement_stale_events.load();
  const auto serial_before = target->content_serial.load();
  write();
  hold_registry([&] { win::remember_display_settlement(*item); });
  require(r.settlement_skips == skips_before + 1 && !r.settlement_stale.load() && !r.deferred_settlements.empty(),
          "A skipped settlement did not defer its rows without marking every display stale");
  require(target->settled_state.load() == win::Resource::kSettledStateUnknown && target->content_serial.load() == serial_before,
          "A skipped settlement wrote state without the registry lock");
  // The next Close that takes the lock replays the skipped rows before its own.
  write();
  win::remember_display_settlement(*item);
  require(r.settlement_replays == replays_before + 1 && r.deferred_settlements.empty(),
          "The next lock holder did not replay the deferred settlement");
  require(target->settled_state.load() == static_cast<UINT>(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
              target->content_serial.load() == serial_before + 2,
          "Replayed and current settlements did not both record the RT state and the writes");
  require(r.settlement_stale_events == stale_before && !r.settlement_stale.load(), "In-budget replay marked settlements stale");
  // Overflow: more skipped rows than the ring holds. The lost rows mark the
  // settlements stale; the worker forgets the states but keeps covered_serial
  // behind content_serial so the next Close re-arms the cover.
  const auto covered_before = target->covered_serial.load();
  hold_registry([&] {
    for (unsigned i = 0; i < 70; ++i) {
      write();
      win::remember_display_settlement(*item);
    }
  });
  {
    const std::lock_guard guard(r.mutex);
    win::drain_deferred_lifecycle(r);
  }
  require(r.settlement_stale_events == stale_before + 1 && !r.settlement_stale.load(),
          "Ring overflow did not mark settlements stale once and clear it on the worker pass");
  require(target->settled_state.load() == win::Resource::kSettledStateUnknown, "The stale reset kept a possibly lost settled state");
  require(target->covered_serial.load() == covered_before && target->content_serial.load() > target->covered_serial.load(),
          "The stale reset advanced covered_serial and suppressed the carried cover until a new write");
  require(win::graphics_status().settlement_skips == r.settlement_skips.load() &&
              win::graphics_status().settlement_stale_events == r.settlement_stale_events.load(),
          "Settlement counters are not published in the graphics status");
  r.lists.erase(item->native);
  r.resources.erase(target->native);
  r.profile = old_profile;
  r.ready = old_ready;
}
}  // namespace
// Regression for the 0.9.34 rollup: a find_list whose registry lookup expired
// must not let ensure_list admit a duplicate of a live list, and a sustained
// failure rate must halt admission instead of retrying on every command.
void contended_admission_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x8000);
  auto item = std::make_shared<win::List>();
  item->native = native;
  item->id = 80;
  item->ready = true;
  item->observation_epoch = r.observation_epoch.load();
  r.lists[native] = item;
  r.ready = true;
  win::set_graphics_observation_demand(true);
  win::known_lists = {};
  const auto lists_before = r.lists.size();
  const auto failures_before = r.failures.load();
  const auto contended_before = r.contention[static_cast<unsigned>(win::ContentionSite::registry_recording)].load();
  const auto invalidations_before = r.contended_invalidations.load();
  std::atomic<bool> release{false}, held{false};
  std::thread owner([&] {
    const std::lock_guard guard(r.mutex);
    held.store(true, std::memory_order_release);
    while (!release.load(std::memory_order_acquire))
      SwitchToThread();
  });
  while (!held.load(std::memory_order_acquire))
    SwitchToThread();
  require(!win::find_list(native) && win::lookup_contended, "Contended lookup did not report contention");
  require(r.contention[static_cast<unsigned>(win::ContentionSite::registry_recording)] == contended_before + 1,
          "Contended lookup was not counted");
  // ensure_list must return empty without touching the registry or creating anything.
  const auto admitted = win::ensure_list(native);
  require(!admitted, "ensure_list admitted a list on a contended lookup");
  // The production hook path: forwards once, no admission, no failure.
  PipelineHook::invoke(forward_pipeline, native, nullptr);
  release.store(true, std::memory_order_release);
  owner.join();
  require(r.lists.size() == lists_before && r.lists[native] == item && item->alive,
          "Contended admission replaced or duplicated a live list");
  require(r.failures == failures_before && !r.admission_halted, "Contended admission counted a hook failure");
  require(r.contended_invalidations == invalidations_before, "A contended miss was counted as an invalidation before its next hit");
  // With the registry free, the same lookup succeeds and the missed observation
  // invalidates only that recording.
  require(win::find_list(native) == item && !win::lookup_contended, "Uncontended lookup did not recover the live list");
  require(
      r.contended_invalidations == invalidations_before + 1 && win::graphics_status().contended_invalidations == invalidations_before + 1,
      "The next hit after a contended miss did not count its recording invalidation");
  require(win::ensure_list(native) == item && r.lists.size() == lists_before && r.failures == failures_before,
          "ensure_list did not return the live list once the lookup succeeded");

  // Failure storm: sustained error() calls halt admission and disarm once.
  require(win::graphics_armed(), "Registry not armed before the storm check");
  const auto peak_before = r.failure_rate_peak.load();
  for (unsigned i = 0; i + 1 < win::Registry::FailureStormPerSecond; ++i)
    win::error("test_failure");
  require(!r.admission_halted && win::graphics_armed(), "Admission halted below the storm rate");
  win::error("test_failure");
  require(r.admission_halted && !win::graphics_armed() && !win::runtime::manager().submission_gate_open(),
          "A failure storm did not halt admission and disarm");
  require(r.failure_rate_peak >= peak_before + win::Registry::FailureStormPerSecond, "Storm peak not recorded");
  require(!win::ensure_list(reinterpret_cast<ID3D12GraphicsCommandList*>(0x8100)), "Halted registry still admits lists");
  win::set_graphics_armed(true);
  require(!win::graphics_armed(), "Re-arming a halted registry succeeded");
  // Restore the fixture for the remaining checks.
  r.admission_halted = false;
  win::set_graphics_armed(true);
  r.lists.erase(native);
  win::known_lists = {};
  pipeline_forwards = 0;
}
// The state hooks inline the cached list lookup. A hit keeps every identity
// check, and a stale entry is forgotten before the hook observes anything: a
// Reset recorded on another thread, a retired list at the same address and an
// expired registration each reach only the live List. Admission reads the
// lookup flags only after a miss, which sets them afresh.
void state_hook_lookup_checks() {
  namespace win = taxi_camera::standalone;
  auto& r = win::registry();
  auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x8800);
  auto* pipeline = reinterpret_cast<ID3D12PipelineState*>(0x8810);
  const auto make = [&](std::uint64_t id) {
    auto list = std::make_shared<win::List>();
    list->native = native;
    list->id = id;
    list->ready = true;
    list->graphics.reset(list->recording, true);
    return list;
  };
  // A fresh observed state reports pipeline_missing until a SetPipelineState is applied.
  const auto bound = [](const win::List& list) { return std::string(list.graphics.incomplete_reason()) == "root_layout_missing"; };
  const auto call = [&] { PipelineHook::invoke(forward_pipeline, native, pipeline); };
  auto item = make(88);
  r.lists[native] = item;
  r.ready = true;
  win::set_graphics_observation_demand(true);
  require(win::observation_enabled(), "State-hook lookup fixture needs observation enabled");
  win::known_lists = {};
  win::registry_lookup_calls = 0;
  call();
  require(bound(*item) && win::registry_lookup_calls == 1, "A state hook's first call must resolve its list through the registry");
  item->graphics.reset(item->recording, true);
  call();
  require(bound(*item) && win::registry_lookup_calls == 1, "A state hook's cached hit must observe without a registry lookup");
  ++item->recording;  // A Reset recorded on another thread; this thread's entry is stale.
  item->graphics.reset(item->recording, true);
  call();
  require(bound(*item) && win::registry_lookup_calls == 2, "A recording change must forget the cached entry and relearn it");
  auto replacement = make(89);
  item->alive = false;
  item->graphics.reset(item->recording, true);
  r.lists[native] = replacement;
  call();
  require(bound(*replacement) && !bound(*item) && win::registry_lookup_calls == 3,
          "A retired list's cached entry must never receive the replacement's state");
  std::weak_ptr<win::List> expired = replacement;
  r.lists.erase(native);
  replacement.reset();
  require(expired.expired(), "Fixture still owns the replaced list");
  auto third = make(90);
  r.lists[native] = third;
  call();
  require(bound(*third) && win::registry_lookup_calls == 4, "An expired registration must be forgotten before the hook observes");
  const auto invalidations = r.contended_invalidations.load();
  win::contended_lists.remember(native);  // A lookup of this list expired earlier on this thread.
  call();
  require(std::string(third->graphics.incomplete_reason()) == "registry_contended" && r.contended_invalidations == invalidations + 1 &&
              win::registry_lookup_calls == 4,
          "The next state-hook hit after a contended miss must invalidate that recording once");
  win::lookup_contended = true;  // As a contended lookup earlier on this thread left it.
  third->graphics.reset(third->recording, true);
  call();
  require(bound(*third), "A cached hit after a contended lookup elsewhere must still observe");
  require(!win::find_list_raw(reinterpret_cast<ID3D12GraphicsCommandList*>(0x8900)) && !win::lookup_contended,
          "A miss after a hit must report its own uncontended result to admission");
  require(pipeline_forwards == 7, "Every state-hook call must forward exactly once");
  r.lists.erase(native);
  win::known_lists = {};
  pipeline_forwards = 0;
  std::puts("PASS state-hook lookup: cached hits, stale recording, retired and expired lists, contended recording, lookup flags.");
}

void reset_endpoint_probe_checks() {
  namespace re = taxi_camera::standalone::reset_endpoint;
  constexpr std::uintptr_t native_base = 0x10000000ull;
  constexpr std::uintptr_t native_end = 0x10010000ull;
  constexpr std::uintptr_t relay_base = 0x20000000ull;
  constexpr std::uintptr_t foreign_base = 0x30000000ull;
  constexpr std::uintptr_t foreign_end = 0x30010000ull;
  std::unordered_map<std::uintptr_t, std::vector<std::uint8_t>> mem;
  const auto put = [&](std::uintptr_t addr, std::initializer_list<std::uint8_t> bytes) { mem[addr].assign(bytes.begin(), bytes.end()); };
  const auto put_u64 = [&](std::uintptr_t addr, std::uint64_t v) {
    std::vector<std::uint8_t> bytes(8);
    std::memcpy(bytes.data(), &v, 8);
    mem[addr] = std::move(bytes);
  };
  const auto is_native = [&](const void* p) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    return a >= native_base && a < native_end;
  };
  const auto is_image = [&](const void* p) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    return (a >= native_base && a < native_end) || (a >= foreign_base && a < foreign_end);
  };
  const auto read_mem = [&](const void* p, void* out, std::size_t n) noexcept {
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    for (const auto& [base, data] : mem) {
      if (addr >= base && addr + n <= base + data.size()) {
        std::memcpy(out, data.data() + (addr - base), n);
        return true;
      }
    }
    return false;
  };
  const auto p_at = [](std::uintptr_t a) { return reinterpret_cast<const void*>(a); };

  // 1. Clean native function prologue.
  put(native_base + 0x100, {0x48, 0x89, 0x5C, 0x24, 0x08});
  auto r = re::inspect(p_at(native_base + 0x100), is_native, is_image, read_mem);
  require(r.verified && r.kind == re::Kind::native && r.owner_address == p_at(native_base + 0x100), "Clean native Reset passes");

  // 2. Internal E9 jump within native D3D12.
  put(native_base + 0x200, {0xE9, 0xFB, 0x00, 0x00, 0x00});  // -> native_base + 0x300
  put(native_base + 0x300, {0x40, 0x53, 0x48, 0x83});
  r = re::inspect(p_at(native_base + 0x200), is_native, is_image, read_mem);
  require(r.verified && r.kind == re::Kind::native && r.owner_address == p_at(native_base + 0x300), "Internal native D3D12 thunk passes");

  // 3. EB short jump -> E9 -> foreign DLL.
  put(native_base + 0x400, {0xEB, 0x0E});  // -> native_base + 0x410
  {
    const std::int32_t rel = static_cast<std::int32_t>(foreign_base + 0x120 - (native_base + 0x415));
    std::uint8_t b[5]{0xE9};
    std::memcpy(b + 1, &rel, 4);
    mem[native_base + 0x410].assign(b, b + 5);
  }
  r = re::inspect(p_at(native_base + 0x400), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(foreign_base + 0x120),
          "EB -> E9 detour resolves foreign DLL owner");

  // 4. MinHook 64-bit relay: E9 in D3D12 -> non-image FF 25 [rip+0] -> foreign DLL.
  {
    const std::int32_t rel = static_cast<std::int32_t>(relay_base - (native_base + 0x505));
    std::uint8_t b[5]{0xE9};
    std::memcpy(b + 1, &rel, 4);
    mem[native_base + 0x500].assign(b, b + 5);
  }
  put(relay_base, {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});
  put_u64(relay_base + 6, foreign_base + 0x8A89);
  r = re::inspect(p_at(native_base + 0x500), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(foreign_base + 0x8A89),
          "MinHook FF 25 relay resolves foreign DLL owner");

  // 5. mov rax, imm64; jmp rax -> foreign DLL.
  {
    std::uint8_t b[12]{0x48, 0xB8};
    const std::uint64_t target = foreign_base + 0x2222;
    std::memcpy(b + 2, &target, 8);
    b[10] = 0xFF;
    b[11] = 0xE0;
    mem[native_base + 0x600].assign(b, b + 12);
  }
  r = re::inspect(p_at(native_base + 0x600), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(foreign_base + 0x2222),
          "mov rax; jmp rax detour resolves foreign DLL owner");

  // 6. mov r11, imm64; jmp r11 -> foreign DLL.
  {
    std::uint8_t b[13]{0x49, 0xBB};
    const std::uint64_t target = foreign_base + 0x3333;
    std::memcpy(b + 2, &target, 8);
    b[10] = 0x41;
    b[11] = 0xFF;
    b[12] = 0xE3;
    mem[native_base + 0x700].assign(b, b + 13);
  }
  r = re::inspect(p_at(native_base + 0x700), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(foreign_base + 0x3333),
          "mov r11; jmp r11 detour resolves foreign DLL owner");

  // 7. Direct foreign vtable slot.
  r = re::inspect(p_at(foreign_base + 0x4444), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::vtable_hook && r.owner_address == p_at(foreign_base + 0x4444),
          "Foreign vtable override reports vtable kind and owner");

  // 8. Jump cycle (EB FE) fails closed without looping.
  put(native_base + 0x800, {0xEB, 0xFE});
  r = re::inspect(p_at(native_base + 0x800), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(native_base + 0x800), "Self-jump cycle fails closed");

  // 9. Unreadable bytes fail closed.
  r = re::inspect(p_at(native_base + 0x900), is_native, is_image, read_mem);
  require(!r.verified && r.kind == re::Kind::detour && r.owner_address == p_at(native_base + 0x900), "Unreadable entry bytes fail closed");

  // 10. Real guarded memory read helper.
  const std::uint8_t sample[]{0x48, 0x89, 0x5C, 0x24};
  std::uint8_t copy[4]{};
  require(re::read_guarded_bytes(sample, copy, sizeof(copy)) && std::memcmp(sample, copy, sizeof(copy)) == 0,
          "read_guarded_bytes reads committed stack bytes");
  require(!re::read_guarded_bytes(nullptr, copy, sizeof(copy)), "read_guarded_bytes rejects null address");
  std::puts(
      "PASS Reset endpoint probe: native, internal thunk, EB/E9, MinHook FF 25, mov/jmp, vtable override, cycle and unreadable guards.");
}

unsigned idle_bypass_depth_seen{};
void STDMETHODCALLTYPE forward_pipeline_check_depth(ID3D12GraphicsCommandList*, ID3D12PipelineState*) {
  ++pipeline_forwards;
  idle_bypass_depth_seen = taxi_camera::standalone::owned_depth;
}
unsigned rtv_create_forwards{};
void STDMETHODCALLTYPE forward_rtv_create(ID3D12Device*,
                                          ID3D12Resource*,
                                          const D3D12_RENDER_TARGET_VIEW_DESC*,
                                          D3D12_CPU_DESCRIPTOR_HANDLE) {
  ++rtv_create_forwards;
}
std::uint64_t hook_timing_calls(unsigned site) {
  std::uint64_t total = 0;
  for (const auto& slot : taxi_camera::hook_timing::slots)
    total += slot.calls[site].load(std::memory_order_relaxed);
  return total;
}
struct StubFence {
  void** vtbl;
  ULONG refs = 1;
  static HRESULT STDMETHODCALLTYPE qi(void* self, REFIID iid, void** out) {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Fence)) {
      *out = self;
      add_ref(self);
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  static ULONG STDMETHODCALLTYPE add_ref(void* self) { return ++static_cast<StubFence*>(self)->refs; }
  static ULONG STDMETHODCALLTYPE release(void* self) { return --static_cast<StubFence*>(self)->refs; }
};
struct StubDevice {
  void** vtbl;
  StubFence fence;
  ULONG refs = 1;
  static HRESULT STDMETHODCALLTYPE qi(void* self, REFIID iid, void** out) {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Device)) {
      *out = self;
      add_ref(self);
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  static ULONG STDMETHODCALLTYPE add_ref(void* self) { return ++static_cast<StubDevice*>(self)->refs; }
  static ULONG STDMETHODCALLTYPE release(void* self) { return --static_cast<StubDevice*>(self)->refs; }
  static HRESULT STDMETHODCALLTYPE create_fence(void* self, UINT64, D3D12_FENCE_FLAGS, REFIID iid, void** out) {
    return StubFence::qi(&static_cast<StubDevice*>(self)->fence, iid, out);
  }
};
struct StubCommandList {
  void** vtbl;
  StubDevice* dev = nullptr;
  std::atomic<bool>* block_flag = nullptr;
  std::atomic<bool>* entered_flag = nullptr;
  std::atomic<unsigned> get_type_calls{0};
  ULONG refs = 1;
  static HRESULT STDMETHODCALLTYPE qi(void* self, REFIID iid, void** out) {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12GraphicsCommandList)) {
      *out = self;
      add_ref(self);
      return S_OK;
    }
    // Deliberately refuse ID3D12GraphicsCommandList7 so boundary::register_list fails.
    return E_NOINTERFACE;
  }
  static ULONG STDMETHODCALLTYPE add_ref(void* self) { return ++static_cast<StubCommandList*>(self)->refs; }
  static ULONG STDMETHODCALLTYPE release(void* self) { return --static_cast<StubCommandList*>(self)->refs; }
  static HRESULT STDMETHODCALLTYPE get_device(void* self, REFIID iid, void** out) {
    return StubDevice::qi(static_cast<StubCommandList*>(self)->dev, iid, out);
  }
  static D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE get_type(void* self) {
    auto* list = static_cast<StubCommandList*>(self);
    list->get_type_calls.fetch_add(1, std::memory_order_relaxed);
    if (list->entered_flag)
      list->entered_flag->store(true, std::memory_order_release);
    if (list->block_flag)
      while (!list->block_flag->load(std::memory_order_acquire))
        SwitchToThread();
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
  }
};
void perf_hot_path_regression_checks() {
  namespace win = taxi_camera::standalone;
  namespace ht = taxi_camera::hook_timing;
  auto& r = win::registry();
  const auto old_ready = r.ready.load();
  const auto old_epoch = r.observation_epoch.load();
  const auto old_diag = r.diagnostics_enabled.load();
  const auto old_backfill = r.live_backfill.exchange(false);
  const auto old_device = r.device;
  const auto old_key = r.key;
  const auto old_refused_by = r.list_refused_by.load();
  const auto old_refusal_reason = r.list_refusal_reason.load();
  const auto old_failures = r.failures.load();
  const auto old_error = r.error.load();
  const auto old_win_ms = r.failure_window_ms.load();
  const auto old_win_cnt = r.failure_window_count.load();
  const auto old_peak = r.failure_rate_peak.load();
  const auto old_halted = r.admission_halted.load();
  const auto old_stride = r.rtv_stride;
  const auto old_draws = r.draws.load();
  const auto old_unresolved = r.pass_unresolved_targets.load();
  const auto old_no_targets = r.pass_no_targets.load();

  // 1. after_draw with untracked targets (count > 0, has_tracked_target == false)
  r.ready = true;
  r.rtv_stride = 32;
  r.observation_epoch = 2;  // Idle
  auto item = std::make_shared<win::List>();
  item->native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x9d1000);
  item->id = 9101;
  item->ready = true;
  r.lists[item->native] = item;
  win::known_lists = {};
  const D3D12_CPU_DESCRIPTOR_HANDLE untracked[2]{{0x88100}, {0x88120}};
  TargetsHook::invoke(forward_targets, item->native, 2, untracked, FALSE, nullptr);
  require(item->count == 2 && !item->has_tracked_target, "Untracked OM bind must preserve count while leaving has_tracked_target false");
  item->submission_proof.reset(1, true);
  win::unpublished_draws = 0;
  const auto draws_before = r.draws.load();
  win::after_draw(nullptr, item->native, item->id, true);
  require(item->submission_proof.first_gpu_work() == 12 && r.draws == draws_before && win::unpublished_draws == 0,
          "Idle after_draw with untracked targets must record gpu_work without touching draws");
  // Observed mode: must flush unpublished_draws at 256 and clear pfd_dirty/pfd_transition.
  r.observation_epoch = 3;
  item->observation_epoch = 3;
  item->pfd_dirty = true;
  item->pfd_transition = true;
  const auto source_draws_before = win::runtime::manager().statistics().source_draws;
  for (unsigned i = 0; i < 256; ++i)
    win::after_draw(nullptr, item->native, item->id, true);
  require(r.draws == draws_before + 256 && win::unpublished_draws == 0 && !item->pfd_dirty && !item->pfd_transition &&
              win::runtime::manager().statistics().source_draws == source_draws_before,
          "Observed after_draw with untracked targets must flush unpublished_draws and clear pfd flags without source draws");
  // pass_unresolved_targets must still count count > 0.
  const auto unresolved_before = r.pass_unresolved_targets.load();
  const auto no_targets_before = r.pass_no_targets.load();
  win::invalidate(nullptr, item->native, item->id, win::boundary::InvalidationPassBegin);
  require(r.pass_unresolved_targets == unresolved_before + 1 && r.pass_no_targets == no_targets_before,
          "Untracked bindings must keep list->count for pass_unresolved_targets");

  // 2. StateHook::invoke idle bypass hoisted above hook_timing::state, preserving OwnedWork & idle_state_bypasses.
  r.observation_epoch = 2;  // Idle
  win::set_graphics_diagnostics_enabled(true);
  const auto state_calls_before = hook_timing_calls(ht::state);
  const auto bypasses_before = r.idle_state_bypasses.load();
  const auto pipe_forwards_before = pipeline_forwards;
  idle_bypass_depth_seen = 0;
  PipelineHook::invoke(forward_pipeline_check_depth, item->native, nullptr);
  require(pipeline_forwards == pipe_forwards_before + 1 && idle_bypass_depth_seen == 1 && !win::owned_depth &&
              r.idle_state_bypasses == bypasses_before + 1 && hook_timing_calls(ht::state) == state_calls_before,
          "Idle StateHook bypass must guard re-entry, count idle_state_bypasses, and skip hook_timing::state");

  // 3. Re-entrant device hook skips hook_timing::device and does not poison outer Forward entries.
  const auto device_calls_before = hook_timing_calls(ht::device);
  const auto rtv_forwards_before = rtv_create_forwards;
  win::rtv_creation.original = reinterpret_cast<void*>(&forward_rtv_create);
  {
    ht::Scope outer(ht::state);
    const auto entries_before = ht::current.entries;
    const win::OwnedWork guard;
    win::rtv_create(r.device, nullptr, nullptr, {0});
    require(rtv_create_forwards == rtv_forwards_before + 1 && ht::current.entries == entries_before,
            "Re-entrant device hook poisoned outer hook_timing entries");
  }
  require(hook_timing_calls(ht::device) == device_calls_before, "Re-entrant device hook entered hook_timing::device");
  win::rtv_creation.original = nullptr;

  // 4. ensure_list boundary refusal must NOT call SceneCaptureManager or be hidden by stale last_call_contended.
  static void* fence_vtbl[4]{reinterpret_cast<void*>(&StubFence::qi), reinterpret_cast<void*>(&StubFence::add_ref),
                             reinterpret_cast<void*>(&StubFence::release), nullptr};
  static void* dev_vtbl[40]{};
  dev_vtbl[0] = reinterpret_cast<void*>(&StubDevice::qi);
  dev_vtbl[1] = reinterpret_cast<void*>(&StubDevice::add_ref);
  dev_vtbl[2] = reinterpret_cast<void*>(&StubDevice::release);
  dev_vtbl[36] = reinterpret_cast<void*>(&StubDevice::create_fence);
  static void* list_vtbl[16]{};
  list_vtbl[0] = reinterpret_cast<void*>(&StubCommandList::qi);
  list_vtbl[1] = reinterpret_cast<void*>(&StubCommandList::add_ref);
  list_vtbl[2] = reinterpret_cast<void*>(&StubCommandList::release);
  list_vtbl[7] = reinterpret_cast<void*>(&StubCommandList::get_device);
  list_vtbl[8] = reinterpret_cast<void*>(&StubCommandList::get_type);
  static StubDevice fake_device{dev_vtbl, {fence_vtbl}};
  constexpr std::uint64_t TestKey = 0xfeedface1234ull;
  auto* fake_dev_ptr = reinterpret_cast<ID3D12Device*>(&fake_device);
  require(win::runtime::manager().register_device(TestKey, fake_dev_ptr), "Fixture device registration failed");
  std::atomic<bool> entered{false}, release{false};
  StubCommandList slow_list{list_vtbl, &fake_device, &release, &entered};
  StubCommandList bad_list{list_vtbl, &fake_device, nullptr, nullptr};
  auto* slow_ptr = reinterpret_cast<ID3D12GraphicsCommandList*>(&slow_list);
  auto* bad_ptr = reinterpret_cast<ID3D12GraphicsCommandList*>(&bad_list);
  r.device = fake_dev_ptr;
  r.key = TestKey;
  r.admission_halted = false;
  r.failure_window_ms = 0;
  r.failure_window_count = 0;
  const auto lifecycle_contention_before = r.contention[static_cast<unsigned>(win::ContentionSite::registry_lifecycle)].load();
  const auto failures_before = r.failures.load();
  std::thread blocker([&] { win::runtime::manager().register_command_list(slow_ptr, TestKey, 1); });
  while (!entered.load(std::memory_order_acquire))
    SwitchToThread();
  require(!win::runtime::manager().register_command_list(nullptr, 0, 0) && taxi_camera::SceneCaptureManager::last_call_contended(),
          "Fixture failed to trigger manager contention");
  const auto admitted = win::ensure_list(bad_ptr, true);
  release.store(true, std::memory_order_release);
  blocker.join();
  require(!admitted, "Boundary-refused command list must not be admitted");
  require(bad_list.get_type_calls.load() == 1, "Boundary-refused command list must not reach SceneCaptureManager::register_command_list");
  require(std::string(r.list_refused_by.load()) == "boundary" && r.failures == failures_before + 1 &&
              r.contention[static_cast<unsigned>(win::ContentionSite::registry_lifecycle)] == lifecycle_contention_before,
          "Stale last_call_contended must not hide boundary refusal in ensure_list");
  win::runtime::manager().destroy_device(TestKey);

  // Restore fixture state.
  r.lists.erase(item->native);
  r.lists.erase(bad_ptr);
  r.list_index.erase_retired();
  r.device = old_device;
  r.key = old_key;
  r.list_refused_by.store(old_refused_by);
  r.list_refusal_reason.store(old_refusal_reason);
  r.failures.store(old_failures);
  r.error.store(old_error);
  r.failure_window_ms.store(old_win_ms);
  r.failure_window_count.store(old_win_cnt);
  r.failure_rate_peak.store(old_peak);
  r.admission_halted.store(old_halted);
  r.rtv_stride = old_stride;
  r.draws.store(old_draws);
  r.pass_unresolved_targets.store(old_unresolved);
  r.pass_no_targets.store(old_no_targets);
  r.diagnostics_enabled.store(old_diag);
  r.observation_epoch.store(old_epoch);
  r.live_backfill.store(old_backfill);
  r.ready.store(old_ready);
  win::known_lists = {};
  std::puts("PASS perf hot-path fixes: has_tracked_target after_draw, hoisted StateHook/device Scope, ensure_list boundary refusal.");
}

int main() {
  namespace win = taxi_camera::standalone;
  namespace boundary = taxi_camera::engine_hook::render_boundary;
  try {
    reset_endpoint_probe_checks();
    contended_admission_checks();
    state_hook_lookup_checks();
    state_reentry_checks();
    descriptor_identity_checks();
    submission_close_endpoint_checks();
    submission_profile_filter_checks();
    submission_gpu_classification_checks();
    unbound_clear_suffix_checks();
    deferred_settlement_checks();
    known_list_and_idle_checks();
    display_session_reset_checks();
    submission_registry_wait_checks();
    shadow_retake_fallback_checks();
    inventory_checks();
    perf_hot_path_regression_checks();
    auto& r = win::registry();
    auto* native = reinterpret_cast<ID3D12GraphicsCommandList*>(0x1000);
    auto* first_native = reinterpret_cast<ID3D12Resource*>(0x2000);
    auto* second_native = reinterpret_cast<ID3D12Resource*>(0x3000);
    auto* unrelated_native = reinterpret_cast<ID3D12Resource*>(0x4000);
    auto item = std::make_shared<win::List>();
    item->native = native;
    item->id = 40;
    item->ready = true;
    auto first = std::make_shared<win::Resource>(), second = std::make_shared<win::Resource>();
    first->native = first_native;
    first->id = 1001;
    second->native = second_native;
    second->id = 1002;
    r.lists[native] = item;
    first->display_shape = first->display_shape || win::display_shaped(first->desc);  // As admission decides it.
    r.resources[first_native] = first;
    second->display_shape = second->display_shape || win::display_shaped(second->desc);  // As admission decides it.
    r.resources[second_native] = second;
    r.routes.select_explicit({1001, 1002});
    r.active_mask = 3;
    win::refresh_selected(r);
    const win::PfdCopyProof::Key first_key{0x2000, 1001}, second_key{0x3000, 1002};
    constexpr auto scope = boundary::ScopeEnabled | boundary::ScopePriorGpuWork;
    const auto initialize = [&] {
      item->copy_proof.reset(true);
      item->pfd_transition = false;
      item->targets[0].resource = first;
      item->count = 1;
      item->pending_pfds[0].resource = first;
      item->pending_pfds[1].resource = second;
      item->pending_rt = {true, true};
    };
    std::vector<D3D12_RESOURCE_BARRIER> barriers(10171);
    for (auto& barrier : barriers) {
      barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition = {unrelated_native, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    }
    barriers[17] = {};
    barriers[17].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barriers[17].UAV.pResource = unrelated_native;
    barriers[5000].Transition = {first_native, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
    barriers.back().Transition = {second_native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    std::array<double, 2> ms{};
    std::array<std::uint64_t, 2> lookups{}, shared_lookups{};
    // list_lookup_calls counts every list lookup, raw or shared, while the
    // diagnostics are on; metadata_lookup_calls only the shared find_list ones.
    win::set_graphics_diagnostics_enabled(true);
    for (unsigned batched = 0; batched < 2; ++batched) {
      initialize();
      win::metadata_lookup_calls = 0;
      const auto lookups_before = r.list_lookup_calls.load();
      const auto start = std::chrono::steady_clock::now();
      if (batched)
        win::metadata_begin(nullptr, native, item->id);
      for (unsigned n = 0; n < barriers.size(); ++n) {
        win::observe_legacy(nullptr, native, item->id, barriers[n], scope);
        if (n == 4999)
          require(!item->pfd_transition && item->pending_rt[0] && item->pending_rt[1], "Unrelated metadata changed PFD bindings");
      }
      if (batched)
        win::metadata_end(nullptr, native, item->id);
      ms[batched] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      lookups[batched] = r.list_lookup_calls - lookups_before;
      shared_lookups[batched] = win::metadata_lookup_calls;
      require(item->pfd_transition && !item->pending_rt[0] && !item->pending_rt[1],
              "Matching transitions did not invalidate pending RTT evidence");
      require(item->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::unknown, "Pre-forward metadata became capture permission");
      item->copy_proof.after_draw(first_key);
      item->copy_proof.after_draw(second_key);
      require(item->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::legacy_rt &&
                  item->copy_proof.mode(second_key) == win::PfdCopyProof::Mode::unknown,
              "Batched ordered model differs from direct metadata delivery");
    }
    require(lookups[0] == (barriers.size() - 1) * 3 && lookups[1] == 1, "Production bridge did not resolve once per metadata batch");
    // Unbatched metadata resolves through the raw lookup (metadata_list): only
    // the first misses the thread's list cache and reads the registry.
    require(shared_lookups[0] == 1 && !shared_lookups[1], "Metadata batch did not borrow its cached list without a shared lookup");
    require(!win::metadata_batches.current(native, item->id), "Production metadata end retained its scope");
    initialize();
    D3D12_TEXTURE_BARRIER texture{};
    texture.pResource = first_native;
    texture.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
    texture.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
    texture.Subresources = {0, 1, 0, 1, 0, 1};
    win::metadata_lookup_calls = 0;
    const auto enhanced_lookups_before = r.list_lookup_calls.load();
    win::metadata_begin(nullptr, native, item->id);
    win::observe_enhanced(nullptr, reinterpret_cast<ID3D12GraphicsCommandList7*>(native), item->id, texture, scope);
    win::metadata_end(nullptr, native, item->id);
    const auto enhanced_lookups = r.list_lookup_calls - enhanced_lookups_before;
    win::set_graphics_diagnostics_enabled(false);
    item->copy_proof.after_draw(first_key);
    require(enhanced_lookups == 1 && !win::metadata_lookup_calls &&
                item->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::enhanced_rt && !item->pending_rt[0] && item->pending_rt[1],
            "Enhanced metadata did not preserve matching/unrelated semantics");

    win::metadata_begin(nullptr, native, item->id);
    ++item->recording;  // Same fields renewed by the observed successful native Reset.
    item->copy_proof.reset(true);
    win::metadata_lookup_calls = 0;
    win::observe_legacy(nullptr, native, item->id, barriers[5000], scope);
    // The renewed recording misses the thread's list cache, so the first
    // lookup reads the registry and refills the cache for the other two.
    require(win::metadata_lookup_calls == 1, "Reset recording mismatch did not use a fresh registry lookup");
    auto replacement = std::make_shared<win::List>();
    replacement->native = native;
    replacement->id = 41;
    replacement->copy_proof.reset(true);
    item->alive = false;
    r.lists[native] = replacement;
    win::observe_legacy(nullptr, native, 40, barriers[5000], scope);
    replacement->copy_proof.after_draw(first_key);
    require(replacement->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::unknown,
            "Retired cached generation crossed into replacement List");
    win::metadata_end(nullptr, native, 40);
    win::metadata_begin(nullptr, native, 41);
    win::observe_legacy(nullptr, native, 41, barriers[5000], scope);
    win::metadata_end(nullptr, native, 41);
    replacement->copy_proof.after_draw(first_key);
    require(replacement->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::legacy_rt,
            "Fresh generation failed to establish its own proof");
    r.selected_mask = 0;
    win::metadata_begin(nullptr, native, 41);
    win::observe_legacy(nullptr, native, 41, barriers[5000], scope);
    win::metadata_end(nullptr, native, 41);
    replacement->copy_proof.after_draw(first_key);
    require(replacement->copy_proof.mode(first_key) == win::PfdCopyProof::Mode::unknown, "Deselection failed to clear retained proof");
    {
      // The first report only sets the interval baseline; the next names the
      // registry lines that held the lock since then, with list misses.
      char report[1400];
      win::lock_hold_report(report, sizeof(report));
      win::known_lists = {};
      win::find_list(native);
      {
        const win::WorkerRegistryLock held(r);
      }
      win::lock_hold_report(report, sizeof(report));
      const std::string text(report);
      require(text.rfind("Lock holds (site=count/total_us/max_us)", 0) == 0 && text.find(" registry: L") != std::string::npos &&
                  text.find("list_misses=1 ") != std::string::npos && text.find("; manager:") != std::string::npos,
              "Lock hold report is malformed or missed the registry holds");
    }
    std::printf(
        "{\"checks\":%u,\"barriers\":%zu,\"unscopedLookups\":%llu,\"batchedLookups\":%llu,\"unscopedMs\":%.3f,\"batchedMs\":%.3f,"
        "\"nativeGpuCalls\":0}\n",
        checks, barriers.size(), lookups[0], lookups[1], ms[0], ms[1]);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
  }
}
