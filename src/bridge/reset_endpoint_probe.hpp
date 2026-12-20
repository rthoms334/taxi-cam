#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace taxi_camera::standalone::reset_endpoint {
enum class Kind { native, vtable_hook, detour };

inline const char* kind_name(Kind kind) noexcept {
  switch (kind) {
    case Kind::native:
      return "native";
    case Kind::vtable_hook:
      return "vtable";
    case Kind::detour:
      return "detour";
  }
  return "unknown";
}

struct Inspection {
  bool verified = false;
  Kind kind = Kind::detour;
  const void* owner_address = nullptr;
};

inline constexpr unsigned MaxJumpHops = 4;

inline bool readable_protection(DWORD protect) noexcept {
  if (protect & (PAGE_GUARD | PAGE_NOACCESS))
    return false;
  const DWORD access = protect & 0xFFu;
  return access == PAGE_READONLY || access == PAGE_READWRITE || access == PAGE_WRITECOPY || access == PAGE_EXECUTE_READ ||
         access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
}

inline bool read_guarded_bytes(const void* address, void* out, std::size_t count) noexcept {
  if (!out || (!address && count != 0))
    return false;
  auto* dst = static_cast<std::uint8_t*>(out);
  auto cursor = reinterpret_cast<std::uintptr_t>(address);
  std::size_t remaining = count;
  while (remaining > 0) {
    MEMORY_BASIC_INFORMATION m{};
    if (VirtualQuery(reinterpret_cast<const void*>(cursor), &m, sizeof(m)) != sizeof(m) || m.State != MEM_COMMIT ||
        !readable_protection(m.Protect))
      return false;
    const auto region_base = reinterpret_cast<std::uintptr_t>(m.BaseAddress);
    if (cursor < region_base || cursor - region_base >= m.RegionSize)
      return false;
    const std::size_t available = m.RegionSize - (cursor - region_base);
    const std::size_t chunk = remaining < available ? remaining : available;
    SIZE_T copied = 0;
    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(cursor), dst, chunk, &copied) == FALSE || copied != chunk)
      return false;
    cursor += chunk;
    dst += chunk;
    remaining -= chunk;
  }
  return true;
}

// Decodes common x86-64 entry jumps (EB, E9, FF 25, 48 B8..FF E0/50 C3,
// 49 BB/BA..41 FF E3/E2). Unrecognised encodings return false with read_failed
// left false, so callers treat the result as observe-only diagnostic evidence.
template <class ReadBytes>
inline bool decode_entry_jump(const void* address, ReadBytes&& read_bytes, const void*& target, bool& read_failed) noexcept {
  target = nullptr;
  read_failed = false;
  if (!address) {
    read_failed = true;
    return false;
  }
  std::uint8_t b[2]{};
  if (!read_bytes(address, b, sizeof(b))) {
    read_failed = true;
    return false;
  }
  const auto addr = reinterpret_cast<std::uintptr_t>(address);
  const auto read_at = [&](std::size_t offset, void* out, std::size_t n) noexcept {
    if (!read_bytes(reinterpret_cast<const void*>(addr + offset), out, n)) {
      read_failed = true;
      return false;
    }
    return true;
  };
  // EB rel8: short relative jump.
  if (b[0] == 0xEB) {
    std::int8_t rel8 = 0;
    std::memcpy(&rel8, &b[1], sizeof(rel8));
    target = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(static_cast<std::intptr_t>(addr + 2) + rel8));
    return target != nullptr;
  }
  // E9 rel32: near relative jump.
  if (b[0] == 0xE9) {
    std::uint8_t tail[3]{};
    if (!read_at(2, tail, sizeof(tail)))
      return false;
    std::uint8_t full[4]{b[1], tail[0], tail[1], tail[2]};
    std::int32_t rel32 = 0;
    std::memcpy(&rel32, full, sizeof(rel32));
    target = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(static_cast<std::intptr_t>(addr + 5) + rel32));
    return target != nullptr;
  }
  // FF 25 disp32: RIP-relative indirect jump (MinHook / Detours 64-bit relay).
  if (b[0] == 0xFF && b[1] == 0x25) {
    std::uint8_t tail[4]{};
    if (!read_at(2, tail, sizeof(tail)))
      return false;
    std::int32_t disp32 = 0;
    std::memcpy(&disp32, tail, sizeof(disp32));
    const auto slot = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(static_cast<std::intptr_t>(addr + 6) + disp32));
    std::uintptr_t ptr = 0;
    if (!read_bytes(slot, &ptr, sizeof(ptr))) {
      read_failed = true;
      return false;
    }
    target = reinterpret_cast<const void*>(ptr);
    return target != nullptr;
  }
  // 48 B8 imm64; (FF E0 | 50 C3): mov rax, imm64; jmp rax / push rax; ret.
  if (b[0] == 0x48 && b[1] == 0xB8) {
    std::uint8_t tail[10]{};
    if (!read_at(2, tail, sizeof(tail)))
      return false;
    if ((tail[8] == 0xFF && tail[9] == 0xE0) || (tail[8] == 0x50 && tail[9] == 0xC3)) {
      std::uint64_t imm64 = 0;
      std::memcpy(&imm64, tail, sizeof(imm64));
      target = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(imm64));
      return target != nullptr;
    }
    return false;
  }
  // 49 BB imm64; 41 FF E3 or 49 BA imm64; 41 FF E2: mov r11/r10, imm64; jmp r11/r10.
  if (b[0] == 0x49 && (b[1] == 0xBB || b[1] == 0xBA)) {
    std::uint8_t tail[11]{};
    if (!read_at(2, tail, sizeof(tail)))
      return false;
    const std::uint8_t expected_reg = b[1] == 0xBB ? 0xE3 : 0xE2;
    if (tail[8] == 0x41 && tail[9] == 0xFF && tail[10] == expected_reg) {
      std::uint64_t imm64 = 0;
      std::memcpy(&imm64, tail, sizeof(imm64));
      target = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(imm64));
      return target != nullptr;
    }
    return false;
  }
  return false;
}

// Observe-only bootstrap inspection: Kind::native means no recognised entry
// jump was found at attach time. Unrecognised detour encodings and hooks
// installed after attach are not detected.
template <class IsNative, class IsExecutableImage, class ReadBytes>
inline Inspection inspect(const void* entry, IsNative&& is_native, IsExecutableImage&& is_exec_image, ReadBytes&& read_bytes) noexcept {
  if (!entry)
    return {false, Kind::vtable_hook, nullptr};

  if (!is_native(entry)) {
    if (is_exec_image(entry))
      return {false, Kind::vtable_hook, entry};
    const void* visited[MaxJumpHops]{};
    const void* current = entry;
    for (unsigned hop = 0; hop < MaxJumpHops; ++hop) {
      visited[hop] = current;
      const void* next = nullptr;
      bool read_failed = false;
      if (!decode_entry_jump(current, read_bytes, next, read_failed) || read_failed)
        return {false, Kind::vtable_hook, current};
      bool seen = false;
      for (unsigned i = 0; i <= hop; ++i)
        if (visited[i] == next)
          seen = true;
      if (seen)
        return {false, Kind::vtable_hook, current};
      if (is_exec_image(next))
        return {false, Kind::vtable_hook, next};
      current = next;
    }
    return {false, Kind::vtable_hook, current};
  }

  const void* visited[MaxJumpHops]{};
  const void* current = entry;
  for (unsigned hop = 0; hop < MaxJumpHops; ++hop) {
    visited[hop] = current;
    const void* next = nullptr;
    bool read_failed = false;
    const bool decoded = decode_entry_jump(current, read_bytes, next, read_failed);
    if (read_failed)
      return {false, Kind::detour, current};
    if (!decoded)
      return is_native(current) ? Inspection{true, Kind::native, current} : Inspection{false, Kind::detour, current};
    bool seen = false;
    for (unsigned i = 0; i <= hop; ++i)
      if (visited[i] == next)
        seen = true;
    if (seen)
      return {false, Kind::detour, current};
    if (is_native(next)) {
      current = next;
      continue;
    }
    if (is_exec_image(next))
      return {false, Kind::detour, next};
    // Non-image jump target (for example a MinHook/Detours 64-bit relay stub).
    current = next;
  }
  return {false, Kind::detour, current};
}
}  // namespace taxi_camera::standalone::reset_endpoint
