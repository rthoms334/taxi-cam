#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define wWinMain companion_entry_unused
#include "../../src/app/companion.cpp"
#undef wWinMain
#include <cstdio>
#include <stdexcept>

namespace {
unsigned checks{};
void require(bool ok, const char* label) {
  ++checks;
  if (!ok)
    throw std::runtime_error(label);
}
LRESULT CALLBACK host(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COMMAND || m == WM_HOTKEY || m == WM_CTLCOLORSTATIC || m == WM_CTLCOLOREDIT || m == WM_DRAWITEM)
    return procedure(h, m, w, l);
  return DefWindowProcW(h, m, w, l);
}
void command(int id) {
  procedure(window, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), 0);
}
// Setup > Taxi cameras holds the taxi cameras' shortcuts and buttons.
HWND shortcut_fixture() {
  page = CamerasPage;
  advanced = false;  // Advanced leaves out the status lines.
  build_controls();
  require(shortcut_window == window, "Taxi cameras hosts the shortcut editor");
  return window;
}
void shortcut_command(HWND, int id) {
  procedure(window, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), 0);
}
// Next's saving of the shortcuts and buttons, without leaving the step.
void shortcut_save() {
  save_controls();
}
// Leaving Setup closes the editor.
void close_shortcuts() {
  page = OverviewPage;
  build_controls();
}
  struct FakeRegistration {
  inline static std::array<bool, 5> active{};
  inline static unsigned adds{}, removes{};
  inline static int blocked = -1;
  static BOOL WINAPI add(HWND, int id, UINT modifiers, UINT) {
    ++adds;
    require((modifiers & MOD_NOREPEAT) != 0, "Every actual registration suppresses held-key repeats");
    const int i = id - win::CameraHotkeyFirstId;
    require(i >= 0 && i < 5 && !active[i], "Registration owns unique action IDs and releases before reconfiguration");
    if (i == blocked) {
      SetLastError(ERROR_HOTKEY_ALREADY_REGISTERED);
      return FALSE;
    }
    active[i] = true;
    return TRUE;
  }
  static BOOL WINAPI remove(HWND, int id) {
    ++removes;
    const int i = id - win::CameraHotkeyFirstId;
    require(i >= 0 && i < 5 && active[i], "Only owned registrations are removed, once");
    active[i] = false;
    return TRUE;
  }
};
void registration_checks() {
  using namespace win;
  const auto fixture = reinterpret_cast<HWND>(static_cast<INT_PTR>(1));
  FakeRegistration::adds = FakeRegistration::removes = 0;
  FakeRegistration::active = {};
  FakeRegistration::blocked = -1;
  {
    CameraHotkeyRegistration registration(FakeRegistration::add, FakeRegistration::remove);
    require(registration.configure(fixture, DefaultCameraHotkeys, true) && !FakeRegistration::adds,
            "Preview startup never calls RegisterHotKey");
    require(registration.action(CameraHotkeyFirstId, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'L')) == -1,
            "A fabricated hotkey message cannot activate preview bindings");
    require(registration.configure(fixture, DefaultCameraHotkeys, false) && FakeRegistration::adds == 5,
            "Normal startup registers all five independent actions");
    require(registration.action(CameraHotkeyFirstId + 4, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'E')) == 4,
            "The door camera dispatches from Ctrl + Shift + E");
    require(registration.action(CameraHotkeyFirstId + 3, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'D')) == 3,
            "SD action dispatches from the matching chord");
    require(registration.action(CameraHotkeyFirstId + 2, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'B')) == 2,
            "Both action dispatches from the matching chord");
    auto duplicate = DefaultCameraHotkeys;
    duplicate[1] = duplicate[0];
    require(!registration.configure(fixture, duplicate, false) && FakeRegistration::removes == 0,
            "Invalid reconfiguration leaves existing working bindings active");
    auto replacement = DefaultCameraHotkeys;
    replacement[0] = {'L', MOD_ALT | MOD_CONTROL};
    FakeRegistration::blocked = 1;
    require(registration.configure(fixture, replacement, false) && FakeRegistration::removes == 5,
            "Reconfiguration unregisters all previous bindings before replacement");
    require(registration.conflicts() && registration.status(1).find(L"another app") != std::wstring::npos,
            "Registration conflicts identify the affected action");
    require(registration.action(CameraHotkeyFirstId + 1, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'R')) == -1,
            "An unavailable action cannot run from WM_HOTKEY");
    require(registration.action(CameraHotkeyFirstId, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'L')) == -1 &&
                registration.action(CameraHotkeyFirstId, MAKELPARAM(MOD_ALT | MOD_CONTROL, 'L')) == 0,
            "Old queued hotkeys are rejected after changing a shortcut");
    require(registration.configure(fixture, replacement, true) && FakeRegistration::removes == 9 && FakeRegistration::adds == 10,
            "Switching to preview releases live registrations without acquiring any");
    FakeRegistration::blocked = -1;
    replacement[1] = {};
    require(registration.configure(fixture, replacement, false) && FakeRegistration::adds == 14,
            "Disabled actions do not reserve a key combination");
  }
  require(FakeRegistration::removes == 13 && FakeRegistration::active == std::array<bool, 5>{},
          "Shutdown releases every remaining owned shortcut");
}
void persistence_checks() {
  using namespace win;
  CameraHotkeys loaded;
  require(load_camera_hotkeys(loaded, settings_override) && loaded == DefaultCameraHotkeys,
          "First run offers the documented default shortcuts");
  const CameraHotkeys custom{{{'L', MOD_CONTROL | MOD_ALT}, {}, {VK_F16, MOD_ALT | MOD_SHIFT}}};
  for (auto chord : custom)
    require(hotkey_from_control(hotkey_control_value(chord)) == chord, "Editor modifiers and function keys roundtrip");
  require(save_camera_hotkeys(custom, settings_override) && load_camera_hotkeys(loaded, settings_override) && loaded == custom,
          "Custom shortcuts and disabled actions persist across restart");
  auto duplicate = custom;
  duplicate[1] = duplicate[0];
  require(!save_camera_hotkeys(duplicate, settings_override) && load_camera_hotkeys(loaded, settings_override) && loaded == custom,
          "Reject duplicate settings without damaging saved shortcuts");
  for (const CameraHotkey invalid : {CameraHotkey{'L', 0},
                                     {'L', MOD_SHIFT},
                                     {'L', MOD_WIN},
                                     {'L', MOD_CONTROL | MOD_NOREPEAT},
                                     {VK_F12, MOD_CONTROL},
                                     {VK_F4, MOD_ALT},
                                     {VK_TAB, MOD_ALT},
                                     {VK_CONTROL, MOD_CONTROL},
                                     {0, MOD_CONTROL},
                                     {256, MOD_CONTROL}})
    require(!valid_camera_hotkey(invalid), "Reserved, unmodified and invalid key combinations are rejected");
  Settings aircraft;
  require(load_settings(aircraft, L"", 4) && !aircraft.follow_taxi, "New manual-only aircraft defaults to manual control");
  aircraft.follow_taxi = 1;
  require(save_settings(aircraft) && load_settings(aircraft, L"", 4) && !aircraft.follow_taxi,
          "Stale saved TAXI-button settings cannot turn on INOP button control");
  require(load_camera_hotkeys(loaded, settings_override) && loaded == custom,
          "Saving or loading aircraft calibration does not overwrite app shortcuts");
  const auto path = settings_override + L"\\hotkeys.ini";
  require(WritePrivateProfileStringW(L"shortcuts", L"left", L"-1", path.c_str()), "Write malformed fixture");
  require(!load_camera_hotkeys(loaded, settings_override) && loaded == CameraHotkeys{},
          "Malformed saved shortcuts disable registration instead of claiming unexpected keys");
  require(save_camera_hotkeys(custom, settings_override), "Restore saved shortcut fixture");
  require(WritePrivateProfileStringW(L"shortcuts", L"both", nullptr, path.c_str()), "Write incomplete fixture");
  require(!load_camera_hotkeys(loaded, settings_override) && loaded == CameraHotkeys{}, "Incomplete saved shortcuts fail closed");
  require(save_camera_hotkeys(custom, settings_override), "Valid preferences recover after malformed input");
  // A hotkeys.ini written before the SD shortcut existed keeps its three
  // bindings and gains the SD default, or leaves SD off if that chord is taken.
  require(WritePrivateProfileStringW(L"shortcuts", L"sd", nullptr, path.c_str()), "Write pre-SD fixture");
  auto expected = custom;
  expected[3] = DefaultCameraHotkeys[3];
  require(load_camera_hotkeys(loaded, settings_override) && loaded == expected, "Older shortcut files gain the SD default");
  auto taken = custom;
  taken[1] = DefaultCameraHotkeys[3];
  require(save_camera_hotkeys(taken, settings_override) && WritePrivateProfileStringW(L"shortcuts", L"sd", nullptr, path.c_str()),
          "Write pre-SD fixture with the SD chord in use");
  require(load_camera_hotkeys(loaded, settings_override) && loaded == taken && !loaded[3].key,
          "An SD default already in use stays disabled instead of duplicating a shortcut");
  require(save_camera_hotkeys(custom, settings_override), "Restore saved shortcut fixture after SD migration");
  // So does one written before the door camera shortcut.
  require(WritePrivateProfileStringW(L"shortcuts", L"door", nullptr, path.c_str()), "Write pre-door fixture");
  expected = custom;
  expected[4] = DefaultCameraHotkeys[4];
  require(load_camera_hotkeys(loaded, settings_override) && loaded == expected && loaded[4].key == 'E',
          "Older shortcut files gain Ctrl + Shift + E for the door camera");
  require(save_camera_hotkeys(custom, settings_override), "Restore saved shortcut fixture after door migration");
}
void manual_intent_checks() {
  using namespace win;
  for (unsigned mask = 0; mask < 4; ++mask) {
    Settings s;
    s.enabled = 0;
    s.follow_taxi = 0;
    s.manual_mask = mask;
    s.calibration_mask = 3;
    s.scene_test = 1;
    s.aircraft_session_epoch = 18;
    s.profile_request = 11;
    s.left_id = 41;
    s.right_id = 42;
    const auto saved = s;
    toggle_manual_camera(s, 2);
    require(s.manual_mask == (mask == 3 ? 0u : 3u), "Both action always converges to both-on or both-off");
    require(!s.enabled && !s.follow_taxi && !s.calibration_mask && !s.scene_test && s.aircraft_session_epoch == 18 &&
                s.profile_request == 11 && s.left_id == 41 && s.right_id == 42 && s.mounts == saved.mounts &&
                s.speed_color == saved.speed_color && s.nose_dot == saved.nose_dot,
            "Manual intent exits test patterns while preserving service, identity scope, routing and calibration");
    s = saved;
    s.follow_taxi = 1;
    toggle_manual_camera(s, 0, mask);
    require(s.manual_mask == (mask ^ 1u) && !s.follow_taxi, "Left takes over the fresh automatic display state independently");
    toggle_manual_camera(s, 1);
    require(s.manual_mask == (mask ^ 3u), "Right toggles independently in manual mode");
    const auto stable = s;
    toggle_manual_camera(s, 3);
    require(s.manual_mask == stable.manual_mask && s.follow_taxi == stable.follow_taxi, "Invalid actions leave intent unchanged");
    reset_aircraft_session(s, 19);
    require(!s.manual_mask && !s.calibration_mask && s.aircraft_session_epoch == 19, "Flight change clears shortcut requests");
  }
}
void aircraft_hotkey_intent_checks() {
  using namespace win;
  Status sample;
  sample.heartbeat = sample.taxi_buttons_sample_ms = 1000;
  sample.aircraft_session_epoch = 7;
  sample.taxi_buttons_valid = 1;
  for (unsigned profile : {1u, 2u, 3u}) {
    sample.active_profile = sample.detected_profile = profile;
    for (unsigned follow : {0u, 1u}) {
      for (unsigned initial = 0; initial < 4; ++initial) {
        Settings settings;
        settings.profile = profile;
        settings.follow_taxi = follow;
        settings.manual_mask = initial;
        settings.aircraft_session_epoch = 7;
        sample.taxi_buttons_mask = initial;
        require(request_camera_hotkey(settings, 0, sample, 1000) == CameraHotkeyResult::aircraft && settings.follow_taxi == follow &&
                    settings.manual_mask == (initial ^ 1u),
                "Supported-aircraft shortcuts preserve either TAXI-control setting");
        require(settings.taxi_selected_mask == 1 && settings.taxi_desired_mask == ((initial ^ 1u) & 1u),
                "Left shortcut addresses only the left aircraft button");
        require(request_camera_hotkey(settings, 0, sample, 1001) == CameraHotkeyResult::aircraft && settings.manual_mask == initial &&
                    settings.taxi_desired_mask == (initial & 1u),
                "Rapid reversal uses pending intent while telemetry still has the old state");
        require(request_camera_hotkey(settings, 1, sample, 1002) == CameraHotkeyResult::aircraft && settings.taxi_selected_mask == 3 &&
                    settings.taxi_desired_mask == (initial ^ 2u),
                "A peer action retains outstanding state for the first side");
        require(request_camera_hotkey(settings, 2, sample, 1003) == CameraHotkeyResult::aircraft &&
                    settings.taxi_desired_mask == ((initial ^ 2u) == 3 ? 0u : 3u) && settings.follow_taxi == follow,
                "Both shortcut converges to both ON or both OFF without changing control mode");
        sample.taxi_request_seen = sample.taxi_request_retired = settings.taxi_request;
        sample.taxi_buttons_mask = 2;
        settings.follow_taxi = 1;
        require(request_camera_hotkey(settings, 1, sample, 1004) == CameraHotkeyResult::aircraft && !settings.taxi_desired_mask,
                "After acknowledgement, new cockpit state takes precedence over old shortcut intent");
        sample.taxi_request_seen = sample.taxi_request_retired = 0;
        const auto before = settings;
        sample.taxi_buttons_valid = 0;
        require(request_camera_hotkey(settings, 0, sample, 1005) == CameraHotkeyResult::unavailable &&
                    settings.taxi_request == before.taxi_request && settings.follow_taxi == before.follow_taxi,
                "Missing button telemetry does not guess OFF or change the setting");
        sample.taxi_buttons_valid = 1;
        require(request_camera_hotkey(settings, 0, sample, 1501) == CameraHotkeyResult::unavailable,
                "Stale aircraft button state refuses a shortcut command");
        reset_aircraft_session(settings, 8);
        require(settings.taxi_request > before.taxi_request && !settings.taxi_selected_mask && !settings.taxi_desired_mask,
                "Aircraft session change removes pending button commands");
        require(request_camera_hotkey(settings, 0, sample, 1005) == CameraHotkeyResult::unavailable,
                "Old flight telemetry cannot create a request for the new flight");
      }
    }
  }
  Settings partial;
  partial.aircraft_session_epoch = 7;
  partial.taxi_request = 10;
  partial.taxi_selected_mask = partial.taxi_desired_mask = 3;
  sample.active_profile = sample.detected_profile = partial.profile;
  sample.taxi_buttons_mask = 0;  // Left acknowledged ON, then was turned OFF in the cockpit.
  sample.taxi_request_seen = 10;
  sample.taxi_request_pending = 2;
  auto next = partial;
  require(request_camera_hotkey(next, 0, sample, 1000) == CameraHotkeyResult::aircraft && next.manual_mask == 3 &&
              next.taxi_selected_mask == 3 && next.taxi_desired_mask == 3,
          "Completed left side follows the cockpit while right remains pending");
  next = partial;
  require(request_camera_hotkey(next, 1, sample, 1000) == CameraHotkeyResult::aircraft && !next.manual_mask &&
              next.taxi_selected_mask == 2 && !next.taxi_desired_mask,
          "Reversing pending right does not reassert completed left intent");
  sample.taxi_request_seen = 11;
  next = partial;
  require(request_camera_hotkey(next, 1, sample, 1000) == CameraHotkeyResult::aircraft && next.manual_mask == 2 &&
              next.taxi_request == 12 && next.taxi_selected_mask == 2 && next.taxi_desired_mask == 2,
          "Older local intent is not replayed when backend acknowledgement has advanced");
  sample.taxi_request_pending = 0;
  // A lower display placed on the A380X has no TAXI button: its shortcut is a
  // manual layer on top of the cockpit buttons, and no aircraft command.
  {
    profiles::DisplayOverride lower{};
    std::strcpy(lower.textures[2], "SCREEN_DU_SD");
    const auto* placed = profiles::publish_override(&profiles::A380, lower);
    require(placed && placed->sides == 3 && profiles::taxi_button_sides(*placed) == 3, "The placed lower display has no TAXI button");
    Status buttons = sample;
    buttons.active_profile = buttons.detected_profile = placed->id;
    buttons.taxi_buttons_mask = 1;
    buttons.taxi_request_seen = buttons.taxi_request_pending = 0;
    Settings lower_settings;
    lower_settings.profile = placed->id;
    lower_settings.follow_taxi = 1;
    lower_settings.aircraft_session_epoch = 7;
    require(request_camera_hotkey(lower_settings, CameraSd, buttons, 1000) == CameraHotkeyResult::manual &&
                lower_settings.manual_mask == 4 && lower_settings.follow_taxi && !lower_settings.taxi_request &&
                camera_action_requested(lower_settings, buttons, CameraSd) && camera_action_requested(lower_settings, buttons, CameraLeft),
            "The lower display's shortcut adds a manual layer and sends nothing to the aircraft");
    require(request_camera_hotkey(lower_settings, CameraLeft, buttons, 1001) == CameraHotkeyResult::aircraft &&
                lower_settings.taxi_request && (lower_settings.manual_mask & 4) &&
                camera_action_requested(lower_settings, buttons, CameraSd),
            "A pilot display's shortcut commands its TAXI button and keeps the lower layer");
    require(request_camera_hotkey(lower_settings, CameraBoth, buttons, 1002) == CameraHotkeyResult::aircraft &&
                (lower_settings.manual_mask & 4),
            "Both keeps the lower layer too");
    require(request_camera_hotkey(lower_settings, CameraSd, buttons, 1003) == CameraHotkeyResult::manual &&
                !(lower_settings.manual_mask & 4) && !camera_action_requested(lower_settings, buttons, CameraSd),
            "The lower display's shortcut turns its layer off again");
    profiles::publish_override(&profiles::A380, {});
  }
  Settings manual;
  manual.profile = 4;
  manual.follow_taxi = 0;
  require(request_camera_hotkey(manual, 2, {}, 0) == CameraHotkeyResult::manual && manual.manual_mask == 3 && !manual.taxi_request,
          "INOP aircraft uses manual display intent without aircraft commands");
  Settings pmdg;
  pmdg.profile = profiles::Pmdg777.id;
  pmdg.follow_taxi = 0;
  require(request_camera_hotkey(pmdg, 2, {}, 0) == CameraHotkeyResult::manual && pmdg.manual_mask == 3 && !pmdg.taxi_request,
          "PMDG uses the same Both shortcut and writes no aircraft variable");
  require(request_camera_hotkey(pmdg, 0, {}, 0) == CameraHotkeyResult::manual && pmdg.manual_mask == 2 && !pmdg.taxi_request,
          "PMDG Left toggles the same way as the other profiles");
  require(request_camera_hotkey(pmdg, 3, {}, 0) == CameraHotkeyResult::manual && pmdg.manual_mask == 6 && !pmdg.taxi_request,
          "The PMDG 777 SD shortcut adds the lower DU manually");
  // With CAM control on, shortcuts add a manual layer and keep cockpit control.
  pmdg.follow_taxi = 1;
  require(request_camera_hotkey(pmdg, 3, {}, 0) == CameraHotkeyResult::manual && pmdg.manual_mask == 2 && pmdg.follow_taxi &&
              !pmdg.taxi_request,
          "PMDG shortcuts turned CAM-button control off");
  toggle_manual_layer(pmdg, CameraSd);
  require(pmdg.manual_mask == 6 && pmdg.follow_taxi, "Lower preview turned CAM-button control off");
  Settings a346;
  a346.profile = profiles::AerosoftA346.id;
  a346.follow_taxi = 0;
  toggle_manual_camera(a346, CameraSd);
  require(a346.manual_mask == 4, "SD preview turns on only the lower ECAM");
  toggle_manual_camera(a346, CameraBoth);
  require(a346.manual_mask == 7, "Both turns on the pilot displays and keeps the SD");
  toggle_manual_camera(a346, CameraBoth);
  require(a346.manual_mask == 4, "Both turns off only the pilot displays");
  toggle_manual_camera(a346, CameraSd);
  require(a346.manual_mask == 0, "SD toggles off");
  // The iniBuilds A340-300 has no camera control: every shortcut, including
  // the SD, is manual display intent and never an aircraft command.
  Settings a343;
  a343.profile = profiles::IniA343.id;
  a343.follow_taxi = 0;
  require(request_camera_hotkey(a343, CameraSd, {}, 0) == CameraHotkeyResult::manual && a343.manual_mask == 4 && !a343.taxi_request,
          "The A340-300 SD shortcut turns on only the lower ECAM");
  require(request_camera_hotkey(a343, CameraBoth, {}, 0) == CameraHotkeyResult::manual && a343.manual_mask == 7 && !a343.taxi_request,
          "The A340-300 Both shortcut adds the pilot displays and keeps the SD");
  require(request_camera_hotkey(a343, CameraLeft, {}, 0) == CameraHotkeyResult::manual && a343.manual_mask == 6 && !a343.follow_taxi,
          "The A340-300 Left shortcut toggles only the captain display");
  Settings a380;
  a380.follow_taxi = 0;
  toggle_manual_camera(a380, CameraSd);
  require(a380.manual_mask == 0, "A two-display aircraft ignores the SD action");
  Settings saved;
  saved.profile = 2;
  saved.taxi_request = 9;
  saved.taxi_selected_mask = 3;
  saved.taxi_desired_mask = 1;
  require(save_settings(saved), "Save calibration with an outstanding runtime command");
  Settings loaded;
  require(load_settings(loaded, L"", 2) && !loaded.taxi_request && !loaded.taxi_selected_mask && !loaded.taxi_desired_mask,
          "Aircraft button commands are never replayed from saved settings");
  sample.active_profile = sample.detected_profile = 2;
  sample.taxi_request_seen = 123;
  sample.taxi_request_retired = 123;
  loaded.aircraft_session_epoch = sample.aircraft_session_epoch;
  require(request_camera_hotkey(loaded, 0, sample, 1000) == CameraHotkeyResult::aircraft && loaded.taxi_request == 124,
          "A restarted companion issues a serial above the existing bridge's consumed requests");
}
void ui_checks() {
  preview_ui = true;
  current = {};
  current.profile = 4;
  current.auto_profile = 0;
  current.follow_taxi = 0;
  page = 0;
  hotkey_draft = hotkey_saved = win::DefaultCameraHotkeys;
  hotkey_registration.configure(window, hotkey_saved, preview_ui);
  build_controls();
  require(GetDlgItem(window, StepPillId + 2) && !GetDlgItem(window, StepPillId + 3) && !GetDlgItem(window, 100 + RoutingPage) &&
              !GetDlgItem(window, 100 + GuidesPage),
          "Overview opens the three steps from its pills; Setup is one navigation entry");
  // The custom camera target lives on Display (Overview shows the display cards).
  page = 2;
  build_controls();
  const auto rate = GetDlgItem(window, 205);
  require(rate != nullptr, "Display page has the custom camera target");
  for (const auto value : {5u, 10u, 15u, 60u}) {
    SendMessageW(rate, TBM_SETPOS, TRUE, value);
    auto settings = current;
    require(read_fields(settings) && settings.camera_rate == value, "Camera settings UI accepts every custom target");
  }
  for (const auto value : {4, 61}) {
    SendMessageW(rate, TBM_SETPOS, TRUE, value);
    auto settings = current;
    require(read_fields(settings) && settings.camera_rate >= taxi_camera::kMinimumCameraRate &&
                settings.camera_rate <= taxi_camera::kMaximumCameraRate,
            "Camera settings UI keeps the custom target in range");
  }
  const auto original_rate = current.camera_rate;
  const auto editor = shortcut_fixture();
  require(
      GetDlgItem(editor, 620) && GetDlgItem(editor, 621) && GetDlgItem(editor, 622) && !GetDlgItem(editor, 623) && !GetDlgItem(editor, 624),
      "Taxi cameras has shortcuts for Left, Right and Both on an aircraft without a lower display");
  page = DoorPage;
  build_controls();
  require(GetDlgItem(window, 624) && !GetDlgItem(window, 620) && shortcut_window == window,
          "Door camera has the door camera's shortcut, and the drafts carry over between the steps");
  page = CamerasPage;
  build_controls();
  shortcut_command(editor, 631);
  require(!hotkey_draft[1].key && hotkey_draft != hotkey_saved, "Clear marks a shortcut disabled without applying it early");
  shortcut_save();
  require(hotkey_draft == hotkey_saved && !hotkey_saved[1].key,
          "Save applies disabled shortcuts in UI preview without global registration");
  win::CameraHotkeys loaded;
  require(win::load_camera_hotkeys(loaded, win::settings_override) && loaded == hotkey_saved,
          "Shortcut UI uses the application preferences file");
  require(current.camera_rate == original_rate, "Saving shortcuts leaves the camera settings as they are");
  SendDlgItemMessageW(editor, 620, HKM_SETHOTKEY, win::hotkey_control_value({'B', MOD_SHIFT | MOD_CONTROL}), 0);
  procedure(window, WM_COMMAND, MAKEWPARAM(620, EN_CHANGE), 0);
  require(hotkey_draft != hotkey_saved && hotkey_draft[0] == hotkey_draft[2], "Native editor changes are captured as a draft");
  shortcut_save();
  require(hotkey_draft != hotkey_saved && notice.find(L"different shortcut") != std::wstring::npos && hotkey_saved[0].key == 'L',
          "Duplicate UI bindings show an error and preserve working preferences");
  shortcut_command(editor, 640);
  shortcut_save();
  require(hotkey_saved == win::DefaultCameraHotkeys && hotkey_draft == hotkey_saved, "Reset becomes effective only after Save");
  shortcut_command(editor, 630);
  close_shortcuts();
  require(hotkey_draft == hotkey_saved && hotkey_saved[0].key == 'L' && !shortcut_window,
          "Leaving Setup discards unsaved shortcut changes and retains saved bindings");
  // Taxi cameras shows the mount values with Advanced.
  advanced = true;
  command(StepPillId + 1);
  auto field = GetDlgItem(window, 302);
  SetWindowTextW(field, L"-");
  const auto mounts = current.mounts;
  current.calibration_mask = 3;
  current.scene_test = 1;
  current.enabled = 0;
  toggle_camera_from_hotkey(2);
  wchar_t edit_text[64]{};
  GetWindowTextW(field, edit_text, 64);
  require(GetDlgItem(window, 302) == field && std::wstring(edit_text) == L"-" && dirty && current.mounts == mounts,
          "Hotkeys preserve unfinished numeric edits and their original controls");
  require(!current.enabled && current.manual_mask == 3 && !current.calibration_mask && !current.scene_test,
          "Hidden shortcut request does not turn on a disabled service or leave calibration active");
  procedure(window, WM_HOTKEY, win::CameraHotkeyFirstId + 2, MAKELPARAM(MOD_CONTROL | MOD_SHIFT, 'B'));
  require(current.manual_mask == 3, "UI preview cannot activate global shortcuts through WM_HOTKEY");
  SetWindowTextW(field, L"20");
  command(100);
  require(!IsWindowEnabled(GetDlgItem(window, 221)), "INOP aircraft does not offer automatic TAXI-button control");
  command(221);
  require(!current.follow_taxi, "Manual-only aircraft ignores automatic-control commands");
  command(100 + DiagnosticsPage);
  command(226);
  command(226);
  require(!current.calibration_mask && !current.follow_taxi, "Ending INOP-aircraft calibration retains manual control");
  current.profile = 2;
  command(226);
  command(226);
  require(current.follow_taxi, "Ending existing-aircraft calibration still restores TAXI buttons");
  current.manual_mask = 0;
  current.enabled = 1;
  current.aircraft_session_epoch = 10;
  status = {};
  status.heartbeat = GetTickCount64();
  status.aircraft_session_epoch = 10;
  status.active_profile = 2;
  status.detected_profile = 2;
  status.taxi_buttons_valid = 1;
  status.taxi_buttons_sample_ms = status.heartbeat;
  status.taxi_buttons_mask = 3;
  status.taxi_mask = 0;  // No delivered image is not proof of a cockpit button being OFF.
  toggle_camera_from_hotkey(0);
  require(current.manual_mask == 2 && current.follow_taxi && current.taxi_selected_mask == 1 && current.taxi_desired_mask == 0,
          "Hotkey requests cockpit OFF from button telemetry while retaining TAXI-button control");
  status.aircraft_session_epoch = 11;
  status.taxi_buttons_mask = 0;
  toggle_camera_from_hotkey(1);
  require(current.manual_mask == 2 && current.aircraft_session_epoch == 11 && current.follow_taxi && current.taxi_selected_mask == 2,
          "A shortcut synchronizes a new flight before setting its session-scoped request");
  const auto saved_status = status;
  status.heartbeat = GetTickCount64();
  status.taxi_buttons_sample_ms = status.heartbeat;
  status.active_profile = 2;
  status.detected_profile = profiles::DiscoveredProfileId;
  toggle_camera_from_hotkey(0);
  require(notice == L"The selected profile does not match the loaded aircraft.",
          "Hotkey notice reports a profile mismatch when another nonzero profile is detected");
  status.detected_profile = 0;
  toggle_camera_from_hotkey(0);
  require(notice == L"Waiting for current aircraft TAXI-button state. Try the shortcut again when connected.",
          "Hotkey notice keeps TAXI-button wording when no profile is detected");
  status.detected_profile = profiles::DiscoveredProfileId;
  status.heartbeat = GetTickCount64() - 3001;
  status.taxi_buttons_sample_ms = status.heartbeat;
  toggle_camera_from_hotkey(0);
  require(notice == L"Waiting for current aircraft TAXI-button state. Try the shortcut again when connected.",
          "Hotkey notice keeps TAXI-button wording when status heartbeat is stale");
  status = saved_status;
}
void press(win::CameraButton button) {
  camera_button_event({button, true});
}
void release(win::CameraButton button) {
  camera_button_event({button, false});
}
void click(win::CameraButton button) {
  press(button);
  release(button);
}
void button_ui_checks() {
  using win::CameraButton;
  constexpr CameraButton quadrant{0x044f, 0x0405, 5}, engine_master{0x4098, 0xb920, 2};
  const auto editor = shortcut_fixture();
  const bool lower = taxi_actions(profiles::find(current.profile)).size() == 4;
  require(GetDlgItem(editor, 680) && GetDlgItem(editor, 675) && GetDlgItem(editor, 682) && GetDlgItem(editor, 692) &&
              (GetDlgItem(editor, 683) != nullptr) == lower && !GetDlgItem(editor, 684),
          "Taxi cameras has a controller button for each of the aircraft's taxi camera actions, not the door camera's");
  wchar_t text[256]{};
  GetDlgItemTextW(editor, 680, text, 256);
  require(std::wstring(text) == L"No button" && button_saved == win::CameraButtons{}, "Controller buttons start unbound");
  shortcut_command(editor, 681);
  require(button_capture == 1 && button_input.enabled(), "Selecting the controller field listens for the next controller press");
  GetDlgItemTextW(editor, 681, text, 256);
  require(std::wstring(text).find(L"Press and release a controller button") == 0, "The editor asks for a full controller press");
  const auto mask = current.manual_mask;
  // WinWing throttles report switch positions, such as an engine master OFF,
  // as permanently held buttons. They must never be picked up as the binding.
  press(engine_master);
  press(quadrant);
  require(button_capture == 1 && !button_draft[1].button, "A button going down alone does not set the binding");
  release(quadrant);
  require(button_capture == -1 && button_draft[1] == quadrant && !button_saved[1].button && current.manual_mask == mask,
          "The captured press becomes an unsaved binding and toggles nothing");
  require(!button_input.enabled(), "UI preview stops listening once the press is captured");
  GetDlgItemTextW(editor, 681, text, 256);
  require(std::wstring(text).find(L"Button 5 · ") == 0, "The captured binding names its button");
  shortcut_command(editor, 680);
  release(engine_master);
  require(button_capture == 0 && !button_draft[0].button, "A release without a press while waiting sets nothing");
  click(quadrant);
  shortcut_save();
  require(notice.find(L"different controller button") != std::wstring::npos && button_saved == win::CameraButtons{},
          "One button on two actions shows an error and saves nothing");
  shortcut_command(editor, 690);
  shortcut_save();
  win::CameraButtons loaded;
  require(button_saved[1] == quadrant && !button_saved[0].button && button_draft == button_saved &&
              win::load_camera_buttons(loaded, win::settings_override) && loaded == button_saved,
          "Save persists controller buttons in the application preferences folder");
  require(!button_input.enabled(), "UI preview never listens for saved controller buttons");
  click(quadrant);
  require(current.manual_mask == mask, "UI preview presses cannot toggle a camera");
  shortcut_command(editor, 682);
  shortcut_command(editor, 692);
  require(button_capture == -1 && !button_draft[2].button && !button_input.enabled(), "Clear cancels a pending button capture");
  shortcut_command(editor, 693);
  shortcut_command(editor, 681);
  close_shortcuts();
  require(button_draft == button_saved && button_capture == -1 && !button_input.enabled() && button_saved[1] == quadrant,
          "Leaving Setup discards unsaved button changes and stops waiting for a press");
}
void native_registration_checks() {
  using namespace win;
  // Reserve an unusual combination briefly; never synthesize user keystrokes or
  // register the user's configured shortcuts during validation.
  const CameraHotkeys fixture{{{VK_F24, MOD_CONTROL | MOD_ALT | MOD_SHIFT}, {}, {}}};
  constexpr int blocker = 890;
  require(RegisterHotKey(window, blocker, fixture[0].modifiers | MOD_NOREPEAT, fixture[0].key),
          "Reserve an isolated native fixture shortcut");
  CameraHotkeyRegistration other;
  require(other.configure(window, fixture, false) && other.conflicts(), "Windows registration conflict is surfaced");
  UnregisterHotKey(window, blocker);
  require(other.configure(window, fixture, false) && !other.conflicts(), "Reconfiguration recovers after a Windows conflict clears");
  other.clear();
  preview_ui = false;
  require(hotkey_registration.configure(window, fixture, false) && !hotkey_registration.conflicts(),
          "Hidden companion window owns its global shortcut");
  current.follow_taxi = 0;
  current.manual_mask = 0;
  current.taxi_request = current.taxi_selected_mask = current.taxi_desired_mask = 0;
  status.heartbeat = status.taxi_buttons_sample_ms = GetTickCount64();
  PostMessageW(window, WM_HOTKEY, CameraHotkeyFirstId, MAKELPARAM(fixture[0].modifiers, fixture[0].key));
  MSG message{};
  require(PeekMessageW(&message, window, WM_HOTKEY, WM_HOTKEY, PM_REMOVE), "Hidden window receives the hotkey action message");
  DispatchMessageW(&message);
  require(!IsWindowVisible(window) && current.manual_mask == 1, "Hidden companion dispatches the registered left action");
  const win::CameraButtons buttons{{{0x1234, 0xbead, 1}, {0x044f, 0x0405, 5}, {}, {}}};
  button_saved = button_draft = buttons;
  update_camera_button_input();
  require(button_input.enabled(), "Saved controller buttons listen in the background");
  press(buttons[1]);
  require(current.manual_mask == 3, "A bound controller button acts when it goes down");
  release(buttons[1]);
  require(current.manual_mask == 3, "Releasing a controller button does nothing");
  click(buttons[1]);
  require(current.manual_mask == 3, "Switch bounce does not toggle the display straight back");
  click(buttons[0]);
  require(current.manual_mask == 2, "Another action's button is not held back by the repeat window");
  click({0x044f, 0x0405, 6});
  require(current.manual_mask == 2, "Unbound controller buttons do nothing");
  button_saved = button_draft = {};
  update_camera_button_input();
  require(!button_input.enabled(), "Removing every button stops controller input");
  hotkey_saved = hotkey_draft = fixture;
  const auto dialog = shortcut_fixture();
  const auto editor = GetDlgItem(dialog, 620);
  SendMessageW(editor, WM_SETFOCUS, 0, 0);
  require(hotkey_editor_focused && hotkey_registration.action(CameraHotkeyFirstId, MAKELPARAM(fixture[0].modifiers, fixture[0].key)) < 0,
          "Focusing the native editor pauses global dispatch so it can capture an existing chord");
  require(RegisterHotKey(window, blocker, fixture[0].modifiers | MOD_NOREPEAT, fixture[0].key),
          "Editor focus actually releases the binding in Windows");
  UnregisterHotKey(window, blocker);
  SendMessageW(editor, WM_KILLFOCUS, reinterpret_cast<WPARAM>(GetDlgItem(dialog, 630)), 0);
  require(!hotkey_editor_focused && hotkey_registration.action(CameraHotkeyFirstId, MAKELPARAM(fixture[0].modifiers, fixture[0].key)) == 0,
          "Leaving the shortcut editor restores the saved binding");
  close_shortcuts();
  hotkey_registration.clear();
  require(RegisterHotKey(window, blocker, fixture[0].modifiers | MOD_NOREPEAT, fixture[0].key),
          "Shutdown releases the native combination for other apps");
  UnregisterHotKey(window, blocker);
  preview_ui = true;
}
}  // namespace
int main() {
  try {
    instance = GetModuleHandleW(nullptr);
    INITCOMMONCONTROLSEX common{sizeof(common), ICC_HOTKEY_CLASS};
    require(InitCommonControlsEx(&common), "Initialize native shortcut controls");
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpfnWndProc = host;
    type.lpszClassName = L"TaxiHotkeysFixture";
    require(RegisterClassW(&type), "Register own hidden fixture class");
    window = CreateWindowW(type.lpszClassName, L"Hidden shortcut controls", WS_POPUP, 0, 0, 1055, 750, nullptr, nullptr, instance, nullptr);
    require(window != nullptr, "Create own hidden shortcut window");
    dpi = 96;
    make_fonts();
    background_brush = CreateSolidBrush(Background);
    card_brush = CreateSolidBrush(Card);
    wchar_t repository[32768]{};
    require(GetCurrentDirectoryW(32768, repository), "Get test artifact directory");
    win::settings_override = std::wstring(repository) + L"\\build\\hotkeys-test-" + std::to_wstring(GetCurrentProcessId());
    require(CreateDirectoryW(win::settings_override.c_str(), nullptr), "Create isolated ignored settings fixture");
    registration_checks();
    persistence_checks();
    manual_intent_checks();
    aircraft_hotkey_intent_checks();
    ui_checks();
    button_ui_checks();
    native_registration_checks();
    hotkey_registration.clear();
    DestroyWindow(window);
    window = nullptr;
    for (const auto* profile : profiles::Catalog) {
      win::Settings saved;
      saved.profile = profile->id;
      DeleteFileW(win::settings_path(saved).c_str());
    }
    DeleteFileW((win::settings_override + L"\\settings.ini").c_str());
    DeleteFileW((win::settings_override + L"\\hotkeys.ini").c_str());
    DeleteFileW((win::settings_override + L"\\buttons.ini").c_str());
    RemoveDirectoryW((win::settings_override + L"\\profiles").c_str());
    RemoveDirectoryW(win::settings_override.c_str());
    std::printf("PASS camera shortcuts: %u registration, persistence, hidden-window, controller-button and manual-control checks.\n",
                checks);
    return 0;
  } catch (const std::exception& error) {
    hotkey_registration.clear();
    if (window)
      DestroyWindow(window);
    std::fprintf(stderr, "FAIL camera shortcuts: %s\n", error.what());
    return 1;
  }
}
