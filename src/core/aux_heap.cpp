#include "core/aux_heap.h"

#include <windows.h>

#include <atomic>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/battle_heap.h"
#include "core/crt_hold.h"
#include "core/page_cow.h"
#include "core/sync_test.h"
#include "hooks/frame_step.h"
#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/alloc_track.h"
#include "hooks/world_update.h"

namespace rb::aux_heap {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;   // global: memory manager pointer
constexpr uintptr_t kOffAuxHeap = 0x1470;         // manager slot: wrapper object of the general heap
constexpr uintptr_t kOffSmallHeap = 0x190;        // manager slot: small-object heap (stage collision pairs)
// Manager slot +0x630: script/scene heap. Miyabi's area change erases a std::map (+0x29fcdb0) in an area
// object (battle heap) whose nodes own vector storage here (0x20 blocks, caller +0x2ac838f): pass A
// freed it, the load brought the map back, pass B freed it again (heap corrupt, crash in +0x18eb920).
// Frees on the sim thread in a test step are held like +0x190's, without putting contents back.
// (+0x4b0 was held too for a while: not needed once the world queues' headers were left to world_queue.)
constexpr uintptr_t kOffHoldHeaps[] = {0x630};
constexpr size_t kHoldN = std::size(kOffHoldHeaps);
uintptr_t g_heap = 0;    // +0x1470 wrapper
uintptr_t g_small = 0;   // +0x190 wrapper: sim-thread frees during a test step are held, contents put back
uintptr_t g_hold[kHoldN] = {};  // kOffHoldHeaps wrappers: same, contents not put back
uintptr_t g_battle = 0;  // battle heap wrapper
uintptr_t g_lo = 0, g_hi = 0;  // battle heap region
bool g_active = false;
bool g_aux_on = false;  // +0x1470 redirect/hold (ini aux_heap=1); the +0x190 hold is always on


// Rollback window (08-rollback-window.md): each held free carries the frame of the step that made it
// (ring::latest()). A save frees for real those older than ring::oldest(); a load of frame j gives back those
// of frames >= j (the restored state owns the blocks again) and keeps the older ones held.
std::mutex g_m;
bool g_window = false;                  // a save exists
std::unordered_map<uintptr_t, uint64_t> g_held;   // +0x1470 blocks the sim freed since the save -> frame
struct SmallHeld {
  uintptr_t ptr;
  size_t size;
  uint64_t frame;
};
std::vector<SmallHeld> g_small_held;    // +0x190 blocks the sim thread freed in a test step since the save
struct HoldHeld {
  std::vector<std::pair<uintptr_t, uint64_t>> list;  // blocks the sim thread freed in a test step since the save, frame
  std::unordered_set<uintptr_t> set;
  std::atomic<uint64_t> total{0}, dupes{0};
};
HoldHeld g_hold_held[kHoldN];
std::atomic<uint64_t> g_small_total{0}, g_small_restored_bytes{0};
// Blocks allocated in a held heap since the save (or the load). The restored state never pointed at
// them, so their frees aren't held: holding them leaked every block pass A allocated and freed (the
// load hands held blocks "back" to a state that never owned these). 2026-12-16: heap +0x190 (32 MB)
// filled up after ~10k test cycles over several matches; the game wrote through a null block.
std::unordered_set<uintptr_t> g_new;
std::atomic<uint64_t> g_new_freed{0}, g_new_live_at_load{0};
// Why +0x190 frees weren't held: outside a test step, not in a frame task, no save, size unknown.
std::atomic<uint64_t> g_small_skip[4];

std::atomic<uint64_t> g_redirected{0}, g_redirected_bytes{0}, g_redirect_failed{0}, g_foreign_frees{0},
    g_held_total{0}, g_moved{0};

bool in_battle(uintptr_t p) { return p >= g_lo && p < g_hi; }

uintptr_t redirect_alloc(uintptr_t heap, size_t size, size_t align, uintptr_t tag) {
  if (!g_aux_on || heap != g_heap || !world_update::in_world()) return 0;
  // Through the battle heap's own vtable (its detour tracks the block): +0x38 alloc(size, align,
  // tag*), or +0x28 alloc(size, align) when there's no tag.
  using Alloc = uintptr_t(__fastcall*)(uintptr_t self, size_t size, size_t align, uintptr_t tag);
  const uintptr_t vt = *reinterpret_cast<uintptr_t*>(g_battle);
  const Alloc fn = *reinterpret_cast<Alloc*>(vt + (tag ? 0x38 : 0x28));
  const uintptr_t p = fn(g_battle, size, align ? align : 16, tag);
  if (!p) {
    ++g_redirect_failed;
    return 0;
  }
  ++g_redirected;
  g_redirected_bytes += size;
  return p;
}

bool held_heap(uintptr_t heap) {
  if (!heap) return false;
  if (heap == g_small || (g_aux_on && heap == g_heap)) return true;
  for (uintptr_t h : g_hold)
    if (heap == h) return true;
  return false;
}

void on_alloc(uintptr_t heap, uintptr_t ptr) {
  if (!held_heap(heap)) return;
  std::lock_guard lock(g_m);
  if (g_window) g_new.insert(ptr);
}

// A free of a block allocated since the save/load: done normally (true).
bool free_of_new(uintptr_t ptr) {
  std::lock_guard lock(g_m);
  if (!g_new.erase(ptr)) return false;
  ++g_new_freed;
  return true;
}

alloc_track::Policy::FreeAction on_free(uintptr_t heap, uintptr_t ptr, bool realloc) {
  using P = alloc_track::Policy;
  if (held_heap(heap) && free_of_new(ptr)) return P::kNormal;
  for (size_t i = 0; i < kHoldN; ++i) {
    if (heap != g_hold[i] || !g_hold[i]) continue;
    if (!sync_test::in_step() || !frame_step::on_sim_thread()) return P::kNormal;
    std::lock_guard lock(g_m);
    if (!g_window) return P::kNormal;
    HoldHeld& h = g_hold_held[i];
    if (!h.set.insert(ptr).second) {
      ++h.dupes;  // already held: a second free of the same block in one window
      return P::kKeep;
    }
    h.list.push_back({ptr, ring::latest()});
    if (h.total++ < 12)
      RB_LOG("[aux] holding sim free in heap +0x%llx: %llx (thread %lu)", (unsigned long long)kOffHoldHeaps[i],
             (unsigned long long)ptr, GetCurrentThreadId());
    return P::kKeep;
  }
  if (heap == g_small && g_small) {
    if (!sync_test::in_step()) {
      ++g_small_skip[0];
      return P::kNormal;
    }
    if (!frame_step::on_sim_thread()) {
      ++g_small_skip[1];
      return P::kNormal;
    }
    alloc_track::Block b;
    const size_t size = alloc_track::find(ptr, b) && b.base == ptr ? b.size : 0;
    std::lock_guard lock(g_m);
    if (!g_window || !size) {
      ++g_small_skip[g_window ? 3 : 2];
      return P::kNormal;
    }
    g_small_held.push_back({ptr, size, ring::latest()});
    if (g_small_total++ < 12)
      RB_LOG("[aux] holding sim free in heap +0x190: %llx size 0x%zx (thread %lu)", (unsigned long long)ptr, size,
             GetCurrentThreadId());
    return P::kKeep;
  }
  if (!g_aux_on || heap != g_heap) return P::kNormal;
  if (in_battle(ptr)) return P::kForeign;
  if (!world_update::in_world()) return P::kNormal;
  std::lock_guard lock(g_m);
  if (g_window) {
    g_held.emplace(ptr, ring::latest());
    ++g_held_total;
    return P::kKeep;
  }
  if (realloc) {
    ++g_moved;
    return P::kMove;  // new block comes from the battle heap
  }
  return P::kNormal;
}

void foreign_free(uintptr_t ptr) {
  ++g_foreign_frees;
  using Free = void(__fastcall*)(uintptr_t self, uintptr_t p);
  const Free fn = *reinterpret_cast<Free*>(*reinterpret_cast<uintptr_t*>(g_battle) + 0x58);
  fn(g_battle, ptr);
}

const alloc_track::Policy g_policy{&redirect_alloc, &on_free, &foreign_free, &on_alloc};

// Frees held in frames older than `before` are the live timeline's for good: do them (UINT64_MAX: all).
size_t release_held(uint64_t before) {
  size_t freed = 0;
  for (auto it = g_held.begin(); it != g_held.end();) {
    if (it->second >= before) {
      ++it;
      continue;
    }
    alloc_track::real_free(g_heap, it->first);
    it = g_held.erase(it);
    ++freed;
  }
  {
    auto keep = g_small_held.begin();
    for (auto it = g_small_held.begin(); it != g_small_held.end(); ++it) {
      if (it->frame < before) {
        alloc_track::real_free(g_small, it->ptr);
        ++freed;
      } else {
        *keep++ = *it;
      }
    }
    g_small_held.erase(keep, g_small_held.end());
  }
  for (size_t i = 0; i < kHoldN; ++i) {
    HoldHeld& h = g_hold_held[i];
    auto keep = h.list.begin();
    for (auto it = h.list.begin(); it != h.list.end(); ++it) {
      if (it->second < before) {
        alloc_track::real_free(g_hold[i], it->first);
        h.set.erase(it->first);
        ++freed;
      } else {
        *keep++ = *it;
      }
    }
    h.list.erase(keep, h.list.end());
  }
  g_new.clear();
  return freed;
}
}  // namespace

bool install(bool aux_redirect) {
  g_aux_on = aux_redirect;
  if (!alloc_track::active() || !build::supported()) {
    RB_LOG("[aux] not installed (needs alloc_track=1)");
    return false;
  }
  const uintptr_t mgr = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaMemManager));
  g_heap = mgr ? *reinterpret_cast<uintptr_t*>(mgr + kOffAuxHeap) : 0;
  if (!g_heap || alloc_track::heap_offset(g_heap) != static_cast<int>(kOffAuxHeap)) {
    RB_LOG("[aux] heap +0x%zx not found", kOffAuxHeap);
    return false;
  }
  if (!battle_heap::region(g_lo, g_hi, g_battle)) {
    RB_LOG("[aux] battle heap not found");
    return false;
  }
  g_small = *reinterpret_cast<uintptr_t*>(mgr + kOffSmallHeap);
  RB_LOG("[aux] heap +0x190 = 0x%llx (tracker offset %d)", (unsigned long long)g_small,
         g_small ? alloc_track::heap_offset(g_small) : -1);
  if (g_small && alloc_track::heap_offset(g_small) != static_cast<int>(kOffSmallHeap)) g_small = 0;
  for (size_t i = 0; i < kHoldN; ++i) {
    uintptr_t& w = g_hold[i];
    w = *reinterpret_cast<uintptr_t*>(mgr + kOffHoldHeaps[i]);
    if (w && alloc_track::heap_offset(w) != static_cast<int>(kOffHoldHeaps[i])) w = 0;
    RB_LOG("[aux] heap +0x%llx = 0x%llx: sim frees in test steps %s", (unsigned long long)kOffHoldHeaps[i],
           (unsigned long long)w, w ? "held" : "NOT held (not found)");
  }
  if (!world_update::install()) return false;
  alloc_track::set_policy(&g_policy);
  g_active = true;
  if (g_aux_on)
    RB_LOG("[aux] heap +0x%zx = 0x%llx; sim allocations there go to the battle heap [0x%llx, 0x%llx)", kOffAuxHeap,
           static_cast<unsigned long long>(g_heap), static_cast<unsigned long long>(g_lo),
           static_cast<unsigned long long>(g_hi));
  RB_LOG("[aux] heap +0x190 holds %s; heap +0x1470 redirect %s", g_small ? "on" : "OFF (heap not found)",
         g_aux_on ? "on" : "off (aux_heap=0)");
  return true;
}

bool active() { return g_active; }
bool redirect_on() { return g_active && g_aux_on; }

void save(bool quiet) {
  if (!g_active) return;
  size_t freed;
  {
    std::lock_guard lock(g_m);
    freed = release_held(ring::oldest());  // the timeline kept these frees
    g_window = true;
  }
  crt_hold::save();
  if (!quiet) {
    RB_LOG("[aux] save: %zu held frees done", freed);
    log_stats();
  }
}

void load(bool quiet) {
  if (!g_active) return;
  crt_hold::load();
  size_t back = 0;
  {
    std::lock_guard lock(g_m);
    // Held frees of the loaded frame and later: the restored state owns those blocks again.
    const uint64_t from = ring::loading();
    for (auto it = g_held.begin(); it != g_held.end();) {
      if (it->second >= from) {
        alloc_track::given_back(it->first);
        it = g_held.erase(it);
        ++back;
      } else {
        ++it;
      }
    }
    // Pass A's blocks still allocated: nothing restored points at them (heap not rolled back, so left as
    // they are; counted). Pass B's allocations are new again from here.
    g_new_live_at_load += g_new.size();
    g_new.clear();
    // Their destructors ran before the free: contents come back from page_cow's copies (taken at
    // the first write after the save). Must run before page_cow::load.
    size_t bytes = 0, given = 0;
    {
      auto keep = g_small_held.begin();
      for (auto it = g_small_held.begin(); it != g_small_held.end(); ++it) {
        if (it->frame >= from) {
          alloc_track::given_back(it->ptr);  // the re-run's free of it is held again (run 23)
          bytes += page_cow::restore_bytes(it->ptr, it->size, from);  // contents as of the loaded frame
          ++given;
        } else {
          *keep++ = *it;
        }
      }
      g_small_held.erase(keep, g_small_held.end());
    }
    g_small_restored_bytes += bytes;
    static int s_loads = 0;
    if (++s_loads % 25 == 0 && s_loads <= 500)
      RB_LOG("[aux] load %d: heap +0x190 frees held %llu; not held: %llu outside a test step, %llu outside a frame "
             "task, %llu with no save, %llu of unknown size",
             s_loads, (unsigned long long)g_small_total.load(), (unsigned long long)g_small_skip[0].load(),
             (unsigned long long)g_small_skip[1].load(), (unsigned long long)g_small_skip[2].load(),
             (unsigned long long)g_small_skip[3].load());
    static int s_logged = 0;
    if (given && s_logged++ < 12)
      RB_LOG("[aux] load: %zu held heap +0x190 blocks given back, %zu bytes of them put back", given, bytes);
    back += given;
    for (HoldHeld& h : g_hold_held) {  // the restored state owns them again
      auto keep = h.list.begin();
      for (auto it = h.list.begin(); it != h.list.end(); ++it) {
        if (it->second >= from) {
          alloc_track::given_back(it->first);
          h.set.erase(it->first);
          ++back;
        } else {
          *keep++ = *it;
        }
      }
      h.list.erase(keep, h.list.end());
    }
  }
  if (!quiet) RB_LOG("[aux] load: %zu held blocks given back", back);
}

void close() {
  if (!g_active) return;
  size_t freed;
  {
    std::lock_guard lock(g_m);
    freed = release_held(UINT64_MAX);
    g_window = false;
  }
  crt_hold::close();
  RB_LOG("[aux] closed: %zu held frees done", freed);
}

void log_stats() {
  crt_hold::log_stats();
  {
    alloc_track::HeapStat hs[64];
    size_t n = 0;
    alloc_track::heap_stats(hs, std::size(hs), n);
    for (size_t i = 0; i < n; ++i)
      if (hs[i].heap == g_small && g_small)
        RB_LOG("[aux] heap +0x190: %zu live blocks, %.1f MB (arena 32 MB); %llu frees of blocks made since the save "
               "done at once, %llu such blocks still live at a load",
               hs[i].blocks, hs[i].bytes / 1048576.0, (unsigned long long)g_new_freed.load(),
               (unsigned long long)g_new_live_at_load.load());
  }
  RB_LOG("[aux] redirected %llu allocs (%.1f KB, %llu failed), %llu frees routed back, %llu reallocs moved, %llu "
         "frees held; heap +0x190: %llu sim frees held, %.1f KB of their contents put back",
         static_cast<unsigned long long>(g_redirected.load()), g_redirected_bytes.load() / 1024.0,
         static_cast<unsigned long long>(g_redirect_failed.load()),
         static_cast<unsigned long long>(g_foreign_frees.load()), static_cast<unsigned long long>(g_moved.load()),
         static_cast<unsigned long long>(g_held_total.load()), static_cast<unsigned long long>(g_small_total.load()),
         g_small_restored_bytes.load() / 1024.0);
  for (size_t i = 0; i < kHoldN; ++i)
    RB_LOG("[aux] heap +0x%llx: %llu sim frees held, %llu repeat frees of a held block", (unsigned long long)kOffHoldHeaps[i],
           (unsigned long long)g_hold_held[i].total.load(), (unsigned long long)g_hold_held[i].dupes.load());
  RB_LOG("[aux] heap +0x190 frees not held: %llu outside a test step, %llu outside a frame task, %llu with no save, "
         "%llu of unknown size",
         (unsigned long long)g_small_skip[0].load(), (unsigned long long)g_small_skip[1].load(),
         (unsigned long long)g_small_skip[2].load(), (unsigned long long)g_small_skip[3].load());
}
}  // namespace rb::aux_heap
