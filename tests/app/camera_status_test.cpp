#include "../../src/bridge/camera_status.hpp"
#include "../../src/shared/scene_demand.hpp"
#include "../../src/shared/status_log_policy.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
unsigned checks = 0;
void require(bool value, const char* message) {
  ++checks;
  if (!value) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::abort();
  }
}
}  // namespace

int main() {
  using namespace taxi_camera;
  using native_camera::SceneStopReason;
  native_camera::ProbeSnapshot scene;
  for (const auto reason : {SceneStopReason::none, SceneStopReason::explicit_stop, SceneStopReason::resolution_changed}) {
    scene.stop_reason = reason;
    require(!camera_stop_message(scene), "Idle and retained resize keep their existing status");
  }
  for (const auto reason : {SceneStopReason::inspection_unavailable, SceneStopReason::owned_entry_absent}) {
    scene.stop_reason = reason;
    scene.recovery_pending = true;
    require(std::strstr(camera_stop_message(scene), "retrying"), "Pending cleanup reports a recovery wait");
    scene.recovery_pending = false;
    scene.restart_pending = true;
    require(std::strstr(camera_stop_message(scene), "Retrying"), "Accepted retry waiting for a pose is still in progress");
    scene.recovery_attempts = native_camera::SceneRecovery::maximum_retries;
    require(std::strstr(camera_stop_message(scene), "Retrying"), "Final accepted attempt is not reported exhausted before creation");
    scene.restart_pending = false;
    require(std::strstr(camera_stop_message(scene), "stopped"), "Exhausted recovery cannot say waiting for camera frames");
    scene.pair.state = engine_camera::State::active;
    require(!camera_stop_message(scene), "Successfully restarted pair does not show historical temporary error");
    scene.pair.state = engine_camera::State::disabled;
  }
  for (const auto reason : {SceneStopReason::identity_refused, SceneStopReason::pose_invalid, SceneStopReason::creation_failed,
                            SceneStopReason::capture_stalled, SceneStopReason::exception}) {
    scene.stop_reason = reason;
    require(camera_stop_message(scene), "Fatal stop overrides generic frame wait even after cleanup");
    scene.pair.state = engine_camera::State::active;
    require(camera_stop_message(scene), "Retained IDs do not hide a fatal stop");
    scene.pair.state = engine_camera::State::disabled;
  }
  scene.message = "Initial camera creation parked until render demand resumes.";
  scene.profile_transition_failed = true;
  require(std::strstr(camera_transition_message(scene), "validation failed") && !std::strstr(camera_transition_message(scene), "parked"),
          "A failed aircraft transition reused an unrelated prior camera message");
  // The companion recognises this line by the shared text (Overview).
  require(!std::strcmp(camera_transition_message(scene), standalone::TransitionFailedMessage),
          "A failed aircraft transition is not the line the companion recognises");
  scene.profile_transition_failed = false;
  scene.pair.request_pending = true;
  require(std::strstr(camera_transition_message(scene), "pending camera startup"),
          "Empty startup transition claimed to be validating existing cameras");
  scene.pair.owned_ids = {1001, 1002};
  require(std::strstr(camera_transition_message(scene), "retained camera views"),
          "Existing-camera transition lost its retained lifecycle status");
  // The camera manager started a transition of its own after the bridge
  // applied one, such as the full reset it takes for a kept pair it could not
  // resize: its new token sends the bridge back to the transition so the
  // cameras are requested again. (2026-11-03, PMDG 777: after that reset the
  // cameras stayed off until the next display-area change.)
  native_camera::ProbeSnapshot manager;
  manager.profile_transition_token = 14;
  require(!camera_manager_transition(14, manager, true), "The bridge's own applied transition was taken for a new one");
  require(!camera_manager_transition(0, manager, true), "No applied transition yet (or a stopped connection) was taken for one");
  manager.profile_transition_token = 16;
  require(camera_manager_transition(14, manager, true), "The camera manager's own reset after a resume was not followed");
  require(!camera_manager_transition(14, manager, false), "A flight change left its own transition path");
  // Status log trigger and idle backoff policy.
  using standalone::status_log_changed;
  using standalone::status_log_interval_ms;
  using standalone::StatusLogState;
  constexpr StatusLogState base{true, true, false, 3u, 11u, 22u, 33u, 4u, true, 5u};
  static_assert(status_log_changed(false, base, base), "First status line always logs");
  static_assert(!status_log_changed(true, base, base), "Unchanged state does not log immediately");
  static_assert(status_log_interval_ms(0, 0, false, true) == 30000, "Warm-parked idle backs off to 30 s");
  static_assert(status_log_interval_ms(0, 0, false, false) == 5000, "Active prewarm stays at 5 s");
  static_assert(status_log_interval_ms(1, 0, false, false) == 5000, "Active taxi camera stays at 5 s");
  static_assert(status_log_interval_ms(1, 0, false, true) == 5000, "Taxi camera mask keeps 5 s cadence");
  static_assert(status_log_interval_ms(0, 2, false, false) == 5000, "Live door camera stays at 5 s");
  static_assert(status_log_interval_ms(0, 2, false, true) == 5000, "Displayed door snapshot stays at 5 s");
  static_assert(status_log_interval_ms(0, 0, true, false) == 5000, "Test scene stays at 5 s");
  static_assert(status_log_interval_ms(0, 0, true, true) == 5000, "Test scene mask keeps 5 s cadence");
  // effective_rate oscillation alone is ignored by the immediate log trigger.
  {
    auto snapshot_state = [&](unsigned /*effective_rate*/) { return base; };
    require(status_log_changed(false, snapshot_state(12), snapshot_state(12)), "Initial status line logs");
    require(!status_log_changed(true, snapshot_state(13), snapshot_state(12)), "effective_rate +1 Hz alone does not log immediately");
    require(!status_log_changed(true, snapshot_state(12), snapshot_state(13)), "effective_rate -1 Hz alone does not log immediately");
  }
  // Every real state transition triggers an immediate status line.
  {
    auto next = base;
    next.connected = !base.connected;
    require(status_log_changed(true, next, base), "connected change logs immediately");
    next = base;
    next.requested = !base.requested;
    require(status_log_changed(true, next, base), "requested change logs immediately");
    next = base;
    next.degraded = !base.degraded;
    require(status_log_changed(true, next, base), "degraded change logs immediately");
    next = base;
    next.taxi_mask = 1u;
    require(status_log_changed(true, next, base), "taxi_mask change logs immediately");
    next = base;
    next.left_id = 111u;
    require(status_log_changed(true, next, base), "left_id change logs immediately");
    next = base;
    next.right_id = 222u;
    require(status_log_changed(true, next, base), "right_id change logs immediately");
    next = base;
    next.lower_id = 333u;
    require(status_log_changed(true, next, base), "lower_id change logs immediately");
    next = base;
    next.stop_sequence = 5u;
    require(status_log_changed(true, next, base), "stop_sequence change logs immediately");
    next = base;
    next.output = !base.output;
    require(status_log_changed(true, next, base), "output change logs immediately");
    next = base;
    next.view_wait_count = 6u;
    require(status_log_changed(true, next, base), "view_wait_count change logs immediately");
  }
  // Verify idle/active interval directly against scene_demand outputs.
  {
    const auto idle_warm = standalone::scene_demand(0, false, 3, true, false, false);
    require(idle_warm.suspend && status_log_interval_ms(0, 0, false, idle_warm.suspend) == 30000,
            "Warm-parked idle with scene_requested=true uses 30 s interval");
    const auto active_prewarm = standalone::scene_demand(0, false, 3, true, false, true);
    require(!active_prewarm.suspend && status_log_interval_ms(0, 0, false, active_prewarm.suspend) == 5000,
            "Active prewarm with scene_demand uses 5 s interval");
    const auto failed_prewarm = standalone::scene_demand(0, false, 3, true, true, true);
    require(failed_prewarm.suspend && status_log_interval_ms(0, 0, false, failed_prewarm.suspend) == 30000,
            "Failed prewarm backs off to 30 s interval");
    const auto active_camera = standalone::scene_demand(1, false, 3, true, false, false);
    require(!active_camera.suspend && status_log_interval_ms(1, 0, false, active_camera.suspend) == 5000,
            "Active camera with scene_demand uses 5 s interval");
    const auto active_door = standalone::scene_demand(2, false, 3, true, false, false);
    require(!active_door.suspend && status_log_interval_ms(0, 2, false, active_door.suspend) == 5000,
            "Active door camera with scene_demand uses 5 s interval");
    const auto active_test = standalone::scene_demand(0, true, 3, true, false, false);
    require(!active_test.suspend && status_log_interval_ms(0, 0, true, active_test.suspend) == 5000,
            "Active test scene with scene_demand uses 5 s interval");
  }
  std::printf("Camera status: PASS %u checks\n", checks);
}
