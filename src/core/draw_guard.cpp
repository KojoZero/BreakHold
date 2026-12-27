#include "core/draw_guard.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::draw_guard {
namespace {
constexpr uintptr_t kRva = 0x323dd00;
constexpr uint8_t kPrologue[20] = {0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x53, 0x10, 0x41, 0x55, 0x48,
                                   0x83, 0xEC, 0x60, 0x43, 0x8D, 0x04, 0x08, 0x4C, 0x8B, 0xE9};
using Fn_t = void*(__fastcall*)(void*, void*, uint32_t, uint32_t);
Fn_t g_orig = nullptr;
std::atomic<uint64_t> g_caught{0};

// No C++ objects here (__try). Only access violations: anything else goes on as before.
void* __fastcall hook(void* a, void* b, uint32_t first, uint32_t count) {
  __try {
    return g_orig(a, b, first, count);
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
    const uint64_t n = ++g_caught;
    if (n <= 5 || (n & (n - 1)) == 0)
      RB_LOG("[diag] draw guard: skipped one copy of old vertex positions after the access violation in +0x323dd00 (%llu so "
             "far); the game goes on",
             static_cast<unsigned long long>(n));
    return nullptr;  // the only caller (+0x33c6afe) ignores it
  }
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"draw_guard", 1) || !build::supported()) return;
  bool ok = build::prologue_matches(kRva, kPrologue, sizeof kPrologue, "old vertex positions");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRva));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  RB_LOG("[guard] old vertex positions (+0x323dd00): %s", ok ? "guarded" : "hook FAILED");
}
}  // namespace rb::draw_guard
