#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include "../../src/app/connection_recoverability.hpp"
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace {
unsigned checks{};
void require(bool ok, const char* message) {
  ++checks;
  if (!ok)
    throw std::runtime_error(message);
}
}  // namespace

int main() {
  using namespace taxi_camera::standalone;
  try {
    wchar_t cwd[32768]{};
    require(GetCurrentDirectoryW(32768, cwd), "Read isolated fixture root");
    const auto directory = std::wstring(cwd) + L"\\build\\connection-recoverability-" + std::to_wstring(GetCurrentProcessId());
    require(CreateDirectoryW(directory.c_str(), nullptr), "Create isolated preference directory");

    require(load_auto_connect(directory), "Missing preference defaults to auto-connect on");
    require(save_auto_connect(directory, false) && !load_auto_connect(directory), "Persist auto-connect off");
    require(save_auto_connect(directory, true) && load_auto_connect(directory), "Persist auto-connect on");
    require(load_auto_connect(L""), "Empty directory fails open to the default");
    require(!save_auto_connect(L"", false), "Empty directory cannot write preference");

    require(should_attempt_connect(true, false, ConnectCommand::none), "Auto-connect attempts on first sighting");
    require(!should_attempt_connect(true, true, ConnectCommand::none), "Auto-connect does not hammer after an attempt");
    require(!should_attempt_connect(false, false, ConnectCommand::none), "Manual mode waits for Connect");
    require(should_attempt_connect(false, false, ConnectCommand::connect), "Connect command authorizes a manual attempt");
    require(should_attempt_connect(false, true, ConnectCommand::reset), "Reset authorizes another attempt");
    require(should_attempt_connect(true, true, ConnectCommand::connect), "Connect can retry after a stuck attempt");
    require(should_attempt_connect(false, false, ConnectCommand::none, true),
            "Latched manual authorization continues after Connect is consumed");
    require(!should_attempt_connect(false, true, ConnectCommand::none, true), "Latched manual mode still respects an in-flight attempt");
    require(!should_attempt_connect(true, false, ConnectCommand::disconnect, true), "Disconnect cancels an armed automatic attempt");
    require(!should_attempt_connect(true, false, ConnectCommand::none, true, true),
            "Explicit disconnect suppresses automatic and latched retries");
    require(should_attempt_connect(true, false, ConnectCommand::connect, false, false), "Explicit reconnect restores attempts");
    Settings settings;
    settings.enabled = 0;  // A profile saved by the former Service: Off switch.
    const auto saved_mounts = settings.mounts;
    apply_connection_command(settings, ConnectCommand::connect);
    require(settings.enabled && std::wstring(connection_button_label(true)) == L"Disconnect", "Connect enables an old disabled profile");
    settings.manual_mask = settings.calibration_mask = 3;
    settings.scene_test = 1;
    settings.taxi_request = 12;
    settings.taxi_selected_mask = 3;
    settings.taxi_desired_mask = 2;
    apply_connection_command(settings, ConnectCommand::disconnect);
    require(!settings.enabled && !settings.manual_mask && !settings.calibration_mask && !settings.scene_test &&
                !settings.taxi_selected_mask && !settings.taxi_desired_mask && settings.taxi_request == 12 &&
                settings.mounts == saved_mounts && valid_settings(settings),
            "Disconnect stops output and temporary requests while retaining calibration and request identity");
    require(std::wstring(connection_button_label(false)) == L"Connect", "Disconnected control invites Connect");
    apply_connection_command(settings, ConnectCommand::connect);
    require(settings.enabled && !settings.manual_mask && !settings.calibration_mask && !settings.scene_test,
            "Reconnect enables again without reviving discarded temporary requests");
    settings.profile_request = 23;
    settings.route_request = 19;
    settings.left_id = 12;
    settings.right_id = 13;
    const auto selected_profile = settings.profile, auto_profile = settings.auto_profile;
    require(begin_connection(settings) && settings.profile_request == 24 && !settings.route_request && !settings.left_id &&
                !settings.right_id && settings.mounts == saved_mounts && settings.profile == selected_profile &&
                settings.auto_profile == auto_profile,
            "A new Connect requests bridge reset and rescan while preserving aircraft and calibration preferences");
    apply_connection_command(settings, ConnectCommand::disconnect);
    require(settings.profile_request == 24 && begin_connection(settings) && settings.profile_request == 25,
            "Disconnect preserves the serial and every subsequent Connect advances it");
    settings.profile_request = std::numeric_limits<std::uint64_t>::max();
    require(!begin_connection(settings) && settings.profile_request == std::numeric_limits<std::uint64_t>::max(),
            "Connection session serial never wraps");
    require(fresh_load_allowed(false) && !fresh_load_allowed(true), "Fresh LoadLibrary only before a session load starts");
    require(!heartbeat_confirms_bridge(1000, 1000) && !heartbeat_confirms_bridge(999, 1000),
            "Stale or equal heartbeat cannot re-arm recovery");
    require(heartbeat_confirms_bridge(1001, 1000), "Newer heartbeat confirms bridge health after recovery");
    require(!heartbeat_confirms_bridge(0, 0), "Missing heartbeat does not confirm the bridge");
    Status refused_sample{};
    require(!bridge_startup_refused(refused_sample), "Zero heartbeat is not a bridge startup refusal");
    refused_sample.heartbeat = 1234;
    require(!bridge_startup_refused(refused_sample), "Empty message is not a bridge startup refusal");
    std::strcpy(refused_sample.message, "Another graphics add-on (renodx-dlss.addon64) conflicts.");
    require(!bridge_startup_refused(refused_sample), "Mid-session failure without startup_refused is not a startup refusal");
    refused_sample.startup_refused = 1;
    require(bridge_startup_refused(refused_sample), "Explicit startup_refused with heartbeat and message reports startup refusal");
    refused_sample.graphics_ready = 1;
    require(!bridge_startup_refused(refused_sample), "Ready graphics status is not a startup refusal");

    ConnectCommandQueue queue;
    require(!queue.pending(), "Queue starts empty");
    queue.request(ConnectCommand::connect);
    require(queue.pending() && queue.take() == ConnectCommand::connect && !queue.pending(), "Connect request is consumed once");
    queue.request(ConnectCommand::connect);
    queue.request(ConnectCommand::reset);
    require(queue.take() == ConnectCommand::reset, "Reset supersedes a pending Connect");
    queue.request(ConnectCommand::reset);
    queue.request(ConnectCommand::connect);
    require(queue.take() == ConnectCommand::reset, "Connect cannot clear a pending Reset");
    queue.request(ConnectCommand::reset);
    queue.request(ConnectCommand::disconnect);
    require(queue.take() == ConnectCommand::disconnect, "Disconnect cancels a pending reset");
    queue.request(ConnectCommand::connect);
    queue.request(ConnectCommand::disconnect);
    require(queue.take() == ConnectCommand::disconnect, "Disconnect cancels a pending connect");
    queue.request(ConnectCommand::disconnect);
    queue.request(ConnectCommand::connect);
    require(queue.take() == ConnectCommand::connect, "A later explicit Connect supersedes Disconnect");

    // Issue 137: an exe.xml start quits GraceMs after its simulator goes.
    constexpr auto grace = ExitWithSimulator::GraceMs;
    ExitWithSimulator manual(false);
    require(!manual.observe(true, 1000) && !manual.observe(false, 2000) && !manual.observe(false, 2000 + 10 * grace),
            "A manual start stays in the tray after the simulator exits");
    ExitWithSimulator waiting(true);
    require(!waiting.observe(false, 1000) && !waiting.observe(false, 1000 + 10 * grace),
            "A background start waits for a simulator it has not seen yet");
    ExitWithSimulator exe_xml(true);
    require(!exe_xml.observe(true, 1000) && !exe_xml.observe(false, 2000) && !exe_xml.observe(false, 2000 + grace - 1),
            "A background start quit inside the grace");
    require(exe_xml.observe(false, 2000 + grace) && exe_xml.observe(false, 2200 + grace),
            "A background start did not keep asking to quit once the grace passed");
    ExitWithSimulator restart(true);
    require(!restart.observe(true, 1000) && !restart.observe(false, 2000) && !restart.observe(true, 2000 + grace - 1),
            "A quick simulator restart did not keep the companion");
    require(
        !restart.observe(false, 3000 + grace) && !restart.observe(false, 3000 + 2 * grace - 1) && restart.observe(false, 3000 + 2 * grace),
        "The grace did not restart after the simulator came back");

    require(DeleteFileW((directory + L"\\settings.ini").c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND, "Remove preference file");
    require(RemoveDirectoryW(directory.c_str()), "Remove isolated fixture");
    std::printf("PASS connection recoverability: %u preference, gate, command and exit checks.\n", checks);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL connection recoverability: %s\n", error.what());
    return 1;
  }
}
