#pragma once
#include <windows.h>
#include <cwchar>

namespace taxi_camera::standalone {
// Known third-party graphics add-ons whose D3D12 command-list Reset hook
// collides with Taxi Cam's hook and causes a stack-overflow crash (issue #235).
// Scoped to the DLSS 5 add-ons only; generic RenoDX HDR add-ons are excluded.
inline constexpr const wchar_t* ConflictingAddonModules[]{L"renodx-dlss.addon64", L"renodx-dlss5.addon64"};

inline bool is_conflicting_addon_name(const wchar_t* name) noexcept {
  if (!name || !*name)
    return false;
  const wchar_t* backslash = std::wcsrchr(name, L'\\');
  const wchar_t* slash = std::wcsrchr(name, L'/');
  const wchar_t* leaf = name;
  if (backslash && backslash + 1 > leaf)
    leaf = backslash + 1;
  if (slash && slash + 1 > leaf)
    leaf = slash + 1;
  for (const auto* module : ConflictingAddonModules)
    if (_wcsicmp(leaf, module) == 0)
      return true;
  return false;
}

inline const wchar_t* loaded_conflicting_addon() noexcept {
  for (const auto* module : ConflictingAddonModules)
    if (GetModuleHandleW(module) != nullptr)
      return module;
  return nullptr;
}
}  // namespace taxi_camera::standalone
