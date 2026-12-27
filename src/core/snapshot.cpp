#include "core/snapshot.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include "core/aux_heap.h"
#include "core/res_refs.h"
#include "core/async_req.h"
#include "core/world_queue.h"
#include "core/cam_slots.h"
#include "core/kept_objs.h"
#include "core/page_cow.h"
#include "core/battle_heap.h"
#include "core/config.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "hooks/battle_input.h"
#include "hooks/frame_step.h"

namespace rb::snapshot {
namespace {
constexpr uint32_t kFighterSizeGuess = 0x1c90;  // make_shared size (05-state.md)
std::mutex g_mutex;
std::vector<Range> g_ranges;  // all candidates from the last scan
std::vector<Range> g_active;  // the ones in the last save (scope applied)
uint32_t g_active_scope = 0;
std::vector<uint8_t> g_saved;
bool g_have_save = false;
frame_step::Timing g_timing;  // game speed + step accumulator (slow motion lives here)
std::atomic<bool> g_want_save{false}, g_want_load{false};

// Plain functions so __try works (memory may have been freed since the scan).
bool copy_bytes(void* dst, const void* src, size_t n) {
  __try {
    memcpy(dst, src, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Crash-report note: is this address inside the save/load list? (Debug only; reads without the lock.)
const char* note(uintptr_t addr) {
  auto it = std::upper_bound(g_active.begin(), g_active.end(), addr,
                             [](uintptr_t a, const Range& r) { return a < r.addr; });
  if (it == g_active.begin()) return nullptr;
  --it;
  return addr < it->addr + it->size ? "<- in snapshot" : nullptr;
}

bool looks_like_pointer(uint64_t v) {
  // Heap allocations here are at 0x1xx'xxxxxxxx-0x2xx'xxxxxxxx, the exe at 0x7ff...; stacks
  // (~0x9'xxxxxxxx) are below the cut on purpose. Two packed int32s can false-positive.
  return (v & 7) == 0 && v >= 0x1000000000ull && v < 0x800000000000ull;
}

// Value-only restore of one range (see kFighterValues). Plain function for __try.
struct ValueStats {
  size_t differ = 0, written = 0, kept_ptr = 0;
};
bool restore_values(uint64_t* dst, const uint64_t* saved, size_t qwords, ValueStats& st, uint32_t* kept_offsets,
                    uint64_t* kept_saved, uint64_t* kept_cur, size_t kept_cap) {
  __try {
    for (size_t i = 0; i < qwords; ++i) {
      const uint64_t cur = dst[i], old = saved[i];
      if (cur == old) continue;
      ++st.differ;
      if (looks_like_pointer(cur) || looks_like_pointer(old)) {
        if (st.kept_ptr < kept_cap) {
          kept_offsets[st.kept_ptr] = static_cast<uint32_t>(i * 8);
          kept_saved[st.kept_ptr] = old;
          kept_cur[st.kept_ptr] = cur;
        }
        ++st.kept_ptr;
        continue;
      }
      dst[i] = old;
      ++st.written;
    }
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

uint64_t total_bytes(const std::vector<Range>& v, uint32_t mask = ~0u) {
  uint64_t t = 0;
  for (const auto& r : v)
    if (r.tag & mask) t += r.size;
  return t;
}
}  // namespace

void set_ranges(std::vector<Range> ranges) {
  std::lock_guard lock(g_mutex);
  g_ranges = std::move(ranges);
  std::sort(g_ranges.begin(), g_ranges.end(), [](const Range& a, const Range& b) { return a.addr < b.addr; });
  diag::set_addr_note(&note);
  g_active.clear();
  g_saved.clear();
  g_have_save = false;
  RB_LOG("[snap] candidates: %zu ranges | fighters %.1f KB, exe sim %.1f KB, fighter heap %.1f KB, exe mixed %.1f KB "
         "(F11 = save, F9 = load; ini snapshot_scope picks which)",
         g_ranges.size(), total_bytes(g_ranges, kFighters) / 1024.0, total_bytes(g_ranges, kExeSim) / 1024.0,
         total_bytes(g_ranges, kFighterHeap) / 1024.0, total_bytes(g_ranges, kExeMixed) / 1024.0);
}

void request_save() {
  if (!battle_input::fighter(0)) {
    RB_LOG("[snap] no fighters seen yet: start a match first");
    return;
  }
  if (g_ranges.empty()) {
    // No scan yet: the fighter objects are known without one (for scopes 1/16).
    std::vector<Range> fighters;
    for (int p = 0; p < 2; ++p)
      if (const uintptr_t f = battle_input::fighter(p)) fighters.push_back({f, kFighterSizeGuess, kFighters | kFighterValues});
    set_ranges(std::move(fighters));
  }
  g_want_save = true;
}

void request_load() {
  if (!g_have_save) {
    RB_LOG("[snap] nothing saved yet (F11 first)");
    return;
  }
  g_want_load = true;
}

void on_frame() {
  if (!g_want_save && !g_want_load) return;
  std::lock_guard lock(g_mutex);
  diag::set_quiet_thread(true);
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  if (g_want_save.exchange(false)) {
    g_active_scope = static_cast<uint32_t>(config::get_int(L"debug", L"snapshot_scope", kBattleHeap));
    cam_slots::release_holds();
    if (g_active_scope & kBattleHeap) async_req::pre_save();
    if ((g_active_scope & kBattleHeap) && !battle_heap::save()) g_active_scope &= ~kBattleHeap;
    if (g_active_scope & kBattleHeap) {
      aux_heap::save();
      res_refs::save();
      async_req::save();
      world_queue::save();
      cam_slots::save();
      kept_objs::save();
      page_cow::save();
      frame_step::get_timing(g_timing);
    }
    g_active.clear();
    for (const auto& r : g_ranges)
      if (r.tag & g_active_scope) g_active.push_back(r);
    QueryPerformanceCounter(&t0);
    g_saved.resize(total_bytes(g_active));
    size_t off = 0, bad = 0;
    for (const auto& r : g_active) {
      if (!copy_bytes(&g_saved[off], reinterpret_cast<const void*>(r.addr), r.size)) ++bad;
      off += r.size;
    }
    QueryPerformanceCounter(&t1);
    g_have_save = true;
    RB_LOG("[snap] saved scope 0x%x: %zu ranges, %.1f KB in %.3f ms (%zu unreadable ranges)", g_active_scope,
           g_active.size(), off / 1024.0,
           (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, bad);
  }
  if (g_want_load.exchange(false) && g_have_save) {
    if (g_active_scope & kBattleHeap) {
      async_req::pre_load();
      world_queue::pre_load();
      cam_slots::pre_load();
      battle_heap::load();
      aux_heap::load();
      res_refs::load();
      async_req::load();
      world_queue::load();
      cam_slots::load();
      kept_objs::load();
      page_cow::load();
      frame_step::set_timing(g_timing);
    }
    QueryPerformanceCounter(&t0);
    size_t off = 0, bad = 0;
    constexpr size_t kKeptCap = 96;
    struct Kept {
      uintptr_t base;
      ValueStats st;
      uint32_t offs[kKeptCap];
      uint64_t saved[kKeptCap], cur[kKeptCap];
    };
    std::vector<Kept> kept;
    for (const auto& r : g_active) {
      if ((g_active_scope & kFighterValues) && (r.tag & kFighterValues)) {
        kept.emplace_back();
        Kept& k = kept.back();
        k.base = r.addr;
        if (!restore_values(reinterpret_cast<uint64_t*>(r.addr), reinterpret_cast<const uint64_t*>(&g_saved[off]),
                            r.size / 8, k.st, k.offs, k.saved, k.cur, kKeptCap))
          ++bad;
      } else if (!copy_bytes(reinterpret_cast<void*>(r.addr), &g_saved[off], r.size)) {
        ++bad;
      }
      off += r.size;
    }
    QueryPerformanceCounter(&t1);
    for (size_t i = 0; i < kept.size(); ++i) {
      const Kept& k = kept[i];
      RB_LOG("[snap] fighter %zu (0x%llx): %zu qwords differ, %zu restored, %zu pointer-like kept", i + 1,
             static_cast<unsigned long long>(k.base), k.st.differ, k.st.written, k.st.kept_ptr);
      for (size_t j = 0; j < k.st.kept_ptr && j < kKeptCap; ++j)
        RB_LOG("[snap]   kept +0x%06x  saved 0x%016llx  now 0x%016llx", k.offs[j],
               static_cast<unsigned long long>(k.saved[j]), static_cast<unsigned long long>(k.cur[j]));
    }
    RB_LOG("[snap] loaded scope 0x%x: %.1f KB in %.3f ms (%zu unwritable ranges)", g_active_scope, off / 1024.0,
           (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, bad);
  }
  diag::set_quiet_thread(false);
}
}  // namespace rb::snapshot
