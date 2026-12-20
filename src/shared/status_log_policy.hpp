#pragma once
#include <cstdint>

namespace taxi_camera::standalone {

inline constexpr std::uint64_t kActiveStatusLogIntervalMs = 5000;
inline constexpr std::uint64_t kIdleStatusLogIntervalMs = 30000;

// Fields whose changes trigger an immediate status log record. effective_rate
// is intentionally omitted so Auto's +/-1 Hz oscillation does not dump the
// full status block every two seconds; it still appears on the regular cadence
// and alongside any real state change.
struct StatusLogState {
  bool connected{};
  bool requested{};
  bool degraded{};
  std::uint32_t taxi_mask{};
  std::uint64_t left_id{};
  std::uint64_t right_id{};
  std::uint64_t lower_id{};
  std::uint64_t stop_sequence{};
  bool output{};
  std::uint64_t view_wait_count{};
};

constexpr bool status_log_changed(bool logged, const StatusLogState& current, const StatusLogState& previous) noexcept {
  return !logged || current.connected != previous.connected || current.requested != previous.requested ||
         current.degraded != previous.degraded || current.taxi_mask != previous.taxi_mask || current.left_id != previous.left_id ||
         current.right_id != previous.right_id || current.lower_id != previous.lower_id ||
         current.stop_sequence != previous.stop_sequence || current.output != previous.output ||
         current.view_wait_count != previous.view_wait_count;
}

// Keep the 5 s cadence while cameras or prewarm are active (including a kept
// door snapshot page), and back off to 30 s when warm-parked idle.
constexpr std::uint64_t status_log_interval_ms(unsigned mask, unsigned door, bool test_scene, bool suspended) noexcept {
  return mask || door || test_scene || !suspended ? kActiveStatusLogIntervalMs : kIdleStatusLogIntervalMs;
}

}  // namespace taxi_camera::standalone
