#include "hooks/net_guard.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_online.h"
#include "hooks/frame_step.h"

namespace rb::net_guard {
namespace {
// Callers ignore the results (+0x37c1600: the call at +0x374804a; the others return void in the decompile).
using Fn_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
struct Target {
  uintptr_t rva;
  uint8_t prologue[16];
  const char* what;
  Fn_t orig;
  std::atomic<uint64_t> ran, skipped;
};
Target g_t[] = {
    {0x37c1600, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0xFA},
     "online session update", nullptr, {}, {}},
    {0x3747bd0, {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70},
     "task 2 network services", nullptr, {}, {}},
    {0x1f69cf0, {0x40, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x40},
     "online object update", nullptr, {}, {}},
    // The same update in the two other session classes (vtable +0x4d28a08: the host's; +0x4d27470). Same code.
    {0x37bf820, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0xFA},
     "online session update (class 2)", nullptr, {}, {}},
    {0x37bb640, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0xFA},
     "online session update (class 3)", nullptr, {}, {}},
};
constexpr bool is_session_update(int i) { return i == 0 || i >= 3; }

template <int I>
uintptr_t __fastcall detour(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  Target& t = g_t[I];
  if (frame_step::in_rerun_frame()) {
    t.skipped.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  if (t.ran.fetch_add(1, std::memory_order_relaxed) == 0)
    RB_LOG("[nguard] first run of +0x%llx (%s)", (unsigned long long)t.rva, t.what);
  const uintptr_t r = t.orig(a1, a2, a3, a4);
  // The session update (pad_sync inside) delivered this frame's inputs; in a rollback's own frame the target
  // frame's inputs go in instead (net_online::set_redeliver).
  if constexpr (is_session_update(I)) net_online::after_session_update();
  return r;
}
void* const kDetours[] = {reinterpret_cast<void*>(&detour<0>), reinterpret_cast<void*>(&detour<1>),
                          reinterpret_cast<void*>(&detour<2>), reinterpret_cast<void*>(&detour<3>),
                          reinterpret_cast<void*>(&detour<4>)};
static_assert(std::size(kDetours) == std::size(g_t));

// .data the load must not put back (docs/notes/09-netcode.md): the online object static ends where its pointer
// (+0x5da94d8) begins; so does the online device system (pointer +0x5e09500), its sessions inside (guest
// +0x5e05cb8, host +0x5e07348).
constexpr uintptr_t kRvaOnlineObj = 0x5d75d90, kOnlineObjSize = 0x5da94d8 - 0x5d75d90;
constexpr uintptr_t kRvaNetDevSys = 0x5e05440, kNetDevSysSize = 0x5e09500 - 0x5e05440;
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"net_guard", 1)) {
    RB_LOG("[nguard] off (ini net_guard=0): re-run frames run the network updates again");
    return;
  }
  if (!build::supported()) return;
  int hooked = 0;
  for (size_t i = 0; i < std::size(g_t); ++i) {
    Target& t = g_t[i];
    if (!build::prologue_matches(t.rva, t.prologue, sizeof t.prologue, t.what)) continue;
    void* target = reinterpret_cast<void*>(mem::rva(t.rva));
    const bool ok = MH_CreateHook(target, kDetours[i], reinterpret_cast<void**>(&t.orig)) == MH_OK &&
                    hooking::enable(target) == MH_OK;
    if (!ok) RB_LOG("[nguard] hook on +0x%llx (%s) FAILED", (unsigned long long)t.rva, t.what);
    hooked += ok;
  }
  battle_heap::keep_range(mem::rva(kRvaOnlineObj), kOnlineObjSize);
  battle_heap::keep_range(mem::rva(kRvaNetDevSys), kNetDevSysSize);
  RB_LOG("[nguard] %d of %zu network updates skipped in re-run frames; online object and device system kept out "
         "of .data loads",
         hooked, std::size(g_t));
}

void log_stats() {
  for (const Target& t : g_t)
    if (t.orig)
      RB_LOG("[nguard] +0x%llx %s: %llu runs, %llu skipped in re-run frames", (unsigned long long)t.rva, t.what,
             (unsigned long long)t.ran.load(), (unsigned long long)t.skipped.load());
}
}  // namespace rb::net_guard
