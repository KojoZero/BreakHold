#include "core/setup_watch.h"

#include <windows.h>
#include <intrin.h>

#include <MinHook.h>

#include <atomic>
#include <cstdio>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/config.h"
#include "core/diagnostics.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/alloc_track.h"

namespace rb::setup_watch {
namespace {
constexpr uintptr_t kRva = 0xfaec80;
constexpr uint8_t kPrologue[12] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x56, 0x57, 0x41, 0x55, 0x41, 0x57};
using Fn_t = bool(__fastcall*)(uintptr_t, uintptr_t, uintptr_t);
Fn_t g_orig = nullptr;
bool g_on = false;
std::atomic<char> g_phase{'-'};
std::atomic<uint64_t> g_runs[3] = {}, g_logged{0};  // [0] outside a pass, [1] A, [2] B

uint64_t flags_of(uintptr_t p1) {
  __try {
    return *reinterpret_cast<const volatile uint64_t*>(p1 + 0x1e0);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return ~0ull;
  }
}

bool __fastcall hook(uintptr_t p1, uintptr_t p2, uintptr_t p3) {
  const uint64_t before = flags_of(p1);
  if (before == ~0ull || !(before & 0x40000) || !sync_test::active()) return g_orig(p1, p2, p3);
  const char ph = g_phase.load();
  ++g_runs[ph == 'A' ? 1 : ph == 'B' ? 2 : 0];
  const uint32_t caller = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0));
  const bool r = g_orig(p1, p2, p3);
  if (g_logged.fetch_add(1) < 400) {
    alloc_track::Block b;
    char where[200];
    if (alloc_track::find(p1, b))
      sprintf_s(where, "heap +0x%x block %llx size 0x%zx +0x%llx callers +0x%x +0x%x", alloc_track::heap_offset(b.heap),
                (unsigned long long)b.base, b.size, (unsigned long long)(p1 - b.base), b.caller[0], b.caller[1]);
    else
      sprintf_s(where, "%s", diag::addr_note(p1));
    RB_LOG("[setup] pass %c%s frame %llu: setup of %llx from +0x%x (arg %llx): flags %llx -> %llx, returned %d | %s",
           ph, sync_test::in_step() ? " (in a step)" : "", (unsigned long long)ring::latest(), (unsigned long long)p1,
           caller, (unsigned long long)p2, (unsigned long long)before, (unsigned long long)flags_of(p1), r ? 1 : 0, where);
  }
  return r;
}
}  // namespace

void install() {
  g_on = config::get_int(L"debug", L"setup_watch", 1) != 0;
  if (!g_on || !build::supported()) return;
  bool ok = build::prologue_matches(kRva, kPrologue, sizeof(kPrologue), "lazy setup");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRva));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  g_on = ok;
  RB_LOG("[setup] lazy setup hook %s", ok ? "ok" : "FAILED");
}

void set_phase(char p) { g_phase = p; }

void log_stats() {
  if (!g_on) return;
  RB_LOG("[setup] setups run during the test: pass A %llu, pass B %llu, between passes %llu",
         (unsigned long long)g_runs[1].load(), (unsigned long long)g_runs[2].load(), (unsigned long long)g_runs[0].load());
}
}  // namespace rb::setup_watch
