// Exercise production late-attachment metadata without a simulator or GPU.
// Native addresses below are identity tokens and must never be dereferenced.
#include <array>
#include <cstdio>
#include <memory>
#include <thread>
#include "../../src/bridge/d3d12_bridge.cpp"
#include "../../src/profiles/discovered.hpp"

namespace {
namespace win = taxi_camera::standalone;
namespace profiles = taxi_camera::profiles;
unsigned checks{}, failures{};

void expect(const char* name, unsigned long long actual, unsigned long long expected) {
  ++checks;
  const bool passed = actual == expected;
  failures += !passed;
  if (!passed)
    std::fprintf(stderr, "FAIL %s: actual=%llu expected=%llu\n", name, actual, expected);
}

ID3D12Resource* resource_address(unsigned i) {
  return reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(0x10000 + 0x100 * i));
}
ID3D12GraphicsCommandList* list_address(unsigned i) {
  return reinterpret_cast<ID3D12GraphicsCommandList*>(static_cast<std::uintptr_t>(0x100000 + 0x100 * i));
}

std::shared_ptr<win::Resource> display(unsigned i) {
  auto item = std::make_shared<win::Resource>();
  item->native = resource_address(i);
  item->id = i + 1;
  item->desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  item->desc.Width = profiles::IniA380.width;
  item->desc.Height = profiles::IniA380.height;
  item->desc.DepthOrArraySize = item->desc.MipLevels = 1;
  item->desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
  item->desc.SampleDesc.Count = 1;
  item->desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  item->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  return item;
}

void clear_fixture(win::Registry& r) {
  win::clear_views(r);
  r.resources.clear();
  r.lists.clear();
  r.routes.reset();
  r.named_targets = {};
  r.selected_resources = {};
  r.active_mask = r.calibration_mask = 0;
  win::refresh_selected(r);
  r.profile = &profiles::A380;
  win::panel_discovery_on.store(false, std::memory_order_relaxed);
  win::panel_backfill_hold.store(false, std::memory_order_relaxed);
  r.live_backfill = true;
  r.backfill_started_ms = r.backfill_inventory_ms = 0;
  r.backfill_full_window = false;
  r.observation_epoch = 2;  // CPU cases need metadata discovery, not graphics replay.
  for (auto& slot : r.seen_resources.slots)
    slot = nullptr;
  for (auto& slot : r.backfill_displays)
    slot = nullptr;
  r.live_bind.clear_all();
}

// Seed the post-QI metadata produced by observe_resource. Profile eligibility
// and descriptor recovery still go through the real production handlers.
void seed_observed_display(win::Registry& r, const std::shared_ptr<win::Resource>& item) {
  r.seen_resources.remember(item->native);
  item->display_shape = item->display_shape || win::display_shaped(item->desc);  // As admission decides it.
  r.resources[item->native] = item;
  win::remember_backfill_display(r, item->native);
  win::maybe_stop_live_backfill(r);
}

void profile_switch_case() {
  auto& r = win::registry();
  clear_fixture(r);
  std::array<std::shared_ptr<win::Resource>, 8> items{};
  for (unsigned i = 0; i < items.size(); ++i) {
    items[i] = display(i);
    seed_observed_display(r, items[i]);
  }
  expect("ini display passes generic dimension and RT policy", win::relevant(items[0]->desc), true);
  expect("ini display is excluded by initial FBW profile", win::display_item(r, *items[0]), false);
  win::List list;
  list.native = list_address(0);
  win::consider_live_resource(list.native, items[0]->native, taxi_camera::source_state::Model::legacy_rt);
  win::bind_live_rtv(r, list, 0x30000);
  expect("initial FBW profile cannot associate ini RTV", list.targets[0].resource != nullptr, false);
  // The absent runtime device can report private_patch_profile_failed. The
  // actual registry profile update and all metadata checks still execute.
  r.live_backfill = false;
  r.backfill_started_ms = r.backfill_inventory_ms = 1;
  win::set_aircraft_profile(profiles::IniA380.id);
  expect("profile switch rearms expired attachment observation", r.live_backfill.load(), true);
  expect("profile switch resets previous attachment deadlines", r.backfill_started_ms || r.backfill_inventory_ms, false);
  expect("actual profile switch exposes the complete existing inventory", win::pfd_inventory().size(), 8);
  for (unsigned i = 0; i < items.size(); ++i) {
    win::consider_live_resource(list.native, items[i]->native, taxi_camera::source_state::Model::legacy_rt);
    win::bind_live_rtv(r, list, 0x30000 + 32 * i);
    expect("subsequent use recovers each already-observed display", list.targets[0].resource == items[i], true);
  }
  expect("complete switched profile has eight distinct RTV associations", win::live_display_rtvs(r), 8);
  expect("restarted association keeps its full observation window", r.live_backfill.load(), true);
  win::service_live_backfill(1000, 8);
  win::service_live_backfill(1000 + win::LiveBackfillAssociateMs, 8);
  expect("restarted association ends at its bounded deadline", r.live_backfill.load(), false);
  win::discover_pfds(1000);
  expect("a late-discovered group is never guessed from creation order",
         win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{}, true);
  win::set_named_targets({items[7]->id, items[5]->id, 0});
  win::discover_pfds(1000);
  expect("a late-discovered group takes the textures its marks name",
         win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{items[7]->id, items[5]->id}, true);
  clear_fixture(r);
}

void hint_lifetimes_case() {
  win::Registry::LiveBindHint hints;
  hints.note(list_address(0), resource_address(0));
  expect("first hint is consumed", hints.take(list_address(0)) == resource_address(0), true);
  hints.note(list_address(0), resource_address(0));
  expect("same resource can provide another hint after take", hints.take(list_address(0)) == resource_address(0), true);
  hints.note(list_address(0), resource_address(0));
  hints.clear(list_address(0));
  expect("Reset or ClearState discards prior hint", hints.take(list_address(0)) == nullptr, true);
  hints.note(list_address(0), resource_address(0));
  expect("same resource can provide a fresh recording hint", hints.take(list_address(0)) == resource_address(0), true);
  unsigned associated = 0;
  constexpr unsigned Lifetimes = win::Registry::LiveBindHint::Slots * 2 + 1;
  for (unsigned i = 0; i < Lifetimes; ++i) {
    hints.note(list_address(i), resource_address(i));
    associated += hints.take(list_address(i)) == resource_address(i);
    hints.clear(list_address(i));
  }
  expect("sequential list lifetimes recycle bounded association slots", associated, Lifetimes);
  hints.note(list_address(0), resource_address(0));
  hints.note(list_address(0), resource_address(1));
  expect("multiple resource entries refuse ambiguous association", hints.take(list_address(0)) == nullptr, true);
  hints.clear(list_address(0));
  hints.note(list_address(0), resource_address(0));
  hints.note(list_address(1), resource_address(1));
  hints.clear(list_address(1));
  expect("another list Reset cannot discard this list hint", hints.take(list_address(0)) == resource_address(0), true);
  hints.note(list_address(0), resource_address(0));
  hints.note(list_address(0), resource_address(0));
  expect("repeated same-resource entry remains unambiguous", hints.take(list_address(0)) == resource_address(0), true);

  auto& r = win::registry();
  clear_fixture(r);
  for (unsigned i = 0; i < Lifetimes; ++i) {
    win::List list;
    list.native = list_address(i);
    list.id = i + 1;
    r.live_bind.note(list.native, resource_address(i), i + 1);
    // The native lifetime callback must release its slot without an OM bind,
    // Reset, explicit clear, or take occurring during this recording.
    list.retire();
  }
  const auto next_list = list_address(Lifetimes);
  r.live_bind.note(next_list, resource_address(Lifetimes), Lifetimes + 1);
  expect("actual List retirement recycles slots without consuming hints", r.live_bind.take(next_list) == resource_address(Lifetimes), true);
  expect("actual List retirement discards its stale association", r.live_bind.take(list_address(0)) == nullptr, true);
  clear_fixture(r);
}

void distinct_associations_case() {
  const auto registry = std::make_unique<win::Registry>();
  auto& r = *registry;
  r.profile = &profiles::IniA380;
  r.live_backfill = true;
  std::array<std::shared_ptr<win::Resource>, 8> items{};
  for (unsigned i = 0; i < items.size(); ++i) {
    items[i] = display(i);
    seed_observed_display(r, items[i]);
  }
  for (unsigned i = 0; i < 8; ++i)
    win::replace_view(r, 0x40000 + 32 * i, {items[0], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  expect("descriptor aliases count as one distinct display association", win::live_display_rtvs(r), 1);
  win::maybe_stop_live_backfill(r);
  expect("eight handles for one display cannot stop attachment", r.live_backfill.load(), true);
  for (unsigned i = 1; i < 7; ++i)
    win::replace_view(r, 0x41000 + 32 * i, {items[i], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::maybe_stop_live_backfill(r);
  expect("seven distinct associations cannot stop ini attachment", r.live_backfill.load(), true);
  win::replace_view(r, 0x41000 + 32 * 7, {items[7], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  expect("all eight resources have distinct associations", win::live_display_rtvs(r), 8);
  win::maybe_stop_live_backfill(r);
  expect("complete ini attachment can stop extra observation", r.live_backfill.load(), false);
  r.live_backfill = true;
  const auto ninth = display(8);
  seed_observed_display(r, ninth);
  win::maybe_stop_live_backfill(r);
  expect("an additional unassociated eligible resource keeps discovery active", r.live_backfill.load(), true);
  win::replace_view(r, 0x41800, {ninth, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::maybe_stop_live_backfill(r);
  expect("discovery finishes once every eligible resource has an association", r.live_backfill.load(), false);

  const auto partial_registry = std::make_unique<win::Registry>();
  auto& partial = *partial_registry;
  partial.profile = &profiles::IniA380;
  partial.live_backfill = true;
  for (unsigned i = 0; i < 2; ++i) {
    seed_observed_display(partial, items[i]);
    win::replace_view(partial, 0x42000 + 32 * i, {items[i], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::maybe_stop_live_backfill(partial);
  expect("partial two-resource ini group keeps attachment enabled", partial.live_backfill.load(), true);
  win::clear_views(partial);
  win::clear_views(r);
}

void recovered_view_case() {
  auto& r = win::registry();
  clear_fixture(r);
  r.profile = &profiles::IniA380;
  const auto item = display(0);
  seed_observed_display(r, item);
  win::List list;
  list.native = list_address(0);
  constexpr SIZE_T Handle = 0x50000;
  // Only a CPU descriptor handle is visible after late attach. Its native view
  // could be UNORM or sRGB; neither can be inferred from the typeless resource.
  r.live_bind.note(list.native, item->native, item->id);
  win::bind_live_rtv(r, list, Handle);
  expect("recovered binding retains the exact resource", list.targets[0].resource == item, true);
  expect("recovered binding retains the actual CPU handle", list.targets[0].rtv, Handle);
  expect("application view format remains unknown", list.targets[0].format, DXGI_FORMAT_UNKNOWN);
  expect("view records recovered provenance", list.targets[0].recovered, true);
  unsigned typed_refs = 0;
  for (auto count : item->typed_rtv_refs)
    typed_refs += count;
  expect("recovery never invents typed application-view proof", typed_refs, 0);
  list.targets = {};
  r.live_bind.note(list.native, item->native, item->id + 1);
  win::bind_live_rtv(r, list, Handle + 32);
  expect("stale resource incarnation cannot recover an RTV", list.targets[0].resource != nullptr, false);
  item->alive = false;
  r.live_bind.note(list.native, item->native, item->id);
  win::bind_live_rtv(r, list, Handle + 64);
  expect("retired resource cannot recover an RTV", list.targets[0].resource != nullptr, false);
  clear_fixture(r);
}

void rt_exit_case() {
  auto& r = win::registry();
  clear_fixture(r);
  r.profile = &profiles::IniA380;
  const auto item = display(0);
  seed_observed_display(r, item);
  const auto native = list_address(0);
  win::consider_live_resource(native, item->native, taxi_camera::source_state::Model::legacy_rt);
  win::consider_live_resource(native, item->native, taxi_camera::source_state::Model::unknown);
  expect("RT exit invalidates a prior association hint", r.live_bind.take(native) == nullptr, true);
  win::consider_live_resource(native, item->native, taxi_camera::source_state::Model::unknown);
  expect("RT exit alone cannot create a binding hint", r.live_bind.take(native) == nullptr, true);
  win::consider_live_resource(native, item->native, taxi_camera::source_state::Model::enhanced_rt);
  expect("fresh enhanced RT entry can recover a binding hint", r.live_bind.take(native) == item->native, true);
  clear_fixture(r);
}

void reconnect_discovery_case() {
  auto& r = win::registry();
  clear_fixture(r);
  r.profile = &profiles::IniA380;
  const auto first = display(0), second = display(1);
  seed_observed_display(r, first);
  seed_observed_display(r, second);
  first->draws = 500;
  second->draws = 900;
  win::replace_view(r, 0x60000, {first, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0x60000});
  win::replace_view(r, 0x60020, {second, DXGI_FORMAT_UNKNOWN, 0, 0x60020, true});
  r.routes.select_explicit({first->id, second->id});
  r.live_backfill = false;
  r.live_bind.note(list_address(0), second->native, second->id);
  r.backfill_started_ms = r.backfill_inventory_ms = 100;
  win::set_aircraft_profile(profiles::IniA380.id);
  expect("same-profile reconnect clears prior side assignments",
         win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{}, true);
  expect("same-profile reconnect retains exact native incarnations",
         r.resources[first->native] == first && r.resources[second->native] == second, true);
  expect("same-profile reconnect starts a fresh activity baseline", first->draws.load() + second->draws.load(), 0);
  expect("same-profile reconnect retains creation-proven RTV evidence", r.rtvs.count(0x60000), 1);
  expect("same-profile reconnect discards previous recovered associations", r.rtvs.count(0x60020), 0);
  expect("same-profile reconnect retains actual typed RTV references", first->typed_rtv_refs[0], 1);
  expect("same-profile reconnect clears stale binding hints", r.live_bind.take(list_address(0)) == nullptr, true);
  expect("same-profile reconnect reopens incomplete discovery", r.live_backfill.load(), true);
  expect("same-profile reconnect restarts discovery time budgets", r.backfill_started_ms || r.backfill_inventory_ms, false);
  // A typed alias for every candidate must not hide the original opaque RTVs
  // that reconnect deliberately discarded.
  for (unsigned i = 1; i < 8; ++i) {
    const auto item = i == 1 ? second : display(i);
    if (i != 1)
      seed_observed_display(r, item);
    win::replace_view(r, 0x61000 + i * 32, {item, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0x61000 + i * 32});
  }
  win::set_aircraft_profile(profiles::IniA380.id);
  expect("complete typed aliases cannot suppress reconnect's rescan", r.live_backfill.load(), true);
  win::List list;
  list.native = list_address(0);
  win::consider_live_resource(list.native, second->native, taxi_camera::source_state::Model::legacy_rt);
  win::bind_live_rtv(r, list, 0x60020);
  expect("reconnect recovers the original handle alongside its typed alias", r.rtvs.count(0x60020), 1);
  expect("recovered original retains its exact resource", list.targets[0].resource == second, true);
  clear_fixture(r);
}

void a350_named_discovery_case() {
  // The powered A350 V2's six 1638x1024 5-mip UNORM DU panel textures:
  // draw activity alone never routes; the DU textures their panel marks
  // name do, an explicit correction wins, and a full reset clears them.
  constexpr std::array<std::uint64_t, 6> ids{43, 44, 46, 75, 45, 47};
  auto& r = win::registry();
  for (const auto* profile : {&profiles::A359, &profiles::A35K}) {
    clear_fixture(r);
    win::set_aircraft_profile(profile->id);
    std::array<std::shared_ptr<win::Resource>, 6> items{};
    for (unsigned i = 0; i < items.size(); ++i) {
      items[i] = display(i);
      items[i]->id = ids[i];
      items[i]->desc.Width = profile->width;
      items[i]->desc.Height = profile->height;
      items[i]->desc.MipLevels = 5;
      items[i]->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      items[i]->draws = items[i]->submission_activity = 1000 * (i + 1);
      seed_observed_display(r, items[i]);
    }
    win::discover_pfds(1000);
    expect("busy A350 displays are not routed without their names",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{}, true);
    win::set_named_targets({47, 45, 0});
    win::discover_pfds(2000);
    expect("the A350 EFIS textures named by their marks are routed",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{47, 45}, true);
    expect("routing publishes the EFIS identities", r.selected_resources[0] == items[5] && r.selected_resources[1] == items[4], true);
    expect("all six candidates remain available for manual selection", win::pfd_inventory().size(), 6);
    expect("explicit A350 side correction remains available", win::assign_targets(45, 47), true);
    win::discover_pfds(3000);
    expect("named routing preserves an explicit A350 side correction",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{45, 47}, true);
    win::reset_display_session();
    win::set_aircraft_profile(profile->id);
    expect("full reset removes old assignment", win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{}, true);
    win::set_named_targets({47, 45, 0});
    win::discover_pfds(4000);
    expect("named routing recovers after a full flight reset",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{47, 45}, true);
    win::reset_display_session();
    win::set_aircraft_profile(profile->id);
    win::set_named_targets({47, 0, 0});
    win::discover_pfds(5000);
    expect("a live named A350 side adopts while its partner is temporarily missing",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{47, 0}, true);
    win::set_named_targets({47, 45, 0});
    win::discover_pfds(6000);
    expect("the missing partner adopts once its mark returns",
           win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{47, 45}, true);
  }
  clear_fixture(r);
}

void incomplete_backfill_outlives_admit_budget() {
  auto& r = win::registry();
  clear_fixture(r);
  r.live_backfill = true;
  r.backfill_started_ms = 1000;
  win::service_live_backfill(1000 + win::LiveBackfillAdmitMs, 0);
  expect("empty inventory keeps attachment after the admit budget", r.live_backfill.load(), true);

  r.profile = &profiles::A359;
  for (unsigned i = 0; i < 3; ++i) {
    auto item = display(i);
    item->id = 100 + i;
    item->desc.Width = profiles::A359.width;
    item->desc.Height = profiles::A359.height;
    item->desc.MipLevels = 5;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, item);
    win::replace_view(r, 0x50000 + 32 * i, {item, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::maybe_stop_live_backfill(r);
  expect("partial three-panel five-mip A350 V2 set does not end attachment", r.live_backfill.load(), true);
  win::service_live_backfill(1000 + win::LiveBackfillAdmitMs * 4, 3);
  expect("partial five-mip A350 V2 views do not end attachment after admit budget", r.live_backfill.load(), true);

  for (unsigned i = 3; i < 6; ++i) {
    auto item = display(i);
    item->id = 100 + i;
    item->desc.Width = profiles::A359.width;
    item->desc.Height = profiles::A359.height;
    item->desc.MipLevels = 1;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    seed_observed_display(r, item);
    expect("one-mip typeless A350 texture is not a display item", win::display_item(r, *item), false);
  }
  expect("one-mip typeless A350 textures are not admitted", win::live_display_resources(r), 3);
  win::maybe_stop_live_backfill(r);
  expect("one-mip typeless A350 textures cannot finish backfill", r.live_backfill.load(), true);

  for (unsigned i = 3; i < 6; ++i) {
    auto item = display(i);
    item->id = 200 + i;
    item->desc.Width = profiles::A359.width;
    item->desc.Height = profiles::A359.height;
    item->desc.MipLevels = 5;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, item);
  }
  r.backfill_inventory_ms = 0;
  r.backfill_full_window = true;
  constexpr std::uint64_t Ready = 20000;
  win::service_live_backfill(Ready, 6);
  expect("complete A350 V2 five-mip UNORM group keeps the association window", r.live_backfill.load(), true);
  win::service_live_backfill(Ready + win::LiveBackfillAssociateMs, 6);
  expect("complete A350 V2 group ends at the association deadline", r.live_backfill.load(), false);

  // If unused DUs stay idle on late attach, resolving the active named displays
  // still closes backfill once every live display has its RTV.
  clear_fixture(r);
  r.profile = &profiles::A359;
  r.live_backfill = true;
  r.backfill_full_window = false;
  for (unsigned i = 0; i < 2; ++i) {
    auto item = display(i);
    item->id = 300 + i;
    item->desc.Width = profiles::A359.width;
    item->desc.Height = profiles::A359.height;
    item->desc.MipLevels = 5;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, item);
    win::replace_view(r, 0x51000 + 32 * i, {item, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::set_named_targets({300, 301, 0});
  win::maybe_stop_live_backfill(r);
  expect("resolved named A350 V2 displays complete backfill without all six DUs", r.live_backfill.load(), false);
  clear_fixture(r);
}

void every_profile_set_keeps_attachment() {
  auto& r = win::registry();
  clear_fixture(r);
  const auto unseen = resource_address(40);
  win::consider_live_resource(list_address(0), unseen, taxi_camera::source_state::Model::legacy_rt);
  win::consider_live_copy(unseen);
  expect("undescribed pointer is not cached", r.seen_resources.contains(unseen), false);

  r.profile = &profiles::A380;
  r.live_backfill = true;
  r.backfill_full_window = true;
  for (unsigned i = 0; i < 2; ++i) {
    auto item = display(i);
    item->desc.MipLevels = profiles::A380.mips;
    item->desc.Format = static_cast<DXGI_FORMAT>(profiles::A380.formats[0]);
    seed_observed_display(r, item);
    if (i == 0) {
      win::service_live_backfill(1000, 1);
      expect("one FlyByWire display does not end attachment", r.live_backfill.load(), true);
    }
  }
  r.backfill_inventory_ms = 0;
  constexpr std::uint64_t FbwReady = 30000;
  win::service_live_backfill(FbwReady, 2);
  expect("FlyByWire pair keeps the association window", r.live_backfill.load(), true);
  win::service_live_backfill(FbwReady + win::LiveBackfillAssociateMs, 2);
  expect("FlyByWire pair ends at the association deadline", r.live_backfill.load(), false);

  clear_fixture(r);
  r.profile = &profiles::IniA380;
  r.live_backfill = true;
  r.backfill_full_window = true;
  r.backfill_started_ms = 1000;
  for (unsigned i = 0; i < 8; ++i) {
    auto item = display(i);
    item->desc.MipLevels = 1;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, item);
  }
  win::service_live_backfill(1000 + win::LiveBackfillAdmitMs * 4, 8);
  expect("one-mip ini A380 auxiliaries do not end attachment", r.live_backfill.load(), true);
  for (unsigned i = 8; i < 16; ++i) {
    auto item = display(i);
    item->desc.MipLevels = 1;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    seed_observed_display(r, item);
  }
  r.backfill_inventory_ms = 0;
  constexpr std::uint64_t IniReady = 40000;
  win::service_live_backfill(IniReady, 16);
  expect("eight ini typeless displays keep the association window", r.live_backfill.load(), true);
  win::service_live_backfill(IniReady + win::LiveBackfillAssociateMs, 16);
  expect("eight ini typeless displays end at the association deadline", r.live_backfill.load(), false);
  clear_fixture(r);
}

void ini_explicit_discovery_case() {
  auto& r = win::registry();
  clear_fixture(r);
  win::set_aircraft_profile(profiles::IniA380.id);
  for (unsigned i = 0; i < 8; ++i) {
    const auto item = display(i);
    item->id = 163 + i;
    seed_observed_display(r, item);
  }
  std::uint64_t now = 1000;
  win::set_named_targets({170, 168, 0});
  win::discover_pfds(now);
  expect("the ini group's named PFDs are routed", win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{170, 168},
         true);
  for (const auto selection : {std::array<std::uint64_t, 2>{164, 0}, std::array<std::uint64_t, 2>{0, 166}}) {
    expect("accept explicit ini side outside the automatic pair", win::assign_targets(selection[0], selection[1]), true);
    win::set_calibration(selection[0] ? 1 : 2, 4096);
    for (unsigned pass = 0; pass < 4; ++pass) {
      now += 1000;
      win::discover_pfds(now);
      expect("named routing preserves the explicit side",
             win::target_ids()[selection[0] ? 0 : 1] == (selection[0] ? selection[0] : selection[1]), true);
    }
    const unsigned side = selection[0] ? 0 : 1;
    expect("published calibration identity remains the user's selected resource", r.selected_ids[side].load(), selection[side]);
  }
  // An explicit choice remains explicit even when it equals an old automatic
  // ID. Changing the ranked pair must not reinterpret that manual anchor.
  expect("select previously automatic left ID explicitly", win::assign_targets(170, 0), true);
  auto removed = r.resources.find(resource_address(0));
  removed->second->alive = false;
  const auto replacement = display(8);
  replacement->id = 171;
  seed_observed_display(r, replacement);
  now += 1000;
  win::discover_pfds(now);
  expect("changed allocation ranks preserve a same-ID explicit anchor", win::target_ids()[0], 170);

  clear_fixture(r);
}
void recovered_output_encoding_case() {
  auto& r = win::registry();
  clear_fixture(r);
  const auto item = display(0);
  seed_observed_display(r, item);
  win::View recovered{item, DXGI_FORMAT_UNKNOWN, 0, 0};
  recovered.recovered = true;
  expect("typeless recovered encoding defaults to UNORM without typed proof", static_cast<unsigned>(win::output_format(recovered)),
         static_cast<unsigned>(DXGI_FORMAT_R8G8B8A8_UNORM));
  // Account a live application sRGB RTV the same way OM bind does.
  win::replace_view(r, 0x70000, {item, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0, 0x70000});
  expect("sRGB application RTV is remembered on the typeless resource", item->typed_rtv_refs[1], 1);
  expect("recovered encoding follows the sole observed sRGB RTV", static_cast<unsigned>(win::output_format(recovered)),
         static_cast<unsigned>(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
  win::replace_view(r, 0x70020, {item, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0x70020});
  expect("UNORM+sRGB conflict refuses a recovered encoding guess", static_cast<unsigned>(win::output_format(recovered)),
         static_cast<unsigned>(DXGI_FORMAT_UNKNOWN));
  clear_fixture(r);
}

// The window's seen set holds a flight load's worth of distinct resources. At
// 1024 slots it filled early and every later copy repeated the classification.
void seen_set_capacity_case() {
  using Seen = win::Registry::SeenResources;
  const auto seen = std::make_unique<Seen>();
  const auto pointer = [](std::uintptr_t base, std::uintptr_t stride, unsigned i) {
    return reinterpret_cast<ID3D12Resource*>(base + stride * i);
  };
  // Heap neighbours 64 bytes apart, and objects 64 KiB apart, whose low 16
  // address bits are equal.
  unsigned remembered = 0, found = 0, filter_range = 0;
  for (unsigned i = 0; i < 24576; ++i)
    remembered += seen->remember(pointer(0x20000000, 0x40, i));
  for (unsigned i = 0; i < 8192; ++i)
    remembered += seen->remember(pointer(0x400000000, 0x10000, i));
  for (unsigned i = 0; i < 24576; ++i)
    found += seen->contains(pointer(0x20000000, 0x40, i));
  for (unsigned i = 0; i < 8192; ++i)
    found += seen->contains(pointer(0x400000000, 0x10000, i));
  expect("seen set remembers 32768 distinct heap and strided resources", remembered, 32768);
  expect("seen set finds every remembered resource", found, 32768);
  expect("seen set does not report an unseen resource", seen->contains(pointer(0x20000000, 0x40, 24576)), false);
  for (unsigned i = 0; i < 4096; ++i) {
    auto x = static_cast<std::uint64_t>(0x20000000 + 0x40 * i);
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    const auto [b1, b2] = win::Registry::display_filter_bits(pointer(0x20000000, 0x40, i));
    filter_range += b1 == (static_cast<unsigned>(x) & 16383) && b2 == (static_cast<unsigned>(x >> 14) & 16383);
  }
  expect("display filter bits use two 14-bit SplitMix64 hashes", filter_range, 4096);

  // A full probe run is reported, and that pointer is classified again later.
  const auto colliding = std::make_unique<Seen>();
  std::array<ID3D12Resource*, Seen::Probes + 1> run{};
  unsigned collected = 0;
  const auto target = Seen::slot(pointer(0x30000000, 0x40, 0));
  for (unsigned i = 0; collected < run.size() && i < (Seen::Capacity << 6); ++i)
    if (Seen::slot(pointer(0x30000000, 0x40, i)) == target)
      run[collected++] = pointer(0x30000000, 0x40, i);
  expect("fixture found a full probe run", collected, run.size());
  unsigned accepted = 0;
  for (unsigned i = 0; i < Seen::Probes; ++i)
    accepted += colliding->remember(run[i]);
  expect("one probe run holds Probes resources", accepted, Seen::Probes);
  expect("a resource past a full probe run is refused", colliding->remember(run[Seen::Probes]), false);
  expect("a refused resource stays unknown", colliding->contains(run[Seen::Probes]), false);
  // Forgetting one keeps later members of its run reachable; it can return.
  colliding->forget(run[0]);
  expect("forgotten resource is unknown", colliding->contains(run[0]), false);
  expect("forgetting keeps the rest of the run", colliding->contains(run[Seen::Probes - 1]), true);
  expect("a forgotten slot is not reused", colliding->remember(run[Seen::Probes]), false);
  colliding->forget(run[Seen::Probes - 1]);
  colliding->forget(run[Seen::Probes]);
  expect("forgetting an absent resource changes nothing", colliding->contains(run[1]), true);
  const auto other = std::make_unique<Seen>();
  other->remember(run[0]);
  other->remember(run[1]);
  other->forget(run[0]);
  expect("a forgotten resource can be remembered again", other->remember(run[0]) && other->contains(run[0]), true);
  expect("its neighbour stays known", other->contains(run[1]), true);
}

// Registered resources need no classification; anything else still gets the
// full one, every time until it is described.
void known_resource_case() {
  auto& r = win::registry();
  clear_fixture(r);
  const bool was_ready = r.ready;
  r.ready = true;
  r.profile = &profiles::IniA380;
  const auto classifications = [&] { return r.backfill_classifications.load(); };
  const auto registered = display(0);
  registered->display_shape = registered->display_shape || win::display_shaped(registered->desc);  // As admission decides it.
  r.resources[registered->native] = registered;
  r.resource_index.assign(registered->native, registered);
  win::remember_backfill_display(r, registered->native);
  auto before = classifications();
  win::consider_live_copy(registered->native);
  expect("registered copy source needs no classification", classifications() - before, 0);
  expect("registered copy source is remembered", r.seen_resources.contains(registered->native), true);
  const auto second = display(1);
  second->display_shape = second->display_shape || win::display_shaped(second->desc);  // As admission decides it.
  r.resources[second->native] = second;
  r.resource_index.assign(second->native, second);
  win::remember_backfill_display(r, second->native);
  const auto list = list_address(0);
  before = classifications();
  win::consider_live_resource(list, second->native, taxi_camera::source_state::Model::legacy_rt);
  expect("registered RT entry needs no classification", classifications() - before, 0);
  expect("registered display RT entry still provides its bind hint", r.live_bind.take(list) == second->native, true);
  // An object the pointer checks reject: its first word is no vtable.
  std::array<void*, 4> object{};
  auto* unknown = reinterpret_cast<ID3D12Resource*>(object.data());
  const auto unclassified = r.backfill_unclassified.load();
  before = classifications();
  win::consider_live_copy(unknown);
  win::consider_live_copy(unknown);
  expect("an undescribed resource is classified on every use", classifications() - before, 2);
  expect("both classifications report the failure", r.backfill_unclassified.load() - unclassified, 2);
  expect("an undescribed resource is never remembered", r.seen_resources.contains(unknown), false);
  // A retired registry entry is not evidence.
  auto retired = display(2);
  retired->native = unknown;
  retired->alive = false;
  r.resource_index.assign(unknown, retired);
  before = classifications();
  win::consider_live_resource(list, unknown, taxi_camera::source_state::Model::legacy_rt);
  expect("a retired registry entry still takes the full classification", classifications() - before, 1);
  r.ready = false;
  const auto third = display(3);
  third->display_shape = third->display_shape || win::display_shaped(third->desc);  // As admission decides it.
  r.resources[third->native] = third;
  r.resource_index.assign(third->native, third);
  before = classifications();
  win::consider_live_copy(third->native);
  expect("before graphics are ready the registry index is not consulted", classifications() - before, 1);
  expect("and the resource stays unremembered", r.seen_resources.contains(third->native), false);
  const auto status = win::graphics_status();
  expect("status reports classifications", status.backfill_classifications, r.backfill_classifications.load());
  expect("status reports failed classifications", status.backfill_unclassified, r.backfill_unclassified.load());
  expect("status reports the open window", status.backfill_open, true);
  for (const auto& item : {registered, second, retired, third})
    r.resource_index.erase(item->native, item.get());
  r.ready = was_ready;
  clear_fixture(r);
}

// A placed-footprint copy location is a buffer and is never classified.
void placed_footprint_case() {
  auto& r = win::registry();
  clear_fixture(r);
  const bool was_ready = r.ready;
  r.ready = true;
  std::array<void*, 4> first{}, second{};
  D3D12_TEXTURE_COPY_LOCATION buffer{}, texture{};
  buffer.pResource = reinterpret_cast<ID3D12Resource*>(first.data());
  buffer.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  texture.pResource = reinterpret_cast<ID3D12Resource*>(second.data());
  texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  const auto list = list_address(9);
  auto before = r.backfill_classifications.load();
  win::copy_texture(nullptr, list, 1, &texture, 0, 0, 0, &buffer, nullptr, false);
  expect("an upload copy classifies only its texture", r.backfill_classifications.load() - before, 1);
  before = r.backfill_classifications.load();
  win::copy_texture(nullptr, list, 1, &buffer, 0, 0, 0, &texture, nullptr, false);
  expect("a readback copy classifies only its texture", r.backfill_classifications.load() - before, 1);
  auto other = texture;
  other.pResource = buffer.pResource;
  before = r.backfill_classifications.load();
  win::copy_texture(nullptr, list, 1, &texture, 0, 0, 0, &other, nullptr, false);
  expect("a texture-to-texture copy classifies both", r.backfill_classifications.load() - before, 2);
  r.live_backfill = false;
  before = r.backfill_classifications.load();
  win::copy_texture(nullptr, list, 1, &texture, 0, 0, 0, &other, nullptr, false);
  expect("a closed window classifies nothing", r.backfill_classifications.load() - before, 0);
  r.ready = was_ready;
  clear_fixture(r);
}

// A creation that misses the registry is learned on first use, so an earlier
// object the window remembered at the same address must not hide it.
struct FakeResource final : ID3D12Resource {
  D3D12_RESOURCE_DESC desc{};
  ULONG references = 1;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Resource))
      return E_NOINTERFACE;
    *out = static_cast<ID3D12Resource*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
  ULONG STDMETHODCALLTYPE Release() override { return --references; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetName(const WCHAR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** device) override {
    *device = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
  void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
#ifdef WIDL_EXPLICIT_AGGREGATE_RETURNS
  using ID3D12Resource::GetDesc;
  D3D12_RESOURCE_DESC* STDMETHODCALLTYPE GetDesc(D3D12_RESOURCE_DESC* result) override {
    *result = desc;
    return result;
  }
#else
  D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return desc; }
#endif
  D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
  HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }
};
void creation_miss_case() {
  auto& r = win::registry();
  clear_fixture(r);
  const bool was_ready = r.ready;
  auto* const old_device = r.device;
  int device_token{};
  auto* device = reinterpret_cast<ID3D12Device*>(&device_token);  // Compared by address only.
  r.ready = true;
  r.device = device;
  FakeResource created;
  created.desc = display(0)->desc;
  r.seen_resources.remember(&created);  // An earlier object the window classified at this address.
  std::atomic<bool> held{false}, release{false};
  std::thread holder([&] {
    const std::lock_guard lock(r.mutex);
    held = true;
    while (!release)
      std::this_thread::yield();
  });
  while (!held)
    std::this_thread::yield();
  const bool registered = win::observe_resource(device, &created, taxi_camera::source_state::Model::unknown, true);
  release = true;
  holder.join();
  expect("a creation that misses the registry is not registered", registered, false);
  expect("its address is forgotten for its first use", r.seen_resources.contains(&created), false);
  expect("the missed creation released its query reference", created.references, 1);
  expect("no registry entry was made", r.resources.count(&created), 0);
  r.device = old_device;
  r.ready = was_ready;
  clear_fixture(r);
}

void a350_door_camera_backfill_case() {
  auto& r = win::registry();
  clear_fixture(r);
  profiles::DisplayOverride door{};
  std::strcpy(door.textures[2], profiles::A359.door_lower_texture);
  const auto* a350 = profiles::publish_override(&profiles::A359, door, 2);
  expect("A350 V2 default door camera enables lower_any_panel", a350 && a350->sides == 3 && profiles::lower_any_panel(*a350), true);
  win::set_aircraft_profile(profiles::A359.id);
  win::set_panel_discovery(true, false);
  expect("panel discovery stays on for lower_any_panel", win::panel_discovery(), true);
  expect("live backfill starts open after profile switch", r.live_backfill.load(), true);
  std::array<std::shared_ptr<win::Resource>, 6> items{};
  for (unsigned i = 0; i < items.size(); ++i) {
    items[i] = display(i);
    items[i]->id = 400 + i;
    items[i]->desc.Width = profiles::A359.width;
    items[i]->desc.Height = profiles::A359.height;
    items[i]->desc.MipLevels = 5;
    items[i]->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, items[i]);
    win::replace_view(r, 0x72000 + 32 * i, {items[i], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::service_live_backfill(1000, 6);
  expect("A350 V2 with door camera keeps its bounded association window", r.live_backfill.load(), true);
  win::service_live_backfill(1000 + win::LiveBackfillAssociateMs, 6);
  expect("A350 V2 with door camera closes live_backfill once ready", r.live_backfill.load(), false);
  expect("panel discovery stays on after backfill closes so recreated panels still admit", win::panel_discovery(), true);

  // Named-set early close (backfill_full_window == false) requires all 3 sides.
  clear_fixture(r);
  r.profile = a350;
  win::set_panel_discovery(true, false);
  r.backfill_full_window = false;
  r.live_backfill = true;
  for (unsigned i = 0; i < 3; ++i) {
    items[i] = display(i);
    items[i]->id = 420 + i;
    items[i]->desc.Width = profiles::A359.width;
    items[i]->desc.Height = profiles::A359.height;
    items[i]->desc.MipLevels = 5;
    items[i]->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, items[i]);
    win::replace_view(r, 0x73000 + 32 * i, {items[i], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::set_named_targets({420, 421, 0});
  expect("two named sides do not close a 3-side A350 V2 profile", r.live_backfill.load(), true);
  win::set_named_targets({420, 421, 422});
  expect("all three named A350 V2 sides close live_backfill", r.live_backfill.load(), false);

  // A350 V2 with a different-shape side-2 texture: display_set_ready must not count it toward 6 profile displays,
  // and named_set_ready must reject it on a pilot side while accepting it on side 2 before discover_pfds routes it.
  clear_fixture(r);
  r.profile = a350;
  win::set_panel_discovery(true, false);
  r.backfill_full_window = false;
  r.live_backfill = true;
  for (unsigned i = 0; i < 5; ++i) {
    items[i] = display(i);
    items[i]->id = 430 + i;
    items[i]->desc.Width = profiles::A359.width;
    items[i]->desc.Height = profiles::A359.height;
    items[i]->desc.MipLevels = 5;
    items[i]->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, items[i]);
    win::replace_view(r, 0x73100 + 32 * i, {items[i], DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  auto fap = display(5);
  fap->id = 435;
  fap->desc.Width = 2048;
  fap->desc.Height = 1744;
  fap->desc.MipLevels = 5;
  fap->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  r.seen_resources.remember(fap->native);
  fap->display_shape = win::display_shaped(fap->desc);
  r.resources[fap->native] = fap;
  win::replace_view(r, 0x731a0, {fap, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  expect("2048x1744 panel is not an A350 display shape",
         profiles::matches_display(*a350, 2048, 1744, 5, DXGI_FORMAT_R8G8B8A8_UNORM), false);
  expect("2048x1744 panel is a valid panel texture shape",
         profiles::panel_texture_shape(2048, 1744, 5, DXGI_FORMAT_R8G8B8A8_UNORM), true);

  win::set_named_targets({430, 0, 435});
  win::discover_pfds(1000);
  expect("A350 routes named different-shape panel to side 2", win::target_ids()[2], fap->id);
  expect("routed/named different-shape panel is a display_item", win::display_item(r, *fap), true);
  expect("five A350 displays plus a named/routed different-shape lower panel do not satisfy display_set_ready",
         win::display_set_ready(r, 6, DXGI_FORMAT_R8G8B8A8_UNORM, 5), false);
  expect("five A350 displays plus an incomplete named set with lower panel do not satisfy backfill_resources_ready",
         win::backfill_resources_ready(r), false);
  expect("A350 live_backfill stays open with only five profile displays and an incomplete named set",
         r.live_backfill.load(), true);

  r.routes.reset();
  win::set_named_targets({435, 431, 430});
  expect("A350 named_set_ready rejects a different-shape panel on a pilot side", win::named_set_ready(r), false);
  expect("A350 live_backfill stays open when a pilot side names a different-shape panel", r.live_backfill.load(), true);

  win::set_named_targets({430, 431, 435});
  expect("A350 named_set_ready accepts a different-shape lower panel before routing", win::named_set_ready(r), true);
  expect("A350 backfill_resources_ready accepts a complete named set with a different-shape lower panel",
         win::backfill_resources_ready(r), true);
  expect("A350 live_backfill closes once all three named sides including a different-shape lower panel have RTVs",
         r.live_backfill.load(), false);
  profiles::publish_override(&profiles::A359, {});
  clear_fixture(r);
}

void a380_different_shape_lower_panel_case() {
  auto& r = win::registry();
  clear_fixture(r);
  profiles::DisplayOverride door{};
  std::strcpy(door.textures[2], "@mfd");
  const auto* a380 = profiles::publish_override(&profiles::A380, door, 2);
  expect("A380X with placed lower panel enables lower_any_panel", a380 && a380->sides == 3 && profiles::lower_any_panel(*a380), true);
  win::set_aircraft_profile(profiles::A380.id);
  win::set_panel_discovery(true, false);

  auto make_panel = [](unsigned index, std::uint64_t id, unsigned width, unsigned height) {
    auto item = display(index);
    item->id = id;
    item->desc.Width = width;
    item->desc.Height = height;
    item->desc.MipLevels = 5;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    return item;
  };
  const auto pfd0 = make_panel(0, 501, 768, 1024);
  const auto pfd1 = make_panel(1, 502, 768, 1024);
  const auto mfd = make_panel(2, 503, 1646, 1024);
  expect("1646x1024 MFD is admitted while panel discovery is on", win::relevant(mfd->desc) && win::display_shaped(mfd->desc), true);
  expect("1646x1024 MFD is not a catalog display shape", win::catalog_display(mfd->desc), false);

  // Seed one PFD and the MFD (without backfill_displays for the MFD, matching observe_resource).
  seed_observed_display(r, pfd0);
  win::replace_view(r, 0x74000, {pfd0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  r.seen_resources.remember(mfd->native);
  mfd->display_shape = win::display_shaped(mfd->desc);
  r.resources[mfd->native] = mfd;
  expect("1646x1024 MFD does not satisfy A380 two-PFD readiness",
         win::display_set_ready(r, 2, DXGI_FORMAT_R8G8B8A8_UNORM, 5) || win::backfill_resources_ready(r), false);

  // plan_display_submission records submission_activity for tracked non-profile panel textures
  // so mark scan pictures them, without counting them as profile display exits.
  {
    const bool was_ready = r.ready;
    const bool was_verified = r.close_forward_verified;
    const auto old_floor = r.session_recording_floor.load();
    r.ready = true;
    r.close_forward_verified = true;
    r.session_recording_floor = 0;
    auto list = std::make_shared<win::List>();
    list->native = list_address(20);
    list->id = 900;
    list->observation_epoch = 2;
    list->closed_recording = 1;
    list->submission_proof.reset(1, true);
    list->submission_proof.observe_legacy({reinterpret_cast<std::uint64_t>(mfd->native), mfd->id}, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 0);
    list->submission_proof.close(1, true);
    r.lists[list->native] = list;
    ID3D12CommandList* cmd = list->native;
    taxi_camera::SceneCaptureManager::DisplaySubmissionPlan plan{};
    const auto no_exit_before = r.queue_outcomes[static_cast<unsigned>(win::DisplaySubmissionOutcome::no_display_exit)].load();
    win::plan_display_submission(nullptr, nullptr, 1, &cmd, plan);
    expect("non-profile display_shape panel gets submission activity for mark scan", mfd->submission_activity.load(), 1);
    expect("non-profile panel does not count as a profile display exit",
           r.queue_outcomes[static_cast<unsigned>(win::DisplaySubmissionOutcome::no_display_exit)].load() - no_exit_before, 1);
    r.lists.erase(list->native);
    r.session_recording_floor = old_floor;
    r.close_forward_verified = was_verified;
    r.ready = was_ready;
  }

  // Pilot sides (0 and 1) must still reject a different-shape panel.
  win::set_named_targets({mfd->id, 0, 0});
  win::discover_pfds(1000);
  expect("pilot side 0 rejects a different-shape panel", win::target_ids()[0], 0);

  // Seed second PFD + RTV and let backfill close before the MFD's mark resolves.
  seed_observed_display(r, pfd1);
  win::replace_view(r, 0x74020, {pfd1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  r.backfill_inventory_ms = 0;
  win::service_live_backfill(10000, 2);
  win::service_live_backfill(10000 + win::LiveBackfillAssociateMs, 2);
  expect("A380X backfill closes once its PFDs are ready", r.live_backfill.load(), false);

  // Late-resolved different-shape lower panel: joins backfill_displays, rearms once to recover its RTV, and is adopted on side 2.
  win::set_named_targets({pfd0->id, pfd1->id, mfd->id});
  expect("naming a late lower panel without an RTV rearms live_backfill once", r.live_backfill.load(), true);
  expect("naming a different-shape lower panel adds it to backfill_displays", win::is_backfill_display(r, mfd->native), true);
  win::discover_pfds(20000);
  expect("discover_pfds adopts the different-shape lower panel on side 2",
         win::target_ids() == std::array<std::uint64_t, taxi_camera::MaxDisplaySides>{pfd0->id, pfd1->id, mfd->id}, true);
  win::List list;
  list.native = list_address(21);
  win::consider_live_resource(list.native, mfd->native, taxi_camera::source_state::Model::legacy_rt);
  win::bind_live_rtv(r, list, 0x74040);
  expect("late different-shape lower panel recovers its RTV", list.targets[0].resource == mfd, true);
  expect("all three A380X displays have distinct RTVs", win::live_display_rtvs(r), 3);
  win::service_live_backfill(30000, 2);
  win::service_live_backfill(30000 + win::LiveBackfillAssociateMs, 2);
  expect("live_backfill closes again after lower panel RTV recovery", r.live_backfill.load(), false);

  // Identical repeated set_named_targets must not rearm.
  win::set_named_targets({pfd0->id, pfd1->id, mfd->id});
  expect("repeated identical set_named_targets does not rearm live_backfill", r.live_backfill.load(), false);

  // A replacement different-shape lower panel that already has a creation-proven RTV does not rearm.
  const auto mfd2 = make_panel(3, 504, 1646, 1024);
  r.seen_resources.remember(mfd2->native);
  mfd2->display_shape = win::display_shaped(mfd2->desc);
  r.resources[mfd2->native] = mfd2;
  win::replace_view(r, 0x74060, {mfd2, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::set_named_targets({pfd0->id, pfd1->id, mfd2->id});
  expect("replacement lower panel with known RTV does not rearm live_backfill", r.live_backfill.load(), false);

  // Readiness with only one profile PFD plus a named and routed different-shape lower panel must stay false.
  clear_fixture(r);
  win::set_aircraft_profile(profiles::A380.id);
  win::set_panel_discovery(true, false);
  const auto sole_pfd = make_panel(0, 511, 768, 1024);
  const auto placed_mfd = make_panel(1, 512, 1646, 1024);
  seed_observed_display(r, sole_pfd);
  win::replace_view(r, 0x74100, {sole_pfd, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  r.seen_resources.remember(placed_mfd->native);
  placed_mfd->display_shape = win::display_shaped(placed_mfd->desc);
  r.resources[placed_mfd->native] = placed_mfd;
  win::replace_view(r, 0x74120, {placed_mfd, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::set_named_targets({sole_pfd->id, 0, placed_mfd->id});
  win::discover_pfds(1000);
  expect("discover_pfds routes the named MFD to side 2 with only one PFD seeded", win::target_ids()[2], placed_mfd->id);
  expect("named and routed different-shape MFD counts as a display_item", win::display_item(r, *placed_mfd), true);
  expect("one PFD plus a named/routed different-shape MFD does not satisfy A380 display_set_ready",
         win::display_set_ready(r, 2, DXGI_FORMAT_R8G8B8A8_UNORM, 5), false);
  expect("one PFD plus a named/routed different-shape MFD does not satisfy backfill_resources_ready",
         win::backfill_resources_ready(r), false);
  win::service_live_backfill(10000, 2);
  win::service_live_backfill(10000 + win::LiveBackfillAssociateMs, 2);
  expect("A380X keeps live_backfill open while second PFD is missing despite named/routed MFD", r.live_backfill.load(), true);

  profiles::publish_override(&profiles::A380, {});
  clear_fixture(r);
}

void panel_setup_and_discovered_backfill_case() {
  auto& r = win::registry();
  clear_fixture(r);
  // Part A: Opening and closing Displays (panel_setup) on A350 V2 when panel_discovery_on is already true.
  profiles::DisplayOverride door{};
  std::strcpy(door.textures[2], profiles::A359.door_lower_texture);
  profiles::publish_override(&profiles::A359, door, 2);
  win::set_aircraft_profile(profiles::A359.id);
  win::set_panel_discovery(true, false);
  for (unsigned i = 0; i < 6; ++i) {
    auto item = display(i);
    item->id = 600 + i;
    item->desc.Width = profiles::A359.width;
    item->desc.Height = profiles::A359.height;
    item->desc.MipLevels = 5;
    item->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    seed_observed_display(r, item);
    win::replace_view(r, 0x75000 + 32 * i, {item, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  }
  win::service_live_backfill(1000, 6);
  win::service_live_backfill(1000 + win::LiveBackfillAssociateMs, 6);
  expect("A350 V2 starts with closed live_backfill before Displays opens", r.live_backfill.load(), false);

  win::set_panel_discovery(true, true);
  expect("opening Displays rearms live_backfill even when panel_discovery is already on", r.live_backfill.load(), true);
  win::service_live_backfill(20000, 6);
  win::service_live_backfill(120000, 6);
  expect("live_backfill stays open while Displays is open", r.live_backfill.load(), true);

  win::set_panel_discovery(true, false);
  win::service_live_backfill(130000, 6);
  win::service_live_backfill(130000 + win::LiveBackfillAssociateMs, 6);
  expect("closing Displays lets live_backfill close again", r.live_backfill.load(), false);
  expect("closing Displays keeps panel_discovery on for lower_any_panel", win::panel_discovery(), true);
  profiles::publish_override(&profiles::A359, {});

  // Part B: Backfill hold overrides an otherwise-ready display set, unmatched aircraft (null profile)
  // keeps backfill open, and a set-up (DiscoveredProfileId) aircraft closes once named_set_ready.
  clear_fixture(r);
  for (unsigned i = 0; i < 2; ++i) {
    auto pfd = display(i);
    pfd->id = 650 + i;
    pfd->desc.Width = profiles::A380.width;
    pfd->desc.Height = profiles::A380.height;
    pfd->desc.MipLevels = profiles::A380.mips;
    pfd->desc.Format = static_cast<DXGI_FORMAT>(profiles::A380.formats[0]);
    seed_observed_display(r, pfd);
    win::replace_view(r, 0x75800 + 32 * i, {pfd, pfd->desc.Format, 0, 0});
  }
  expect("seeded A380 PFDs are ready before the backfill hold is set", win::backfill_resources_ready(r), true);
  win::set_panel_discovery(true, true);
  expect("backfill hold suppresses backfill_resources_ready even with ready PFDs", win::backfill_resources_ready(r), false);
  win::service_live_backfill(1000, 2);
  win::service_live_backfill(1000 + win::LiveBackfillAssociateMs * 4, 2);
  expect("backfill hold keeps live_backfill open indefinitely despite ready PFDs", r.live_backfill.load(), true);

  clear_fixture(r);
  r.profile = nullptr;
  win::set_panel_discovery(true, true);
  expect("unmatched aircraft with null profile holds backfill_resources_ready false", win::backfill_resources_ready(r), false);
  win::service_live_backfill(1000, 0);
  win::service_live_backfill(1000 + win::LiveBackfillAssociateMs * 4, 0);
  expect("unmatched aircraft with null profile keeps live_backfill open indefinitely", r.live_backfill.load(), true);

  profiles::DiscoveredLayout layout{};
  std::strcpy(layout.key, "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_CFM_SL");
  layout.sides = 2;
  std::strcpy(layout.textures[0], "@pfd_capt");
  std::strcpy(layout.textures[1], "@pfd_fo");
  layout.shapes[0] = layout.shapes[1] = {768, 768, 5};
  const auto* discovered = profiles::publish_discovered(layout);
  expect("discovered layout publishes", discovered != nullptr, true);
  win::set_aircraft_profile(profiles::DiscoveredProfileId);
  win::set_panel_discovery(true, false);
  expect("set-up aircraft keeps live_backfill open before named targets resolve", win::backfill_resources_ready(r), false);
  win::service_live_backfill(50000, 0);
  win::service_live_backfill(50000 + win::LiveBackfillAssociateMs * 2, 0);
  expect("set-up aircraft does not close backfill while named targets are missing", r.live_backfill.load(), true);

  auto p0 = display(0), p1 = display(1);
  p0->id = 701;
  p1->id = 702;
  p0->desc.Width = p1->desc.Width = 768;
  p0->desc.Height = p1->desc.Height = 768;
  p0->desc.MipLevels = p1->desc.MipLevels = 5;
  p0->desc.Format = p1->desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  seed_observed_display(r, p0);
  seed_observed_display(r, p1);
  win::replace_view(r, 0x76000, {p0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::replace_view(r, 0x76020, {p1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0});
  win::set_named_targets({701, 702, 0});
  expect("set-up aircraft satisfies backfill_resources_ready once named targets are live", win::backfill_resources_ready(r), true);
  win::service_live_backfill(80000, 2);
  win::service_live_backfill(80000 + win::LiveBackfillAssociateMs, 2);
  expect("set-up aircraft closes live_backfill once named displays are ready", r.live_backfill.load(), false);
  expect("set-up aircraft keeps panel_discovery on after backfill closes", win::panel_discovery(), true);
  clear_fixture(r);
}

void targets_record_fast_path_case() {
  auto& r = win::registry();
  clear_fixture(r);
  r.rtv_stride = 32;
  r.views_stale.store(false, std::memory_order_release);
  r.observation_epoch.store(1, std::memory_order_release);
  win::List list;
  list.native = list_address(30);
  list.id = 950;
  list.observation_epoch.store(1, std::memory_order_release);
  list.pending_rt = {};

  // Pick a handle whose bloom-filter bit is clear so the lock-free fast path is eligible.
  SIZE_T untracked_ptr = 0x900000;
  while (r.may_track_rtv(untracked_ptr))
    untracked_ptr += 32;
  const D3D12_CPU_DESCRIPTOR_HANDLE handle{untracked_ptr};

  const auto contention_site = static_cast<unsigned>(win::ContentionSite::registry_recording);
  auto run_under_lock = [&](bool backfill_open) {
    r.live_backfill.store(backfill_open, std::memory_order_relaxed);
    std::atomic<bool> held{false}, release{false};
    std::thread holder([&] {
      const std::lock_guard lock(r.mutex);
      held = true;
      while (!release)
        std::this_thread::yield();
    });
    while (!held)
      std::this_thread::yield();
    const auto before = r.contention[contention_site].load(std::memory_order_relaxed);
    win::Targets::record(list, 1, &handle, FALSE, nullptr, true);
    const auto delta = r.contention[contention_site].load(std::memory_order_relaxed) - before;
    release = true;
    holder.join();
    return delta;
  };

  const auto closed_contention = run_under_lock(false);
  expect("Targets::record takes the lock-free fast path once live_backfill closes", closed_contention, 0);
  expect("fast-path Targets::record preserves count and depth_known", list.count == 1 && list.depth_known, true);

  const auto open_contention = run_under_lock(true);
  expect("Targets::record acquires the registry lock while live_backfill is open", open_contention, 1);
  expect("contended Targets::record invalidates depth_known", list.depth_known, false);
  clear_fixture(r);
}

}  // namespace

int main() {
  profile_switch_case();
  hint_lifetimes_case();
  distinct_associations_case();
  recovered_view_case();
  recovered_output_encoding_case();
  rt_exit_case();
  reconnect_discovery_case();
  a350_named_discovery_case();
  incomplete_backfill_outlives_admit_budget();
  every_profile_set_keeps_attachment();
  ini_explicit_discovery_case();
  seen_set_capacity_case();
  known_resource_case();
  placed_footprint_case();
  creation_miss_case();
  a350_door_camera_backfill_case();
  a380_different_shape_lower_panel_case();
  panel_setup_and_discovered_backfill_case();
  targets_record_fast_path_case();
  std::printf(
      "%s late-attach metadata: checks=%u failures=%u; profile switch, distinct displays, hint lifetimes, unknown views, RT exits, "
      "seen set, registered and placed resources, missed creations, lower-panel backfill, fast path.\n",
      failures ? "FAIL" : "PASS", checks, failures);
  return failures ? 1 : 0;
}
