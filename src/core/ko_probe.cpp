#include "core/ko_probe.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/coll_world.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "hooks/alloc_track.h"

namespace rb::ko_probe {
namespace {
constexpr uintptr_t kRvaSetState = 0x288ad90;
constexpr uint8_t kSetStatePrologue[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
                                         0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x48, 0x48, 0x8B, 0xD9, 0x48};
constexpr uintptr_t kRvaList0 = 0x7eff0d0, kRvaList1 = 0x7eff0c0;  // intrusive list heads (obj+8, obj+0x18 links)

using SetState_t = void(__fastcall*)(uintptr_t* p1, uintptr_t a2, uintptr_t a3, uintptr_t a4);
SetState_t g_orig = nullptr;
std::atomic<int> g_logged{0};

bool rd(uintptr_t a, uint64_t& v) {
  __try {
    v = *reinterpret_cast<const volatile uint64_t*>(a);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// "heap +0xNN block B size S caller +C (+off)" or where it is if not a tracked block.
void where(uintptr_t p, char* out, size_t n) {
  if (!p) {
    sprintf_s(out, n, "null");
    return;
  }
  const uintptr_t img = mem::image_base();
  if (p >= img && p < img + 0x9000000) {
    sprintf_s(out, n, "exe +0x%llx", (unsigned long long)(p - img));
    return;
  }
  uintptr_t b0 = 0, b1 = 0, w = 0;
  const bool in_bh = battle_heap::region(b0, b1, w) && p >= b0 && p < b1;
  alloc_track::Block b;
  if (alloc_track::try_find(p, b))
    sprintf_s(out, n, "%s heap +0x%x block %llx size 0x%zx caller +0x%x (+0x%llx)", in_bh ? "BATTLE" : "",
              alloc_track::heap_offset(b.heap), (unsigned long long)b.base, b.size, b.caller[0],
              (unsigned long long)(p - b.base));
  else
    sprintf_s(out, n, "%s untracked", in_bh ? "BATTLE heap," : "");
}

void dump(const char* when, uintptr_t* p1) {
  uint64_t holder = 0, held = 0, idx = 0, vt = 0, l0 = 0, l1 = 0, n8 = 0;
  rd(reinterpret_cast<uintptr_t>(p1), holder);
  if (holder) {
    rd(holder + 0x378, held);
    rd(holder + 0x380, idx);
  }
  if (held) {
    rd(held, vt);
    rd(held + 8, n8);
  }
  rd(mem::rva(kRvaList0), l0);
  rd(mem::rva(kRvaList1), l1);
  char wp[160], wh[160], wpp[160];
  where(reinterpret_cast<uintptr_t>(p1), wpp, sizeof(wpp));
  where(holder, wp, sizeof(wp));
  where(held, wh, sizeof(wh));
  const uintptr_t img = mem::image_base();
  RB_LOG("[ko] %s (phase %c): p1 %llx [%s] -> holder %llx [%s] | variant index %llu held %llx [%s] vtable %s+0x%llx "
         "next %llx | list heads %llx %llx",
         when, coll_world::phase(), (unsigned long long)(uintptr_t)p1, wpp, (unsigned long long)holder, wp,
         (unsigned long long)idx, (unsigned long long)held, wh, vt >= img && vt < img + 0x9000000 ? "exe" : "RAW",
         (unsigned long long)(vt >= img && vt < img + 0x9000000 ? vt - img : vt), (unsigned long long)n8,
         (unsigned long long)l0, (unsigned long long)l1);
}

void __fastcall hook(uintptr_t* p1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  const bool log = g_logged.fetch_add(1) < 200;
  if (log) dump("before", p1);
  g_orig(p1, a2, a3, a4);
  if (log) dump("after ", p1);
}
}  // namespace

bool install() {
  if (g_orig) return true;
  if (!config::get_int(L"debug", L"ko_probe", 1)) return false;
  if (!build::supported() ||
      !build::prologue_matches(kRvaSetState, kSetStatePrologue, sizeof(kSetStatePrologue), "battle state switch"))
    return false;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaSetState));
  const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(t) == MH_OK;
  RB_LOG("[ko] battle state switch probe %s", ok ? "ok" : "FAILED");
  return ok;
}
}  // namespace rb::ko_probe
