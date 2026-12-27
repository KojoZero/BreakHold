#include "core/fx_draw.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <atomic>
#include <cstdint>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::fx_draw {
namespace {
constexpr uintptr_t kRvaLock = 0x1144390;   // lock +0x88 and +0x6c, copy the ring, release +0x6c
constexpr uintptr_t kRvaDrawA = 0x115bbf0;  // (mgr, ctx, blocks*, count, ...)
constexpr uintptr_t kRvaDrawB = 0x115c600;
constexpr uint8_t kLockPro[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89,
                                0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9};
constexpr uint8_t kDrawAPro[] = {0x40, 0x55, 0x53, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x48,
                                 0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xB8, 0x01, 0x00, 0x00, 0x48, 0x8B};
constexpr uint8_t kDrawBPro[] = {0x40, 0x55, 0x53, 0x57, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
                                 0xF0, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x10, 0x02, 0x00, 0x00, 0x48};

using Lock_t = uint64_t(__fastcall*)(uintptr_t block);
using Draw_t = uint64_t(__fastcall*)(uintptr_t mgr, uintptr_t ctx, uintptr_t* blocks, uint32_t count, uintptr_t a5);
Lock_t g_lock = nullptr;
Draw_t g_draw[2] = {};

constexpr int kMaxHeld = 512;
thread_local int t_depth = 0;
thread_local int t_n = 0;
thread_local uintptr_t t_held[kMaxHeld];

std::atomic<uint64_t> g_calls{0}, g_dup_calls{0}, g_dup_blocks{0}, g_skipped{0};
std::atomic<int> g_logged{0};

uint64_t __fastcall hook_lock(uintptr_t block) {
  if (t_depth > 0) {
    for (int i = 0; i < t_n; ++i)
      if (t_held[i] == block) {
        ++g_skipped;
        return 1;  // this render call already holds it (and copied its ring)
      }
    if (t_n < kMaxHeld) t_held[t_n++] = block;
  }
  return g_lock(block);
}

template <int K>
uint64_t __fastcall hook_draw(uintptr_t mgr, uintptr_t ctx, uintptr_t* blocks, uint32_t count, uintptr_t a5) {
  ++g_calls;
  if (blocks && count > 1 && count <= kMaxHeld) {
    uint32_t dups = 0;
    for (uint32_t i = 1; i < count; ++i)
      for (uint32_t j = 0; j < i; ++j)
        if (blocks[i] == blocks[j]) {
          ++dups;
          break;
        }
    if (dups) {
      ++g_dup_calls;
      g_dup_blocks += dups;
      if (g_logged.fetch_add(1) < 20)
        RB_LOG("[fxdraw] draw %c: %u of %u listed track blocks are repeats (mgr %llx, read slot %u, write slot %u; "
               "thread %lu)",
               K ? 'B' : 'A', dups, count, (unsigned long long)mgr, *reinterpret_cast<uint32_t*>(mgr + 0x4c),
               *reinterpret_cast<uint32_t*>(mgr + 0x44), GetCurrentThreadId());
    }
  }
  const int saved_n = t_n;
  if (t_depth++ == 0) t_n = 0;
  const uint64_t r = g_draw[K](mgr, ctx, blocks, count, a5);
  if (--t_depth == 0) t_n = 0;
  else t_n = saved_n;
  return r;
}

bool hook(uintptr_t rva, const uint8_t* pro, size_t n, const char* name, void* fn, void** orig) {
  if (!build::prologue_matches(rva, pro, n, name)) return false;
  void* t = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(t, fn, orig) == MH_OK && rb::hooking::enable(t) == MH_OK;
}
}  // namespace

bool install() {
  if (!build::supported()) return false;
  const bool ok =
      hook(kRvaLock, kLockPro, sizeof(kLockPro), "fx block lock", reinterpret_cast<void*>(&hook_lock),
           reinterpret_cast<void**>(&g_lock)) &&
      hook(kRvaDrawA, kDrawAPro, sizeof(kDrawAPro), "fx draw A", reinterpret_cast<void*>(&hook_draw<0>),
           reinterpret_cast<void**>(&g_draw[0])) &&
      hook(kRvaDrawB, kDrawBPro, sizeof(kDrawBPro), "fx draw B", reinterpret_cast<void*>(&hook_draw<1>),
           reinterpret_cast<void**>(&g_draw[1]));
  RB_LOG("[fxdraw] effect draw hooks %s", ok ? "ok" : "FAILED");
  return ok;
}

void log_stats() {
  if (!g_calls) return;
  RB_LOG("[fxdraw] %llu draw calls, %llu with repeated track blocks (%llu repeats), %llu second locks skipped",
         (unsigned long long)g_calls.load(), (unsigned long long)g_dup_calls.load(),
         (unsigned long long)g_dup_blocks.load(), (unsigned long long)g_skipped.load());
}
}  // namespace rb::fx_draw
