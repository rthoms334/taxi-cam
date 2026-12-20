#include "../../src/app/settings_store.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace taxi_camera;
using namespace taxi_camera::standalone;

namespace {
unsigned checks{};
std::wstring fixture_root;

void require(bool ok, const char* label) {
  ++checks;
  if (!ok)
    throw std::runtime_error(label);
}

// [display] keys of the retired lighting settings, with values that differ
// from what the camera views now always do.
constexpr std::pair<const wchar_t*, const wchar_t*> RetiredKeys[]{{L"camera_tone", L"0"},
                                                                  {L"automatic_exposure", L"0"},
                                                                  {L"exposure", L"-3"},
                                                                  {L"night_boost", L"7.5"},
                                                                  {L"night_boost_revision", L"1"}};

std::vector<char> contents(const std::wstring& path) {
  std::ifstream stream(std::filesystem::path(path), std::ios::binary);
  require(stream.is_open(), "Read isolated fixture file");
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

bool contains_utf16(const std::vector<char>& bytes, const std::wstring& text) {
  const auto* first = reinterpret_cast<const char*>(text.data());
  return std::search(bytes.begin(), bytes.end(), first, first + text.size() * sizeof(wchar_t)) != bytes.end();
}

void patch(const std::wstring& path, const wchar_t* section, const wchar_t* key, const wchar_t* value) {
  require(WritePrivateProfileStringW(section, key, value, path.c_str()), "Patch isolated fixture INI");
  WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
}

std::wstring ini(const std::wstring& path, const wchar_t* section, const wchar_t* key) {
  wchar_t value[256]{};
  GetPrivateProfileStringW(section, key, L"<missing>", value, 256, path.c_str());
  return value;
}

void select_fixture(const std::wstring& name) {
  settings_override = fixture_root + L"\\" + name;
  require(std::filesystem::create_directories(settings_override), "Create unique ignored settings fixture");
}

bool same_preferences(const Settings& a, const Settings& b) {
  return a.camera_rate == b.camera_rate && a.camera_mode == b.camera_mode && a.auto_profile == b.auto_profile &&
         a.speed_color == b.speed_color && a.nose_dot == b.nose_dot && a.tail_upper == b.tail_upper && a.tail_corner == b.tail_corner &&
         a.tail_inner == b.tail_inner && a.profile == b.profile && a.follow_taxi == b.follow_taxi && a.auto_detect == b.auto_detect &&
         a.calibration_budget == b.calibration_budget && a.mounts == b.mounts && a.day_brightness == b.day_brightness &&
         a.night_brightness == b.night_brightness;
}

Settings customized(const profiles::AircraftProfile& profile) {
  Settings value;
  require(load_settings(value, L"missing-installation", profile.id), "Load missing profile with defaults");
  value.enabled = 0;
  value.auto_profile = 0;
  value.follow_taxi = 0;
  value.auto_detect = 0;
  value.camera_rate = 10;
  value.camera_mode = static_cast<UINT>(taxi_camera::CameraMode::smooth);
  value.calibration_budget = 2048;
  value.day_brightness = -1.25f;
  value.night_brightness = 0.5f;
  value.speed_color = {0.125f, 0.5f, 0.875f};
  value.nose_dot = {0.125f, 0.75f};
  value.tail_upper = {0.25f, 0.625f};
  value.tail_corner = {0.375f, 0.5f};
  value.tail_inner = {0.4375f, 0.25f};
  value.mounts[0] = {1.25, 2.5, 3.75, -12.5, 4.25, 0.75};
  value.mounts[1] = {-2.25, 5.5, -7.75, -25.5, 1.75, 0.875};
  value.mounts[2] = value.mounts[1];
  value.mounts[3] = {0.5, 2.25, 8.75, -9.5, 179.5, 1.125};  // The door camera.
  require(valid_settings(value), "Custom fixture preferences are valid");
  return value;
}

// A profile as builds with the lighting settings saved it, plus keys this
// build does not know.
std::wstring older_profile(const Settings& value) {
  require(save_settings(value), "Save isolated profile fixture");
  const auto path = settings_path(value);
  for (const auto& [key, saved] : RetiredKeys)
    patch(path, L"display", key, saved);
  patch(path, L"display", L"future_display_preference", L"keep display value");
  patch(path, L"future_section", L"unrelated", L"keep section value");
  return path;
}

void missing_rate_uses_shipped_default_without_rewriting_saved_fifteen() {
  select_fixture(L"camera-rate-default");
  auto saved = customized(profiles::A380);
  saved.camera_rate = 15;
  require(save_settings(saved), "Save an existing 15 fps profile");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.camera_rate == 15 && loaded.mounts == saved.mounts,
          "An already-saved 15 fps preference is left unchanged");
  const auto path = settings_path(saved);
  patch(path, L"display", L"camera_rate", nullptr);
  require(ini(path, L"display", L"camera_rate") == L"<missing>", "camera_rate key removed from isolated profile");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.camera_rate == taxi_camera::kDefaultCameraRate &&
              loaded.mounts == saved.mounts,
          "A profile with no camera_rate key uses the shipped default of 10");
  require(!contains_utf16(contents(path), L"camera_rate="), "Loading a missing rate must not write a rate key");
}

void camera_mode_persists_and_migrates() {
  select_fixture(L"camera-mode");
  auto saved = customized(profiles::A380);
  require(save_settings(saved), "Save a profile for camera modes");
  Settings loaded;
  const auto path = settings_path(saved);
  // Keys of the removed parked floor, dynamic tail rate and First camera only
  // test are ignored and dropped by the next save.
  patch(path, L"display", L"parked_rate", L"2");
  patch(path, L"display", L"parked_rate_revision", L"1");
  patch(path, L"display", L"dynamic_tail", L"1");
  patch(path, L"display", L"single_camera", L"1");
  require(load_settings(loaded, L"missing-installation", saved.profile) && same_preferences(loaded, saved) &&
              loaded.retired_single_camera == 0 && save_settings(saved) && ini(path, L"display", L"parked_rate") == L"<missing>" &&
              ini(path, L"display", L"parked_rate_revision") == L"<missing>" && ini(path, L"display", L"dynamic_tail") == L"<missing>" &&
              ini(path, L"display", L"single_camera") == L"<missing>",
          "Removed parked floor, dynamic tail and single camera keys were not ignored and dropped");
  // Camera mode: saved per profile; profiles from before modes map their rate.
  using taxi_camera::CameraMode;
  const auto mode = [](CameraMode value) { return static_cast<UINT>(value); };
  require(ini(path, L"display", L"camera_mode") == std::to_wstring(saved.camera_mode), "Camera mode saved");
  saved.camera_mode = mode(CameraMode::smooth);
  require(save_settings(saved) && load_settings(loaded, L"missing-installation", saved.profile) &&
              loaded.camera_mode == mode(CameraMode::smooth),
          "A saved camera mode is kept");
  patch(path, L"display", L"camera_mode", nullptr);
  const std::pair<const wchar_t*, CameraMode> legacy[]{
      {L"5", CameraMode::performance}, {L"10", CameraMode::automatic}, {L"15", CameraMode::custom}, {L"30", CameraMode::custom}};
  for (const auto& [rate, expected] : legacy) {
    patch(path, L"display", L"camera_rate", rate);
    require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.camera_mode == mode(expected) &&
                loaded.camera_rate == static_cast<UINT>(std::wcstoul(rate, nullptr, 10)),
            "A profile from before camera modes did not map its saved rate");
  }
  patch(path, L"display", L"camera_mode", L"7");
  patch(path, L"display", L"camera_rate", L"10");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.camera_mode == mode(CameraMode::automatic),
          "An unknown camera mode did not fall back like a missing key");
  // Camera weather is always on: a camera_weather key saved by a build that
  // had the setting is ignored and dropped by the next save.
  patch(path, L"display", L"camera_weather", L"0");
  patch(path, L"display", L"camera_weather_revision", L"1");
  require(load_settings(loaded, L"missing-installation", saved.profile) && save_settings(saved) &&
              ini(path, L"display", L"camera_weather") == L"<missing>" && ini(path, L"display", L"camera_weather_revision") == L"<missing>",
          "A saved camera_weather key was not ignored and dropped");
}

// Camera brightness: 0 when missing, saved per profile, and a hand edit out of
// range or off a step is snapped instead of rejecting the calibration file.
void camera_brightness_persists_and_snaps() {
  using namespace taxi_camera;
  require(valid_camera_brightness(0) && valid_camera_brightness(-4) && valid_camera_brightness(2) && valid_camera_brightness(-1.25f) &&
              !valid_camera_brightness(-4.25f) && !valid_camera_brightness(2.25f) && !valid_camera_brightness(0.1f) &&
              !valid_camera_brightness(NAN),
          "Brightness is -4 to +2 EV in 0.25 steps");
  require(snap_camera_brightness(-9) == -4 && snap_camera_brightness(7) == 2 && snap_camera_brightness(0.3) == 0.25f &&
              snap_camera_brightness(NAN) == 0,
          "Brightness snaps into range and onto a step");
  require(camera_brightness_ev(-1, 1, 0) == -1 && camera_brightness_ev(-1, 1, 1) == 1 && camera_brightness_ev(-1, 1, 0.5) == 0 &&
              camera_brightness_ev(-1, 1, 7) == 1 && camera_brightness_ev(-1, 1, NAN) == -1,
          "Day and night brightness blend by darkness");
  require(ambient_darkness(4000) == 0 && ambient_darkness(1e6) == 0 && ambient_darkness(1) == 1 && ambient_darkness(0) == 1,
          "Ambient 4000 is day and 1 is night");
  select_fixture(L"camera-brightness");
  auto saved = customized(profiles::Pmdg777300ER);
  require(save_settings(saved), "Save a profile with camera brightness");
  const auto path = settings_path(saved);
  require(ini(path, L"display", L"day_brightness") == L"-1.25" && ini(path, L"display", L"night_brightness") == L"0.5",
          "Save writes both brightness keys");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", saved.profile) && same_preferences(loaded, saved), "Brightness survives a save");
  patch(path, L"display", L"day_brightness", nullptr);
  patch(path, L"display", L"night_brightness", L"9");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.day_brightness == 0 && loaded.night_brightness == 2 &&
              loaded.mounts == saved.mounts,
          "A missing brightness is 0 and an out-of-range one is clamped");
  // The absolute exposure of 0.9.50 and earlier is not read as a brightness.
  patch(path, L"display", L"night_brightness", nullptr);
  patch(path, L"display", L"exposure", L"-8.8");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.day_brightness == 0 && loaded.night_brightness == 0,
          "A retired exposure key does not become a brightness");
}

// The camera views always take the main view's lighting: the keys of the
// retired lighting and exposure settings are ignored on every aircraft and
// dropped by the next save; everything else in the profile is kept.
void retired_lighting_keys_are_ignored() {
  select_fixture(L"retired-lighting");
  for (const auto* profile : profiles::Catalog) {
    const auto expected = customized(*profile);
    const auto path = older_profile(expected);
    const auto selection = settings_override + L"\\settings.ini";
    patch(selection, L"display", L"exposure_revision", L"1");
    const auto global_before = contents(selection);
    const auto before = contents(path);
    Settings loaded;
    require(load_settings(loaded, L"missing-installation", profile->id) && same_preferences(loaded, expected),
            "Retired lighting keys do not change the loaded preferences");
    require(contents(path) == before && contents(selection) == global_before, "Loading does not rewrite the profile or settings.ini");
    require(save_settings(loaded), "Save the profile again");
    for (const auto& [key, saved] : RetiredKeys)
      require(ini(path, L"display", key) == L"<missing>", "A save drops the retired lighting keys");
    require(ini(path, L"display", L"future_display_preference") == L"<missing>",
            "A save writes the profile from the known preferences only");
    require(load_settings(loaded, L"missing-installation", profile->id) && same_preferences(loaded, expected),
            "Preferences survive the save");
  }
}

// enabled is runtime connection state: a save does not write it, and a
// [service] enabled key saved by an earlier version, even an invalid one, is
// ignored and dropped by the next save.
void saved_enabled_key_is_ignored() {
  select_fixture(L"retired-enabled");
  const auto saved = customized(profiles::A380);
  require(save_settings(saved), "Save a profile with the connection off");
  const auto path = settings_path(saved);
  require(ini(path, L"service", L"enabled") == L"<missing>", "A save does not write the connection state");
  for (const wchar_t* value : {L"0", L"7"}) {
    patch(path, L"service", L"enabled", value);
    Settings loaded;
    require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.enabled == Settings{}.enabled &&
                same_preferences(loaded, saved),
            "A saved enabled key does not change the loaded settings");
    require(save_settings(loaded) && ini(path, L"service", L"enabled") == L"<missing>", "A save drops the saved enabled key");
  }
}

// [bindings]: each bound action's L:var and trigger, per aircraft. A name that
// is not a valid L:var leaves only its own action unbound.
void lvar_bindings_persist() {
  select_fixture(L"lvar-bindings");
  auto saved = customized(profiles::A380);
  std::strcpy(saved.lvar_bindings[1].name, "S_PED_COCKPIT_DOOR_VIDEO");
  std::strcpy(saved.lvar_bindings[3].name, "I_OH_COCKPIT_DOOR_VIDEO");
  saved.lvar_bindings[3].trigger = static_cast<std::uint32_t>(LvarTrigger::latched);
  std::strcpy(saved.lvar_bindings[4].name, "A32NX_ECAM_SD_CURRENT_PAGE_INDEX");
  saved.lvar_bindings[4].trigger = lvar_equals_trigger(15);
  require(save_settings(saved), "Save a profile with L:var bindings");
  const auto path = settings_path(saved);
  require(ini(path, L"bindings", L"right") == L"S_PED_COCKPIT_DOOR_VIDEO" && ini(path, L"bindings", L"right_trigger") == L"momentary" &&
              ini(path, L"bindings", L"sd_trigger") == L"latched" && ini(path, L"bindings", L"left") == L"<missing>" &&
              ini(path, L"bindings", L"door_trigger") == L"equals" && ini(path, L"bindings", L"door_value") == L"15" &&
              ini(path, L"bindings", L"sd_value") == L"<missing>",
          "Only bound actions are written, an equals binding with its value");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", saved.profile) && same_preferences(loaded, saved) &&
              std::memcmp(&loaded.lvar_bindings, &saved.lvar_bindings, sizeof(saved.lvar_bindings)) == 0,
          "Bindings survive a save");
  patch(path, L"bindings", L"left", L"L:A32NX_TAXI");
  patch(path, L"bindings", L"right", L"BAD NAME");
  require(load_settings(loaded, L"missing-installation", saved.profile) && std::strcmp(loaded.lvar_bindings[0].name, "A32NX_TAXI") == 0 &&
              loaded.lvar_bindings[0].trigger == 0 && !loaded.lvar_bindings[1].name[0] &&
              std::strcmp(loaded.lvar_bindings[3].name, "I_OH_COCKPIT_DOOR_VIDEO") == 0,
          "A hand-edited L: prefix is dropped and an unsafe name unbinds only its action");
  require(loaded.lvar_bindings[4].trigger == lvar_equals_trigger(15), "An equals binding loads with its value");
  patch(path, L"bindings", L"door_value", L"1.5");
  require(load_settings(loaded, L"missing-installation", saved.profile) &&
              loaded.lvar_bindings[4].trigger == static_cast<std::uint32_t>(LvarTrigger::momentary),
          "An equals binding without a whole value falls back to momentary");
}

// Each camera's look sits with its mount: film grain on every camera by
// default, black and white nowhere; a saved choice is kept and a bad value
// keeps that camera's default.
void camera_looks_persist() {
  select_fixture(L"camera-looks");
  auto saved = customized(profiles::Pmdg777);
  require(saved.film_grain == CameraLookMask && saved.black_and_white == 0, "A fresh profile gives every camera film grain, in colour");
  saved.film_grain = 1u << 0;
  saved.black_and_white = 1u << 1 | 1u << profiles::DoorFeed;
  require(save_settings(saved), "Save a profile with camera looks");
  const auto path = settings_path(saved);
  require(ini(path, L"nose", L"film_grain") == L"1" && ini(path, L"door", L"film_grain") == L"0" &&
              ini(path, L"tail", L"black_and_white") == L"1" && ini(path, L"door", L"black_and_white") == L"1" &&
              ini(path, L"wing_right", L"black_and_white") == L"0",
          "Each camera's section holds its looks");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", saved.profile) && same_preferences(loaded, saved) &&
              loaded.film_grain == saved.film_grain && loaded.black_and_white == saved.black_and_white,
          "Camera looks survive a save");
  patch(path, L"door", L"film_grain", L"2");
  patch(path, L"nose", L"black_and_white", L"yes");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.film_grain == (1u << 0 | 1u << profiles::DoorFeed) &&
              loaded.black_and_white == saved.black_and_white,
          "An unreadable look keeps that camera's default");
  auto invalid = saved;
  invalid.film_grain = 1u << profiles::CameraViews;
  require(!valid_settings(invalid), "A look for a camera that does not exist is refused");
}

// Every aircraft keeps the door camera's mount in [door] and its display and
// picture in [door_camera]; the third mount stays [wing_right].
void door_camera_persists() {
  select_fixture(L"door-camera");
  auto saved = customized(profiles::A380);
  // Two displays: without the system display the A380X places by default.
  require(std::strcmp(saved.display_override.textures[2], "@sdv2") == 0 && saved.door_side == 2,
          "A fresh A380X starts its door camera on its system display");
  saved.display_override = {};
  saved.door_side = 1;
  saved.door_live = 1;
  saved.door_on = 1;
  require(save_settings(saved), "Save a profile with a door camera");
  const auto path = settings_path(saved);
  require(ini(path, L"door", L"yaw") == L"179.5" && ini(path, L"door_camera", L"display") == L"1" &&
              ini(path, L"door_camera", L"live") == L"1" && ini(path, L"wing_right", L"yaw") == L"1.75",
          "The door camera has its own sections");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", saved.profile) && same_preferences(loaded, saved) && loaded.door_side == 1 &&
              loaded.door_live == 1 && !loaded.door_on,
          "It survives a save; turning it on is not saved");
  patch(path, L"door_camera", L"display", L"2");
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.door_side == DoorSideNone,
          "A side the aircraft does not have leaves it without a display");
  // A file saved before the door camera has no [door].
  patch(path, L"door", L"right", nullptr);
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.mounts[3] == profiles::A380XDoorMount &&
              loaded.mounts[2] == saved.mounts[2],
          "An older file starts the door camera from the aircraft's default");
  auto wing = customized(profiles::Pmdg777300ER);
  wing.door_side = 2;
  require(save_settings(wing), "Save a 777 profile with a door camera");
  const auto wing_path = settings_path(wing);
  require(ini(wing_path, L"wing_right", L"yaw") == L"1.75" && ini(wing_path, L"door", L"yaw") == L"179.5" &&
              ini(wing_path, L"door_camera", L"display") == L"2",
          "The 777 keeps its right wing camera and has a door camera on its lower DU");
  // Without a saved display the door camera starts on the lower display of an
  // aircraft that has one, and on none elsewhere.
  patch(wing_path, L"door_camera", L"display", nullptr);
  require(load_settings(loaded, L"missing-installation", wing.profile) && loaded.door_side == 2,
          "The 777 door camera defaults to the lower DU");
  require(load_settings(loaded, L"missing-installation", profiles::Pmdg777.id) && loaded.door_side == 2 &&
              loaded.mounts[3] == profiles::Pmdg777DoorMount,
          "A fresh 777-200ER starts from its shipped door camera");
  require(load_settings(loaded, L"missing-installation", profiles::AerosoftA346.id) && loaded.door_side == 2,
          "A fresh A340-600 profile starts its door camera on the lower ECAM");
  patch(path, L"door_camera", L"display", nullptr);
  require(load_settings(loaded, L"missing-installation", saved.profile) && loaded.door_side == 2 &&
              std::strcmp(loaded.display_override.textures[2], "@sdv2") == 0 && loaded.display_override.areas[2].bottom == 664 &&
              loaded.display_override.areas[2].right == 768 && valid_settings(loaded),
          "The A380X places its system display above its bottom strip as the lower display for the door camera");
  require(std::strcmp(loaded.lvar_bindings[CameraDoor].name, "A32NX_ECAM_SD_CURRENT_PAGE_INDEX") == 0 &&
              loaded.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(15) && loaded.black_and_white == 0,
          "The A380X's VIDEO page turns its door camera on, in colour");
  require(load_settings(loaded, L"missing-installation", profiles::IniA343.id) && loaded.door_side == 2 &&
              loaded.display_override.areas[2].left == 780 && loaded.display_override.areas[2].top == 1560 &&
              loaded.display_override.areas[2].right == 1560 && loaded.display_override.areas[2].bottom == 2210 &&
              loaded.mounts[3] == profiles::IniA343DoorMount &&
              std::strcmp(loaded.lvar_bindings[CameraDoor].name, "INI_ECAM_ACTIVE_PAGE") == 0 &&
              loaded.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(15) && !loaded.door_live && valid_settings(loaded),
          "The iniBuilds A340-300 starts its door camera on its lower ECAM above the bottom strip, on its VIDEO page, as a snapshot");
  require(load_settings(loaded, L"missing-installation", profiles::AerosoftA346.id) && loaded.door_side == 2 &&
              loaded.display_override.areas[2].left == 1529 && loaded.display_override.areas[2].top == 1230 &&
              loaded.display_override.areas[2].right == 2279 && loaded.display_override.areas[2].bottom == 1873 &&
              loaded.mounts[3] == profiles::A346DoorMount && !loaded.lvar_bindings[CameraDoor].name[0] && valid_settings(loaded),
          "The Aerosoft A340-600 starts its door camera on its lower ECAM above the bottom strip, with no cockpit switch");
  {
    // That area is the lower ECAM's display area: its lower taxi camera draws
    // above the strip too.
    profiles::publish_override(profiles::base_profile(loaded.profile), loaded.display_override, loaded.door_side);
    const auto* published = profiles::find(loaded.profile);
    require(published && published->display_regions[2].bottom == 1873 && published->display_regions[2].top == 1230,
            "The A340-600's lower taxi camera shares the door camera's area above the strip");
    profiles::publish_override(profiles::base_profile(loaded.profile), {}, DoorSideNone);
  }
  require(profiles::A380.mounts[3] == profiles::A380XDoorMount && profiles::IniA380.mounts[3] == profiles::IniA380DoorMount &&
              std::strcmp(profiles::IniA380.door_lvar, "INI_ECAM_ACTIVE_PAGE") == 0,
          "The two A380s ship their own door cameras");
  for (const auto& [a350, door] :
       {std::pair{&profiles::A359, profiles::A350DoorMount}, std::pair{&profiles::A35K, profiles::A35KDoorMount}}) {
    require(load_settings(loaded, L"missing-installation", a350->id) && loaded.door_side == 2 &&
                std::strcmp(loaded.display_override.textures[2], "@DU_A350#2/6") == 0 && loaded.display_override.areas[2].left == 11 &&
                loaded.display_override.areas[2].top == 402 && loaded.display_override.areas[2].right == 671 &&
                loaded.display_override.areas[2].bottom == 875 && loaded.mounts[3] == door && valid_settings(loaded),
            "Each A350 places its centre display, inside the system page only, for the door camera");
    require(std::strcmp(loaded.lvar_bindings[CameraDoor].name, "INI_ECAM_ACTIVE_PAGE") == 0 &&
                loaded.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(16),
            "Each A350's VIDEO key turns its door camera on");
  }
  require(load_settings(loaded, L"missing-installation", profiles::IniA380.id) && loaded.door_side == 2 &&
              std::strcmp(loaded.display_override.textures[2], "@DU#3/6") == 0 && loaded.display_override.areas[2].top == 84 &&
              loaded.display_override.areas[2].bottom == 655 && loaded.mounts[3] == profiles::IniA380DoorMount && valid_settings(loaded),
          "The iniBuilds A380 places the VIDEO page picture of its system display, with its shipped door camera");
  require(std::strcmp(loaded.lvar_bindings[CameraDoor].name, "INI_ECAM_ACTIVE_PAGE") == 0 &&
              loaded.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(16) && loaded.black_and_white == 1u << profiles::DoorFeed &&
              loaded.film_grain == CameraLookMask,
          "The iniBuilds A380's VIDEO page turns its door camera on, in black and white");
  {
    // Its door camera saved: the user's binding and look stay theirs.
    auto own = loaded;
    own.lvar_bindings[CameraDoor] = {};
    own.black_and_white = 0;
    require(save_settings(own) && load_settings(loaded, L"missing-installation", profiles::IniA380.id) &&
                !loaded.lvar_bindings[CameraDoor].name[0] && loaded.black_and_white == 0,
            "A saved iniBuilds A380 door camera keeps an unbound switch and its colour");
  }
  for (const auto* profile : profiles::Catalog)
    require(load_settings(loaded, L"missing-installation", profile->id) && loaded.door_side == 2,
            "Every built-in aircraft starts its door camera on a lower display");
}

// Saved aircraft's Reset displays and Factory reset of a built-in aircraft.
// The first fixture is issue 184's iniBuilds A380 file: no displays, door
// camera none, its VIDEO key latched.
void built_in_resets() {
  select_fixture(L"built-in-resets");
  const auto selection = settings_override + L"\\settings.ini";
  Settings other;
  require(load_settings(other, L"missing-installation", profiles::A359.id) && save_settings(other), "Select the A350 first");
  Settings broken;
  require(load_settings(broken, L"missing-installation", profiles::IniA380.id), "Load the shipped iniBuilds A380");
  broken.display_override = {};
  broken.door_side = DoorSideNone;
  broken.lvar_bindings[CameraDoor].trigger = static_cast<std::uint32_t>(LvarTrigger::latched);
  std::strcpy(broken.lvar_bindings[CameraLeft].name, "MY_LEFT_CAMERA");
  broken.mounts[0][1] = 3.25;
  broken.mounts[profiles::DoorFeed][4] = 90;
  broken.nose_dot = {0.125f, 0.5f};
  broken.day_brightness = -1.25f;
  broken.camera_mode = static_cast<UINT>(CameraMode::smooth);
  broken.black_and_white = 0;
  broken.manual_mask = 1;
  broken.enabled = 0;
  require(save_settings(broken, false), "Save the issue 184 file without selecting it");
  require(std::stoul(ini(selection, L"aircraft", L"profile")) == profiles::A359.id, "Saving without selecting keeps the selection");
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", profiles::IniA380.id) && loaded.door_side == DoorSideNone &&
              !loaded.display_override.textures[2][0],
          "A saved file never gets the shipped door camera back by itself");
  Settings shipped;
  require(load_settings(shipped, L"missing-installation", profiles::IniA380.id, {}, nullptr, true) && shipped.door_side == 2 &&
              std::strcmp(shipped.display_override.textures[2], "@DU#3/6") == 0 && shipped.mounts == profiles::IniA380.mounts,
          "A shipped load ignores the saved file");

  auto soft = loaded;
  soft.enabled = 0;
  soft.manual_mask = 1;
  require(reset_settings(soft, SettingsReset::displays) && soft.door_side == 2 &&
              std::strcmp(soft.display_override.textures[2], "@DU#3/6") == 0 && soft.display_override.areas[2].top == 84 &&
              soft.display_override.areas[2].bottom == 655 && soft.display_override.areas[2].right == 768 &&
              std::strcmp(soft.lvar_bindings[CameraDoor].name, "INI_ECAM_ACTIVE_PAGE") == 0 &&
              soft.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(16) && valid_settings(soft),
          "Reset displays brings back the iniBuilds A380's system display, its area and its VIDEO key");
  require(soft.mounts == loaded.mounts && soft.nose_dot == loaded.nose_dot && soft.day_brightness == loaded.day_brightness &&
              soft.camera_mode == loaded.camera_mode && soft.black_and_white == 0 &&
              std::strcmp(soft.lvar_bindings[CameraLeft].name, "MY_LEFT_CAMERA") == 0 && soft.enabled == 0 && soft.manual_mask == 1,
          "Reset displays keeps camera positions, guides, looks, other choices and the session");
  require(save_settings(soft, false) && load_settings(loaded, L"missing-installation", profiles::IniA380.id) && loaded.door_side == 2 &&
              std::strcmp(loaded.display_override.textures[2], "@DU#3/6") == 0 &&
              loaded.lvar_bindings[CameraDoor].trigger == lvar_equals_trigger(16) && loaded.mounts == soft.mounts,
          "Reset displays saves");

  auto factory = loaded;
  require(reset_settings(factory, SettingsReset::factory) && factory.door_side == 2 && factory.mounts == shipped.mounts &&
              factory.nose_dot == shipped.nose_dot && factory.tail_inner_right == shipped.tail_inner_right && factory.day_brightness == 0 &&
              factory.camera_mode == shipped.camera_mode && factory.black_and_white == 1u << profiles::DoorFeed &&
              factory.film_grain == CameraLookMask && !factory.lvar_bindings[CameraLeft].name[0] &&
              std::memcmp(&factory.lvar_bindings, &shipped.lvar_bindings, sizeof(LvarBindings)) == 0 &&
              factory.display_override.areas[2].top == 84 && factory.follow_taxi == shipped.follow_taxi && valid_settings(factory),
          "Factory reset brings back everything the iniBuilds A380 ships with");
  require(save_settings(factory, false) && load_settings(loaded, L"missing-installation", profiles::IniA380.id) &&
              loaded.mounts == shipped.mounts && loaded.door_side == 2 && !loaded.lvar_bindings[CameraLeft].name[0],
          "Factory reset saves");
  require(std::stoul(ini(selection, L"aircraft", L"profile")) == profiles::A359.id, "Resets of another aircraft keep the selection");

  // A door camera on another display, or none, starts off after a reset.
  auto moved = loaded;
  moved.door_side = 0;
  moved.door_on = 1;
  require(reset_settings(moved, SettingsReset::displays) && moved.door_side == 2 && moved.door_on == 0,
          "A door camera moved by a reset starts off");
  // Every built-in aircraft's Reset displays keeps its shipped lower display
  // (Use default displays uses it), and a set-up aircraft has no reset.
  for (const auto* profile : profiles::Catalog) {
    Settings value;
    require(load_settings(value, L"missing-installation", profile->id), "Load a built-in aircraft");
    value.display_override = {};
    value.door_side = DoorSideNone;
    require(reset_settings(value, SettingsReset::displays) && value.door_side == 2 && valid_settings(value),
            "Every built-in aircraft's Reset displays puts its door camera back on a lower display");
    require(!profile->door_lower_texture[0] || std::strcmp(value.display_override.textures[2], profile->door_lower_texture) == 0,
            "Reset displays places the lower display the aircraft ships with");
  }
  Settings set_up;
  set_up.profile = profiles::DiscoveredProfileId;
  require(!reset_settings(set_up, SettingsReset::factory) && !reset_settings(set_up, SettingsReset::displays),
          "A set-up aircraft ships no settings to reset to");
  // A saved file that fails validation cannot be loaded, but the shipped load
  // Factory reset starts from never reads it.
  const auto ini_path = settings_override + L"\\profiles\\ini-a380.ini";
  patch(ini_path, L"guides", L"nose_dot_x", L"0.9");
  require(!load_settings(loaded, L"missing-installation", profiles::IniA380.id), "An invalid saved file is refused");
  require(load_settings(loaded, L"missing-installation", profiles::IniA380.id, {}, nullptr, true) &&
              reset_settings(loaded, SettingsReset::factory) && save_settings(loaded, false) &&
              load_settings(loaded, L"missing-installation", profiles::IniA380.id) && loaded.nose_dot == shipped.nose_dot,
          "Factory reset repairs a saved file that cannot be loaded");
}

void rejected_preferences_are_left_unchanged() {
  select_fixture(L"invalid-preferences");
  const auto expected = customized(profiles::A359);
  const auto path = older_profile(expected);
  patch(path, L"nose", L"lens", L"0.01");
  const auto before = contents(path);
  const auto selection_before = contents(settings_override + L"\\settings.ini");
  Settings caller = expected;
  caller.camera_rate = 30;
  caller.route_request = 123;
  caller.calibration_mask = 2;
  const auto caller_before = caller;
  require(!load_settings(caller, L"missing-installation", expected.profile), "Invalid calibration rejects profile load");
  require(same_preferences(caller, caller_before) && caller.route_request == caller_before.route_request &&
              caller.calibration_mask == caller_before.calibration_mask,
          "Invalid profile leaves caller preferences and session state unchanged");
  require(contents(path) == before, "Invalid profile is not rewritten");
  require(contents(settings_override + L"\\settings.ini") == selection_before, "Rejected load preserves global settings");
}

struct LocalAppDataOverride {
  std::wstring original;
  bool existed{};
  explicit LocalAppDataOverride(const std::wstring& directory) {
    wchar_t value[32768]{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", value, 32768);
    require(length < 32768, "Read existing process-local application data path");
    existed = length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    original.assign(value, length);
    require(SetEnvironmentVariableW(L"LOCALAPPDATA", directory.c_str()), "Redirect only this test process for legacy import");
  }
  ~LocalAppDataOverride() { SetEnvironmentVariableW(L"LOCALAPPDATA", existed ? original.c_str() : nullptr); }
};

void legacy_import_preserves_original() {
  const auto local = fixture_root + L"\\legacy-import";
  require(std::filesystem::create_directories(local + L"\\380 Taxi Cam"), "Create isolated legacy application directory");
  LocalAppDataOverride environment(local);
  settings_override = local + L"\\380 Taxi Cam";
  auto expected = customized(profiles::A359);
  const auto legacy_path = older_profile(expected);
  const auto original = contents(legacy_path);
  const auto original_selection = contents(settings_override + L"\\settings.ini");
  settings_override.clear();
  // Legacy profile import does not import the separate global automatic-selection preference.
  expected.auto_profile = 1;
  Settings loaded;
  require(load_settings(loaded, L"missing-installation", expected.profile) && same_preferences(loaded, expected),
          "Legacy renamed-application profile imports calibration and preferences");
  const auto imported_path = settings_path(loaded);
  require(imported_path != legacy_path && contents(imported_path) == original,
          "The imported profile is a copy in the current application directory");
  require(contents(legacy_path) == original, "Legacy import never modifies the original profile");
  require(contents(local + L"\\380 Taxi Cam\\settings.ini") == original_selection, "Legacy global settings remain untouched");
  require(ini(imported_path, L"future_section", L"unrelated") == L"keep section value", "Legacy unknown preferences survive import");
}

void sibling_variant_matching() {
  const std::string fnx_320_cfm = "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_CFM_SL";
  const std::string fnx_320_iae = "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_IAE_SL";
  const std::string fnx_321_iae = "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_321_IAE_WF";
  const std::string fnx_321_cfm_sc = "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_321_CFM_SL_SC";
  const std::string pmdg_738 = "SimObjects/Airplanes/PMDG_738/presets/pmdg/738_BW";

  // Single sibling in the same airplane family.
  require(best_sibling_variant(fnx_320_iae, {fnx_320_cfm}) == fnx_320_cfm, "Picks the sole saved sibling in the same family");
  // Subtype prefix beats shorter/different fuselage length.
  require(best_sibling_variant(fnx_321_cfm_sc, {fnx_320_iae, fnx_321_iae}) == fnx_321_iae,
          "Prefers longest common prefix (FNX_321_* over FNX_320_*)");
  // Tie on prefix length prefers shortest variant name, then lexicographical order.
  require(best_sibling_variant(
              "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_319_CFM",
              {"SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_CFM_SL", "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_321_WF",
               "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_WF"}) == "SimObjects/Airplanes/FNX_32X/presets/fnx/FNX_320_WF",
          "Breaks prefix ties by shortest name then lexicographical order");
  // Case-insensitive family and prefix matching.
  require(best_sibling_variant("simobjects/airplanes/fnx_32x/presets/fnx/fnx_321_cfm_wf", {fnx_320_cfm, fnx_321_iae}) == fnx_321_iae,
          "Matches family and prefix case-insensitively");
  // Excludes target itself (even with different case or full aircraft.CFG path).
  require(best_sibling_variant(fnx_320_cfm, {fnx_320_cfm}).empty(), "Excludes target itself");
  require(best_sibling_variant("SimObjects\\Airplanes\\fnx_32x\\presets\\fnx\\fnx_320_cfm_sl\\config\\aircraft.CFG", {fnx_320_cfm}).empty(),
          "Excludes target when matched via full aircraft.CFG path and different case");
  // Excludes variants from a different airplane family.
  require(best_sibling_variant(fnx_320_cfm, {pmdg_738}).empty(), "Ignores saved variants from a different airplane family");
  // Empty and invalid targets return empty.
  require(best_sibling_variant("", {fnx_320_cfm}).empty(), "Empty target returns empty");
  require(best_sibling_variant("not-a-simobject-path", {fnx_320_cfm}).empty(), "Invalid target returns empty");
  require(best_sibling_variant(fnx_320_cfm, {}).empty(), "Empty saved list returns empty");

  // has_discovered_variant checks only the variant's own variant.ini, ignoring
  // the shared family layout.ini fallback.
  select_fixture(L"has-discovered-variant");
  Settings saved_sibling;
  require(load_settings(saved_sibling, L"missing-installation", profiles::A380.id), "Load baseline defaults for sibling fixture");
  saved_sibling.profile = profiles::DiscoveredProfileId;
  profiles::DiscoveredLayout layout{};
  std::strcpy(layout.key, fnx_320_cfm.c_str());
  layout.sides = 2;
  layout.padding = {0, 0, 0, 0};
  std::strcpy(layout.textures[0], "VCockpit01");
  std::strcpy(layout.textures[1], "VCockpit02");
  layout.shapes[0] = {1024, 1024, 1};
  layout.shapes[1] = {1024, 1024, 1};
  saved_sibling.discovered = layout;
  require(save_settings(saved_sibling), "Save discovered sibling and family layout.ini");
  require(GetFileAttributesW(discovered_layout_path(fnx_321_iae).c_str()) != INVALID_FILE_ATTRIBUTES, "Family layout.ini exists");
  profiles::DiscoveredLayout fallback{};
  require(load_discovered_layout(fnx_321_iae, fallback), "load_discovered_layout still falls back to family layout.ini");
  require(has_discovered_variant(fnx_320_cfm), "has_discovered_variant is true for saved sibling");
  require(!has_discovered_variant(fnx_321_iae), "has_discovered_variant is false for unsaved sibling despite family layout.ini");
}
}  // namespace

int main() {
  try {
    wchar_t repository[32768]{};
    const auto length = GetCurrentDirectoryW(32768, repository);
    require(length && length < 32768, "Locate working directory for ignored fixture files");
    fixture_root = std::wstring(repository) + L"\\build\\settings-store-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                   std::to_wstring(GetTickCount64());
    require(std::filesystem::create_directories(fixture_root), "Create ignored test root");
    require(Settings{}.camera_rate == taxi_camera::kDefaultCameraRate &&
                Settings{}.camera_mode == static_cast<UINT>(taxi_camera::kDefaultCameraMode) && valid_settings(Settings{}),
            "The shipped camera rate is ten and the default mode is Auto");
    missing_rate_uses_shipped_default_without_rewriting_saved_fifteen();
    camera_mode_persists_and_migrates();
    camera_brightness_persists_and_snaps();
    retired_lighting_keys_are_ignored();
    saved_enabled_key_is_ignored();
    lvar_bindings_persist();
    camera_looks_persist();
    door_camera_persists();
    built_in_resets();
    rejected_preferences_are_left_unchanged();
    legacy_import_preserves_original();
    sibling_variant_matching();
    settings_override.clear();
    std::printf("PASS: %u settings store checks (CPU/file fixtures only).\n", checks);
    return 0;
  } catch (const std::exception& error) {
    settings_override.clear();
    std::fprintf(stderr, "FAIL after %u checks: %s\n", checks, error.what());
    return 1;
  }
}
