#include "core/page_cow.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <tuple>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "hooks/alloc_track.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/perf.h"
#include "core/write_watch.h"
#include "core/sync_test.h"

namespace rb::page_cow {
namespace {
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;   // global: memory manager pointer
// Boundary-tag allocator classes sharing the core (+0x18eb050 alloc, +0x18eafa0 ...) and its fields:
// the battle heap's, and a sibling (vtable +0x4ca2508) used by the collision heap +0xf30.
// and a third (+0x4ca29a0) used by the small-object heap +0x190 (11 of 16 vtable entries shared).
constexpr uintptr_t kRvaInnerVtables[] = {0x4ca3820, 0x4ca2508, 0x4ca29a0};
constexpr uintptr_t kRvaMtxLock = 0x35f6790;
constexpr uintptr_t kRvaMtxUnlock = 0x35f680c;
constexpr size_t kFieldsBegin = 0x08, kFieldsEnd = 0x60;  // allocator fields (+0x60 is the mutex)
constexpr size_t kOffBase = 0x20, kOffEnd = 0x30, kOffMutex = 0x60;
// Manager slots of the heaps handled here. Full: every page written since the save is put back on
// load (the collision heap; only the sim writes there). Copy only: pages are copied on first write
// but not put back (other threads allocate there too); restore_bytes() puts back chosen ranges, e.g.
// blocks the sim freed (aux_heap holds those frees).
struct Slot {
  uintptr_t off;
  bool full;
};
// (+0x630, the script VM's heap, was watched copy only for the A/B diagnostic: barely anything there
// advances in both passes, 2026-12-14 06:29. Not watched any more: 40 ms per save.)
// +0x1b30: the physics scene (FUN_141561b80: scene 0x6e0, helper 0x600, one ~19 MB block split into six
// slot pools; scene+0x3f8 is the first pool's allocator). Removing a physics object runs its destructor
// and frees its slot into the pool (+0x15634e0); not put back, pass B saw A's destroyed object (Miyabi
// area change: null body, then 8 extra body removes, the fall went through the floor).
// +0x1cb0: the physics engine's per-step heap next to the scene (0x4e8 blocks from +0xd5344f: each step allocates
// one and frees the last). Chinese Festival stage transition, after the bodies fix: pass B crashed in this
// heap's allocator (+0xfa9292 via +0xe69253, from the physics step +0x2eff7bf). Holding its frees instead
// (like +0x630) grew it until it overran (every step frees a pre-save block). Rolled back whole like +0x1b30.
// +0x1bf0: the physics solver's per-step arrays (0x2840 from +0x158f061, 0x60 elements from +0x158fdd9) and the
// slab allocators' 0x400 inline buffers; its region lies between +0x1b30's and +0x1cb0's.
// +0x930: the match-flow manager's heap (its lists and vectors; 15 blocks, 0.5 MB). Its allocator fields
// sit in the exe (+0x5d59ce0); discovery put back only the chunk at +0x5d59d00 without the heap's
// contents, and the next allocation there returned null (crash at +0x2870c07, 2026-12-16).
constexpr Slot kSlots[] = {{0xf30, true}, {0x190, false}, {0x1b30, true}, {0x1bf0, true}, {0x1cb0, true}, {0x930, true}};
constexpr size_t kPage = 0x1000;
constexpr size_t kPoolPages = 16384;  // 64 MB for page copies
constexpr size_t kFullReserve = 2048;  // pages kept for full heaps: copy-only ones stop short of these
constexpr size_t kHashSize = 32768;  // open addressing, power of two
constexpr size_t kDirtyMax = 32768;  // pages made writable since the last protect; past this, a full protect
constexpr uint64_t kFullEvery = 600;  // a full re-protect every N saves anyway (insurance against drift)

using MtxFn = int(__cdecl*)(void*);

struct Heap {
  uintptr_t slot = 0, inner = 0, base = 0, end = 0;
  bool full = true;
  uint8_t fields[kFieldsEnd - kFieldsBegin] = {};
};
struct Range {
  uintptr_t addr;
  size_t size;
  bool full;
};

std::vector<Heap> g_heaps;
std::vector<Range> g_ranges;  // read-only while armed
uintptr_t g_lo = 0, g_hi = 0;
std::atomic<bool> g_armed{false};
bool g_installed = false, g_valid = false;
SRWLOCK g_lock = SRWLOCK_INIT;
PVOID g_veh = nullptr;

uint8_t* g_pool = nullptr;  // kPoolPages copies
uintptr_t g_saved_addr[kPoolPages];
size_t g_saved_n = 0;
uintptr_t g_hash[kHashSize];  // page address + 1 (0 = empty); value index in g_hash_idx
uint32_t g_hash_idx[kHashSize];
bool g_overflow = false;
// Pages of g_ranges made writable since the region was last protected (any thread, armed or saving).
uintptr_t g_dirty[kDirtyMax];
size_t g_dirty_n = 0;
bool g_dirty_overflow = false;
bool g_incremental = true;  // set by the latest load(keep_armed)

// Write-watch mode (the arena has MEM_WRITE_WATCH, src/core/write_watch.cpp; ini [debug] cow_watch=1):
// no page protection. g_shadow holds every range as it was at the last save; a save asks Windows which
// pages were written since the previous save and copies just those into the shadow; a load puts back
// the full ranges' pages written since the save from the shadow. Arming copies everything once.
bool g_watch = false;        // current arming uses write watch
uint8_t* g_shadow = nullptr;
size_t g_shadow_cap = 0;
std::vector<size_t> g_shadow_off;  // per range: offset in g_shadow
uintptr_t* g_wbuf = nullptr;       // GetWriteWatch output
constexpr size_t kWbufCap = 1 << 16;
// Runs of g_ranges that follow each other in memory (and so in g_shadow): one GetWriteWatch call each. The
// physics heaps +0x1b30, +0x1bf0 and +0x1cb0 are adjacent: 4 calls per save instead of 6.
struct Group {
  size_t first, last;  // g_ranges indices, inclusive
  uintptr_t addr;
  size_t size;
};
std::vector<Group> g_groups;
void build_groups() {
  g_groups.clear();
  for (size_t r = 0; r < g_ranges.size(); ++r) {
    const Range& rg = g_ranges[r];
    if (!g_groups.empty()) {
      Group& g = g_groups.back();
      if (g.addr + g.size == rg.addr && g_shadow_off[g.first] + g.size == g_shadow_off[r]) {
        g.last = r;
        g.size += rg.size;
        continue;
      }
    }
    g_groups.push_back({r, r, rg.addr, rg.size});
  }
}
size_t range_in(const Group& g, uintptr_t page) {
  for (size_t r = g.first; r < g.last; ++r)
    if (page < g_ranges[r].addr + g_ranges[r].size) return r;
  return g.last;
}
struct WatchStats {
  uint64_t arms = 0, save_pages = 0, load_pages = 0, overflows = 0, max_save = 0, max_load = 0;
} g_ws;

// Rollback window (08-rollback-window.md), write-watch mode only: one slot per saved frame, frame % kRing.
// A save records the shadow pages it overwrites (their state at the previous save) as that frame's undo
// record, plus the heaps' allocator fields. Loading frame j < latest k: the shadow over the full ranges'
// pages dirty since k, then undo records k, k-1, ..., j+1 into the shadow (all ranges) and memory (full
// ranges only; copy-only ranges are never put back).
constexpr size_t kRing = ring::kSlots;
using Fields = std::array<uint8_t, kFieldsEnd - kFieldsBegin>;
struct RingSlot {
  bool valid = false;
  uint64_t frame = 0;
  uint64_t prev = 0;               // the save before (older than frame - 1 across skipped saves: ring::skip_save)
  std::vector<Fields> fields;      // per g_heaps entry
  std::vector<uint32_t> undo_off;  // shadow offsets of the pages in undo_bytes (kPage each)
  std::vector<uint16_t> undo_range;
  std::vector<uint8_t> undo_bytes;
};
RingSlot g_ring[kRing];
uint64_t g_latest = 0;      // frame the shadow describes (0: none)
struct RingStats {
  uint64_t deep_loads = 0, frames_undone = 0, undo_pages = 0, refused = 0, max_undo = 0;
} g_rs;
void ring_invalidate() {
  for (RingSlot& sl : g_ring) sl.valid = false;
}
bool g_ring_used = false;  // a save recorded an undo record since the last stats line

const uint8_t* shadow_page(uintptr_t page) {
  for (size_t r = 0; r < g_ranges.size(); ++r)
    if (page >= g_ranges[r].addr && page < g_ranges[r].addr + g_ranges[r].size)
      return g_shadow + g_shadow_off[r] + (page - g_ranges[r].addr);
  return nullptr;
}

struct ThreadCount {
  DWORD tid;
  uint64_t pages;
};
ThreadCount g_threads[16];
DWORD g_save_tid = 0;

// Diagnostic A/B compare (after_b): load() copies what pass A left on every page copied since the
// save; after pass B each word is compared: saved S, A's result, B's result. Full heaps: B != A is
// a divergence. Copy-only heaps (not put back): A changed it and B changed it again (B != A) means
// state that isn't rolled back and advances in both passes.
uint8_t* g_ab_buf = nullptr;  // A's result per copied page, same index as g_pool
size_t g_ab_n = 0;
bool g_ab_full[kPoolPages];
struct AbKey {
  int heap;
  size_t size;
  uint32_t caller;
  size_t off;
  bool operator<(const AbKey& o) const {
    return std::tie(heap, size, caller, off) < std::tie(o.heap, o.size, o.caller, o.off);
  }
};
std::map<AbKey, uint64_t> g_ab_agg, g_ab_agg_copy;  // full heaps / copy-only heaps
int g_ab_logged = 0;
uint64_t g_ab_steps = 0, g_ab_diff_steps = 0;

struct Stats {
  uint64_t saves = 0, loads = 0, pages = 0, max_pages = 0, overflows = 0, protect_fail = 0;
  uint64_t inc_saves = 0, inc_pages = 0, dirty_only_faults = 0;
  double save_ms = 0, load_ms = 0;
} g_st;

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}

void lock_heap(const Heap& h) { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxLock))(reinterpret_cast<void*>(h.inner + kOffMutex)); }
void unlock_heap(const Heap& h) {
  reinterpret_cast<MtxFn>(mem::rva(kRvaMtxUnlock))(reinterpret_cast<void*>(h.inner + kOffMutex));
}

size_t hash_slot(uintptr_t page) { return (page >> 12) * 0x9E3779B1u & (kHashSize - 1); }
bool hash_has(uintptr_t page) {
  for (size_t i = hash_slot(page);; i = (i + 1) & (kHashSize - 1)) {
    if (g_hash[i] == 0) return false;
    if (g_hash[i] == page + 1) return true;
  }
}
void hash_put(uintptr_t page, uint32_t idx) {
  size_t i = hash_slot(page);
  while (g_hash[i] != 0) i = (i + 1) & (kHashSize - 1);
  g_hash[i] = page + 1;
  g_hash_idx[i] = idx;
}

const Range* find_range(uintptr_t p) {
  for (const Range& r : g_ranges)
    if (p >= r.addr && p < r.addr + r.size) return &r;
  return nullptr;
}
bool in_ranges(uintptr_t p) { return find_range(p) != nullptr; }

void count_thread(DWORD tid) {
  for (auto& t : g_threads) {
    if (t.tid == tid) {
      ++t.pages;
      return;
    }
    if (t.tid == 0) {
      t.tid = tid;
      t.pages = 1;
      return;
    }
  }
}

LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {
  const EXCEPTION_RECORD* er = ep->ExceptionRecord;
  if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] != 1)
    return EXCEPTION_CONTINUE_SEARCH;
  const uintptr_t addr = er->ExceptionInformation[1];
  if (addr < g_lo || addr >= g_hi) return EXCEPTION_CONTINUE_SEARCH;  // bounds of the last save (kept after a load)
  AcquireSRWLockExclusive(&g_lock);
  if (!g_armed.load() || !in_ranges(addr)) {
    // Disarmed (or re-armed with other ranges) while this thread was on its way here: retry the write
    // if the page is writable now, else it's not our fault.
    ReleaseSRWLockExclusive(&g_lock);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) &&
        (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
      return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
  }
  const double t_fault = perf::now_ms();
  const uintptr_t page = addr & ~(kPage - 1);
  if (g_dirty_n < kDirtyMax)
    g_dirty[g_dirty_n++] = page;
  else
    g_dirty_overflow = true;
  if (!g_valid) {
    ++g_st.dirty_only_faults;  // between a keep_armed load and the next save: just make it writable
  } else if (!hash_has(page)) {
    const Range* rg = find_range(addr);
    const bool full_page = rg && rg->full;
    if (!full_page && g_saved_n >= kPoolPages - kFullReserve) {
      // copy-only page and the pool is nearly full: no copy (restore_bytes won't cover it)
    } else if (g_saved_n < kPoolPages) {
      std::memcpy(g_pool + g_saved_n * kPage, reinterpret_cast<const void*>(page), kPage);
      g_saved_addr[g_saved_n] = page;
      hash_put(page, static_cast<uint32_t>(g_saved_n));
      ++g_saved_n;
    } else {
      g_overflow = true;  // can't restore this save any more
    }
    count_thread(GetCurrentThreadId());
  }
  DWORD old = 0;
  const BOOL ok = VirtualProtect(reinterpret_cast<void*>(page), kPage, PAGE_READWRITE, &old);
  ReleaseSRWLockExclusive(&g_lock);
  perf::add(perf::kCowFault, perf::now_ms() - t_fault);
  return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

bool find_heap(uintptr_t slot, Heap& h) {
  const uintptr_t mgr = at<uintptr_t>(mem::rva(kRvaMemManager));
  if (!mgr) return false;
  const uintptr_t wrapper = at<uintptr_t>(mgr + slot);
  if (!wrapper) return false;
  const uintptr_t in = wrapper + 8;
  const uintptr_t vt = at<uintptr_t>(in);
  bool known = false;
  for (uintptr_t v : kRvaInnerVtables) known = known || vt == mem::rva(v);
  if (!known) {
    static uintptr_t s_logged[4] = {};
    for (auto& l : s_logged) {
      if (l == slot) return false;
      if (!l) {
        l = slot;
        break;
      }
    }
    RB_LOG("[cow] heap +0x%llx: inner vtable +0x%llx isn't the boundary-tag class; not handled", (unsigned long long)slot,
           (unsigned long long)(vt - mem::image_base()));
    return false;
  }
  h.slot = slot;
  h.inner = in;
  h.base = at<uintptr_t>(in + kOffBase);
  h.end = at<uintptr_t>(in + kOffEnd);
  return h.base && h.end > h.base;
}

// Committed read-write runs of [base, end) (page aligned).
void collect_ranges(const Heap& h, std::vector<Range>& out) {  // NOLINT
  uintptr_t p = h.base & ~(kPage - 1);
  const uintptr_t end = (h.end + kPage - 1) & ~(kPage - 1);
  while (p < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi))) break;
    const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t re = rb + mbi.RegionSize;
    if (re > end) re = end;
    if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) out.push_back({p, re - p, h.full});
    p = re;
  }
}

void unprotect_all() {
  for (const Range& r : g_ranges) {
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(r.addr), r.size, PAGE_READWRITE, &old);
  }
}

double ms_since(const LARGE_INTEGER& t0) {
  LARGE_INTEGER f, t1;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t1);
  return (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
}
bool g_watch_armed = false;  // watch mode: shadow matches the last save
bool g_valid_watch() { return g_watch_armed; }

// Under the heap locks and g_lock. Returns false if the heaps can't be watched (then protect mode).
bool save_watch(const std::vector<Heap>& heaps, bool incremental) {
  RingSlot& slot = g_ring[ring::latest() % kRing];
  slot.valid = false;
  slot.undo_off.clear();
  slot.undo_range.clear();
  slot.undo_bytes.clear();
  bool ring_ok = incremental;  // a full copy (arming) leaves no undo record
  if (!g_wbuf) g_wbuf = static_cast<uintptr_t*>(VirtualAlloc(nullptr, kWbufCap * sizeof(uintptr_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  if (!g_wbuf) return false;
  if (!incremental) {
    std::vector<Range> ranges;
    for (const Heap& h : heaps) collect_ranges(h, ranges);
    size_t total = 0;
    for (const Range& r : ranges) {
      if (!write_watch::covers(r.addr, r.size)) {
        static bool logged = false;
        if (!logged) RB_LOG("[cow] range %llx+%zx is outside the write-watched arena: page protection instead",
                            (unsigned long long)r.addr, r.size);
        logged = true;
        return false;
      }
      total += r.size;
    }
    if (g_armed.load()) {  // was armed in protect mode
      g_armed = false;
      unprotect_all();
    }
    if (total > g_shadow_cap) {
      if (g_shadow) VirtualFree(g_shadow, 0, MEM_RELEASE);
      g_shadow = static_cast<uint8_t*>(VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
      g_shadow_cap = g_shadow ? total : 0;
      if (!g_shadow) return false;
    }
    g_ranges = ranges;
    g_shadow_off.clear();
    size_t at = 0;
    for (const Range& r : g_ranges) {
      // Reset first, then copy: a write during the copy is caught at the next save.
      write_watch::reset(r.addr, r.size);
      g_shadow_off.push_back(at);
      std::memcpy(g_shadow + at, reinterpret_cast<const void*>(r.addr), r.size);
      at += r.size;
    }
    build_groups();
    ++g_ws.arms;
  } else {
    size_t pages = 0;
    double t_ww = 0, t_copy = 0;
    if (g_groups.empty() && !g_ranges.empty()) build_groups();
    for (const Group& g : g_groups) {
      double t = perf::now_ms();
      const long long n = write_watch::dirty_pages(g.addr, g.size, g_wbuf, kWbufCap, true);
      const double t1 = perf::now_ms();
      t_ww += t1 - t;
      if (n < 0 || static_cast<size_t>(n) >= kWbufCap) {  // can't tell: copy the whole group
        ++g_ws.overflows;
        ring_ok = false;
        write_watch::reset(g.addr, g.size);
        std::memcpy(g_shadow + g_shadow_off[g.first], reinterpret_cast<const void*>(g.addr), g.size);
        pages += g.size / kPage;
        continue;
      }
      for (long long i = 0; i < n; ++i) {
        const size_t off = g_shadow_off[g.first] + (g_wbuf[i] - g.addr);
        // Undo record: this page as of the previous save, before the shadow takes the new contents.
        slot.undo_off.push_back(static_cast<uint32_t>(off));
        slot.undo_range.push_back(static_cast<uint16_t>(range_in(g, g_wbuf[i])));
        slot.undo_bytes.insert(slot.undo_bytes.end(), g_shadow + off, g_shadow + off + kPage);
        std::memcpy(g_shadow + off, reinterpret_cast<const void*>(g_wbuf[i]), kPage);
      }
      pages += static_cast<size_t>(n);
      t_copy += perf::now_ms() - t1;
    }
    sync_test::mod_time("s cow: write watch", t_ww);
    sync_test::mod_time("s cow: page copies", t_copy);
    g_ws.save_pages += pages;
    if (pages > g_ws.max_save) g_ws.max_save = pages;
  }
  g_heaps = heaps;
  for (Heap& h : g_heaps) std::memcpy(h.fields, reinterpret_cast<const void*>(h.inner + kFieldsBegin), sizeof(h.fields));
  {
    const uint64_t frame = ring::latest();  // the coordinator's numbering (ring::begin_save before this)
    // Undo records must chain: each holds the pages as of the save before (skipped frame numbers have no save).
    if (!ring_ok || (g_latest && (frame <= g_latest || frame - g_latest >= kRing))) ring_invalidate();
    slot.prev = g_latest;
    slot.fields.resize(g_heaps.size());
    for (size_t i = 0; i < g_heaps.size(); ++i) std::memcpy(slot.fields[i].data(), g_heaps[i].fields, sizeof(Fields));
    slot.frame = frame;
    slot.valid = true;
    g_latest = frame;
    if (slot.undo_off.size() > g_rs.max_undo) g_rs.max_undo = slot.undo_off.size();
    g_ring_used = g_ring_used || ring_ok;
  }
  g_watch = true;
  g_watch_armed = true;
  g_valid = true;
  g_saved_n = 0;  // (g_hash is protect mode's; that save clears it)
  g_overflow = false;
  g_save_tid = GetCurrentThreadId();
  if (!incremental && g_ws.arms <= 3) {
    size_t bytes = 0;
    for (const Range& r : g_ranges) bytes += r.size;
    for (const Heap& h : g_heaps)
      RB_LOG("[cow] heap +0x%llx (%s) region %llx..%llx", (unsigned long long)h.slot, h.full ? "full" : "copy only",
             (unsigned long long)h.base, (unsigned long long)h.end);
    if (!incremental) RB_LOG("[cow] write-watch mode: %zu runs, %.1f MB shadowed", g_ranges.size(), bytes / 1048576.0);
  }
  return true;
}

// Under the heap locks and g_lock. `target`: the frame to put back (g_latest or an older one in the ring).
void load_watch(uint64_t target) {
  const bool deep = target != g_latest;
  size_t pages = 0;
  g_saved_n = 0;
  if (g_groups.empty() && !g_ranges.empty()) build_groups();
  for (const Group& g : g_groups) {
    const long long n = write_watch::dirty_pages(g.addr, g.size, g_wbuf, kWbufCap, false);
    if (n < 0 || static_cast<size_t>(n) >= kWbufCap) {
      ++g_ws.overflows;
      for (size_t r = g.first; r <= g.last; ++r)
        if (g_ranges[r].full) std::memcpy(reinterpret_cast<void*>(g_ranges[r].addr), g_shadow + g_shadow_off[r], g_ranges[r].size);
      pages += g.size / kPage;
      continue;
    }
    for (long long i = 0; i < n; ++i) {
      const uintptr_t page = g_wbuf[i];
      const Range& rg = g_ranges[range_in(g, page)];
      const uint8_t* sh = g_shadow + g_shadow_off[g.first] + (page - g.addr);
      if (g_ab_buf && !deep && g_saved_n < kPoolPages) {  // A/B diagnostic: saved and A's pages
        std::memcpy(g_pool + g_saved_n * kPage, sh, kPage);
        std::memcpy(g_ab_buf + g_saved_n * kPage, reinterpret_cast<const void*>(page), kPage);
        g_ab_full[g_saved_n] = rg.full;
        g_saved_addr[g_saved_n++] = page;
      }
      if (rg.full) std::memcpy(reinterpret_cast<void*>(page), sh, kPage);
    }
    pages += static_cast<size_t>(n);
  }
  if (deep) {  // undo records newest first: shadow (every range) and memory (full ranges) go back to `target`
    ++g_rs.deep_loads;
    for (uint64_t m = g_latest; m > target; m = g_ring[m % kRing].prev) {
      RingSlot& sl = g_ring[m % kRing];
      for (size_t i = 0; i < sl.undo_off.size(); ++i) {
        const Range& rg = g_ranges[sl.undo_range[i]];
        const uint8_t* src = &sl.undo_bytes[i * kPage];
        std::memcpy(g_shadow + sl.undo_off[i], src, kPage);
        if (rg.full) std::memcpy(reinterpret_cast<void*>(rg.addr + (sl.undo_off[i] - g_shadow_off[sl.undo_range[i]])), src, kPage);
      }
      g_rs.undo_pages += sl.undo_off.size();
      pages += sl.undo_off.size();
      ++g_rs.frames_undone;
      sl.valid = false;
    }
    const RingSlot& sl = g_ring[target % kRing];
    for (size_t i = 0; i < g_heaps.size() && i < sl.fields.size(); ++i)
      std::memcpy(g_heaps[i].fields, sl.fields[i].data(), sizeof(Fields));
    g_latest = target;
  }
  for (const Heap& h : g_heaps)
    if (h.full) std::memcpy(reinterpret_cast<void*>(h.inner + kFieldsBegin), h.fields, sizeof(h.fields));
  // The pages just written keep their dirty bit: the next save copies them again (same contents).
  g_ws.load_pages += pages;
  if (pages > g_ws.max_load) g_ws.max_load = pages;
  g_st.pages += pages;
  if (pages > g_st.max_pages) g_st.max_pages = pages;
}
}  // namespace

bool install() {
  if (g_installed) return true;
  g_pool = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPoolPages * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!g_pool) return false;
  g_ab_buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPoolPages * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  g_veh = AddVectoredExceptionHandler(1, &on_exception);
  g_installed = g_veh != nullptr;
  RB_LOG("[cow] page copy-on-write %s", g_installed ? "ready" : "FAILED");
  return g_installed;
}

bool active() { return g_installed; }

size_t heap_locks(uintptr_t* out, size_t cap) {
  size_t n = 0;
  for (const Slot& s : kSlots) {
    Heap h;
    if (n < cap && find_heap(s.off, h)) out[n++] = h.inner + kOffMutex;
  }
  return n;
}

void save() {
  if (!g_installed) return;
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  g_ab_n = 0;
  std::vector<Heap> heaps;
  for (const Slot& s : kSlots) {
    Heap h;
    if (find_heap(s.off, h)) {
      h.full = s.full;
      heaps.push_back(h);
    }
  }
  if (heaps.empty()) {
    close();
    return;
  }
  for (const Heap& h : heaps) lock_heap(h);
  AcquireSRWLockExclusive(&g_lock);
  // Incremental: still armed from the last load with the same heaps -> only the dirty pages are writable.
  bool same = g_armed.load() && g_incremental && !g_dirty_overflow && heaps.size() == g_heaps.size() &&
              (g_st.saves + 1) % kFullEvery != 0;
  for (size_t i = 0; same && i < heaps.size(); ++i)
    same = heaps[i].slot == g_heaps[i].slot && heaps[i].inner == g_heaps[i].inner && heaps[i].base == g_heaps[i].base &&
           heaps[i].end == g_heaps[i].end && heaps[i].full == g_heaps[i].full;
  static const bool want_watch = config::get_int(L"debug", L"cow_watch", 1) != 0;
  if (want_watch) {
    // Same heaps as the last save and still armed in watch mode -> incremental.
    bool same_w = g_watch && g_valid_watch() && heaps.size() == g_heaps.size();
    for (size_t i = 0; same_w && i < heaps.size(); ++i)
      same_w = heaps[i].slot == g_heaps[i].slot && heaps[i].inner == g_heaps[i].inner &&
               heaps[i].base == g_heaps[i].base && heaps[i].end == g_heaps[i].end && heaps[i].full == g_heaps[i].full;
    if (save_watch(heaps, same_w)) {
      ReleaseSRWLockExclusive(&g_lock);
      for (const Heap& h : g_heaps) unlock_heap(h);
      ++g_st.saves;
      g_st.save_ms += ms_since(t0);
      return;
    }
  }
  ring_invalidate();  // protect mode keeps only the latest save
  g_latest = 0;
  if (g_watch) {  // leaving watch mode
    g_watch = false;
    g_ranges.clear();
    g_groups.clear();
    same = false;
  }
  if (!same) {
    g_armed = false;
    unprotect_all();  // the old ranges (no-op if not armed)
    g_ranges.clear();
    g_groups.clear();
  }
  g_heaps = heaps;
  for (Heap& h : g_heaps) {
    std::memcpy(h.fields, reinterpret_cast<const void*>(h.inner + kFieldsBegin), sizeof(h.fields));
    if (!same) collect_ranges(h, g_ranges);
  }
  uintptr_t lo = ~uintptr_t{0}, hi = 0;
  for (const Range& r : g_ranges) {
    if (r.addr < lo) lo = r.addr;
    if (r.addr + r.size > hi) hi = r.addr + r.size;
  }
  g_lo = lo;
  g_hi = hi;
  g_saved_n = 0;
  std::memset(g_hash, 0, sizeof(g_hash));
  std::memset(g_threads, 0, sizeof(g_threads));
  g_overflow = false;
  g_save_tid = GetCurrentThreadId();
  bool ok = true;
  if (same) {
    // Re-protect the pages written since the last protect, in contiguous runs.
    std::sort(g_dirty, g_dirty + g_dirty_n);
    size_t i = 0;
    while (i < g_dirty_n) {
      const uintptr_t start = g_dirty[i];
      uintptr_t next = start + kPage;
      size_t j = i + 1;
      for (; j < g_dirty_n && g_dirty[j] <= next; ++j)
        if (g_dirty[j] == next) next += kPage;
      DWORD old = 0;
      if (!VirtualProtect(reinterpret_cast<void*>(start), next - start, PAGE_READONLY, &old)) ok = false;
      i = j;
    }
    ++g_st.inc_saves;
    g_st.inc_pages += g_dirty_n;
  } else {
    for (const Range& r : g_ranges) {
      DWORD old = 0;
      if (!VirtualProtect(reinterpret_cast<void*>(r.addr), r.size, PAGE_READONLY, &old)) ok = false;
    }
  }
  g_dirty_n = 0;
  g_dirty_overflow = false;
  if (!ok) ++g_st.protect_fail;
  g_valid = ok;
  g_armed.store(ok, std::memory_order_release);
  if (!ok) unprotect_all();
  ReleaseSRWLockExclusive(&g_lock);
  for (const Heap& h : g_heaps) unlock_heap(h);
  ++g_st.saves;
  g_st.save_ms += ms_since(t0);
  if (g_st.saves == 1) {
    size_t bytes = 0;
    for (const Range& r : g_ranges) bytes += r.size;
    for (const Heap& h : g_heaps)
      RB_LOG("[cow] heap +0x%llx (%s) region %llx..%llx", (unsigned long long)h.slot, h.full ? "full" : "copy only",
             (unsigned long long)h.base, (unsigned long long)h.end);
    RB_LOG("[cow] %zu read-write runs, %.1f MB protected per save", g_ranges.size(), bytes / 1048576.0);
  }
}

void load(bool keep_armed) { load_frame(0, keep_armed); }

uint64_t latest_frame() { return g_installed && g_valid ? g_latest : 0; }

bool can_load(uint64_t frame) {
  if (!g_installed || !g_valid) return false;
  if (!frame || frame == g_latest) return true;
  if (!g_watch || frame > g_latest || g_latest - frame >= kRing) return false;
  // Saved frames latest .. frame, through each slot's save before (skipped frame numbers have none).
  for (uint64_t m = g_latest;;) {
    const RingSlot& sl = g_ring[m % kRing];
    if (!sl.valid || sl.frame != m) return false;
    if (m == frame) return true;
    if (sl.prev < frame) return false;  // `frame` wasn't saved
    m = sl.prev;
  }
}

bool load_frame(uint64_t target, bool keep_armed) {
  if (!g_installed || !g_valid) return false;
  if (!target) target = g_latest;
  if (!can_load(target)) {
    if (g_rs.refused++ < 20)
      RB_LOG("[cow] can't load frame %llu (latest %llu, %s mode)", (unsigned long long)target, (unsigned long long)g_latest,
             g_watch ? "write-watch" : "protect");
    return false;
  }
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  for (const Heap& h : g_heaps) lock_heap(h);
  AcquireSRWLockExclusive(&g_lock);
  if (g_watch) {
    load_watch(target);
    ++g_st.loads;
    g_ab_n = g_saved_n;
    g_saved_n = 0;
    g_valid = false;  // restore_bytes is for before the load only
    ReleaseSRWLockExclusive(&g_lock);
    for (const Heap& h : g_heaps) unlock_heap(h);
    g_st.load_ms += ms_since(t0);
    return true;
  }
  g_armed = false;
  if (g_overflow) {
    ++g_st.overflows;
    RB_LOG("[cow] more than %zu pages written since the save; heap not restored", kPoolPages);
  } else {
    for (size_t i = 0; i < g_saved_n; ++i) {  // copied pages are writable already
      const uintptr_t a = g_saved_addr[i];
      bool full = false;
      for (const Range& r : g_ranges)
        if (a >= r.addr && a < r.addr + r.size) full = r.full;
      if (g_ab_buf) {
        std::memcpy(g_ab_buf + i * kPage, reinterpret_cast<const void*>(a), kPage);
        g_ab_full[i] = full;
      }
      if (full) std::memcpy(reinterpret_cast<void*>(a), g_pool + i * kPage, kPage);
    }
    for (const Heap& h : g_heaps)
      if (h.full) std::memcpy(reinterpret_cast<void*>(h.inner + kFieldsBegin), h.fields, sizeof(h.fields));
  }
  g_incremental = keep_armed && !g_overflow;
  if (g_incremental) {
    g_armed = true;  // read-only except the dirty pages; faults now only record the page
  } else {
    unprotect_all();
    g_dirty_n = 0;
    g_dirty_overflow = false;
  }
  ++g_st.loads;
  g_st.pages += g_saved_n;
  if (g_saved_n > g_st.max_pages) {
    g_st.max_pages = g_saved_n;
    char buf[300];
    int len = 0;
    buf[0] = 0;
    for (const auto& t : g_threads)
      if (t.tid && len < 260)
        len += sprintf_s(buf + len, sizeof(buf) - len, " %lu%s:%llu", t.tid, t.tid == g_save_tid ? "(sim)" : "",
                         (unsigned long long)t.pages);
    RB_LOG("[cow] new max: %zu pages put back (threads that wrote first:%s)", g_saved_n, buf);
  }
  g_ab_n = g_overflow ? 0 : g_saved_n;  // pool slots stay valid (S) until the next save
  g_saved_n = 0;
  std::memset(g_hash, 0, sizeof(g_hash));
  g_valid = false;
  ReleaseSRWLockExclusive(&g_lock);
  for (const Heap& h : g_heaps) unlock_heap(h);
  g_st.load_ms += ms_since(t0);
  return true;
}

void close() {
  if (!g_installed) return;
  g_ab_n = 0;
  AcquireSRWLockExclusive(&g_lock);
  g_armed = false;
  if (!g_watch) unprotect_all();
  g_watch = false;
  g_watch_armed = false;
  g_ranges.clear();
  g_groups.clear();
  g_heaps.clear();
  g_dirty_n = 0;
  g_dirty_overflow = false;
  g_saved_n = 0;
  std::memset(g_hash, 0, sizeof(g_hash));
  g_valid = false;
  ring_invalidate();
  g_latest = 0;
  ReleaseSRWLockExclusive(&g_lock);
}

void log_stats() {
  if (g_ws.arms)
    RB_LOG("[cow] write watch: %llu arms, avg %.1f pages copied per save (max %llu), avg %.1f pages checked per load "
           "(max %llu), %llu overflows",
           (unsigned long long)g_ws.arms, g_st.saves ? double(g_ws.save_pages) / g_st.saves : 0.0,
           (unsigned long long)g_ws.max_save, g_st.loads ? double(g_ws.load_pages) / g_st.loads : 0.0,
           (unsigned long long)g_ws.max_load, (unsigned long long)g_ws.overflows);
  RB_LOG("[cow] rollback window: %s; %llu loads of an older frame (%llu frames undone, %llu undo pages), %llu "
         "refused, max %llu undo pages in one save",
         g_ring_used ? "on (12 frames)" : "off (needs write-watch mode)", (unsigned long long)g_rs.deep_loads,
         (unsigned long long)g_rs.frames_undone, (unsigned long long)g_rs.undo_pages, (unsigned long long)g_rs.refused,
         (unsigned long long)g_rs.max_undo);
  g_rs = RingStats{};
  g_ring_used = false;
  RB_LOG("[cow] A/B compare: %llu of %llu steps differ; most frequent (heap, block size, caller, offset):",
         (unsigned long long)g_ab_diff_steps, (unsigned long long)g_ab_steps);
  for (int pass = 0; pass < 2; ++pass) {
    std::vector<std::pair<uint64_t, AbKey>> top;
    for (const auto& kv : pass ? g_ab_agg_copy : g_ab_agg) top.push_back({kv.second, kv.first});
    std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    RB_LOG("[cow]  %s:", pass ? "copy-only heaps (advanced in both passes)" : "full heaps (B != A)");
    for (size_t k = 0; k < top.size() && k < (pass ? 80u : 20u); ++k)
      RB_LOG("[cow]   heap +0x%x block 0x%zx caller +0x%x off +0x%zx : %llu steps", top[k].second.heap, top[k].second.size,
             top[k].second.caller, top[k].second.off, (unsigned long long)top[k].first);
  }
  RB_LOG("[cow] %llu saves (avg %.3f ms), %llu loads (avg %.3f ms), %llu pages put back (max %llu in one load), %llu "
         "overflows, %llu protect failures; %llu incremental saves (%.1f pages re-protected avg), %llu faults between a "
         "load and the next save",
         (unsigned long long)g_st.saves, g_st.saves ? g_st.save_ms / g_st.saves : 0.0, (unsigned long long)g_st.loads,
         g_st.loads ? g_st.load_ms / g_st.loads : 0.0, (unsigned long long)g_st.pages, (unsigned long long)g_st.max_pages,
         (unsigned long long)g_st.overflows, (unsigned long long)g_st.protect_fail, (unsigned long long)g_st.inc_saves,
         g_st.inc_saves ? double(g_st.inc_pages) / g_st.inc_saves : 0.0, (unsigned long long)g_st.dirty_only_faults);
}

void after_b() {
  if (!g_installed || !g_ab_buf || !g_ab_n) return;
  ++g_ab_steps;
  size_t words = 0, looked = 0, words630 = 0;
  char buf[900];
  int len = 0;
  buf[0] = 0;
  int shown = 0;
  std::map<AbKey, bool> seen;  // count each key once per step
  for (size_t i = 0; i < g_ab_n; ++i) {
    const uintptr_t page = g_saved_addr[i];
    const auto* sv = reinterpret_cast<const uint64_t*>(g_pool + i * kPage);
    const auto* av = reinterpret_cast<const uint64_t*>(g_ab_buf + i * kPage);
    const auto* bv = reinterpret_cast<const uint64_t*>(page);
    const bool full = g_ab_full[i];
    for (size_t w = 0; w < kPage / 8; ++w) {
      const uint64_t S = sv[w], A = av[w], B = bv[w];
      if (A == B || (!full && A == S)) continue;
      ++words;
      const uintptr_t addr = page + w * 8;
      alloc_track::Block blk;
      AbKey k{-1, 0, 0, 0};
      if (looked < 4000) {
        ++looked;
        if (alloc_track::find(addr, blk)) k = AbKey{alloc_track::heap_offset(blk.heap), blk.size, blk.caller[0], addr - blk.base};
      }
      if (!seen.count(k)) {
        seen[k] = true;
        ++(full ? g_ab_agg : g_ab_agg_copy)[k];
      }
      if (!full && k.heap == 0x630) ++words630;
      if (shown < 8 && len < 820 && (!full && k.heap == 0x630)) {
        ++shown;
        len += sprintf_s(buf + len, sizeof(buf) - len, " | %s %llx (heap +0x%x block 0x%zx caller +0x%x +0x%zx) %llx>%llx>%llx",
                         full ? "full" : "copy", (unsigned long long)addr, k.heap, k.size, k.caller, k.off,
                         (unsigned long long)S, (unsigned long long)A, (unsigned long long)B);
      }
    }
  }
  g_ab_n = 0;
  if (words) {
    ++g_ab_diff_steps;
    if (words630 && g_ab_logged++ < 300)
      RB_LOG("[cow] after B: %zu words where B differs from A, %zu of them in heap +0x630 (S>A>B):%s", words, words630, buf);
  }
}

size_t restore_bytes(uintptr_t addr, size_t len, uint64_t frame) {
  if (!g_installed || !len) return 0;
  AcquireSRWLockExclusive(&g_lock);
  size_t done = 0;
  if (g_watch) {
    // The shadow holds every page as it was at the save (only valid before the load). An older frame:
    // the oldest undo record of the page among frames frame+1 .. latest (each holds the page as of the
    // save before it), else the shadow (not written since).
    const bool older = frame && frame != g_latest;
    if (older && !can_load(frame)) {
      ReleaseSRWLockExclusive(&g_lock);
      return 0;
    }
    if (g_valid) {
      for (uintptr_t page = addr & ~(kPage - 1); page < addr + len; page += kPage) {
        const uint8_t* sh = shadow_page(page);
        if (!sh) continue;
        if (older) {
          const uint32_t off = static_cast<uint32_t>(sh - g_shadow);
          for (uint64_t m = g_latest; m > frame; m = g_ring[m % kRing].prev) {
            const RingSlot& sl = g_ring[m % kRing];
            for (size_t i = 0; i < sl.undo_off.size(); ++i)
              if (sl.undo_off[i] == off) {
                sh = &sl.undo_bytes[i * kPage];
                break;
              }
          }
        }
        const uintptr_t lo = addr > page ? addr : page;
        const uintptr_t hi = addr + len < page + kPage ? addr + len : page + kPage;
        if (std::memcmp(reinterpret_cast<const void*>(lo), sh + (lo - page), hi - lo) != 0) {
          std::memcpy(reinterpret_cast<void*>(lo), sh + (lo - page), hi - lo);
          done += hi - lo;
        }
      }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return done;
  }
  for (uintptr_t page = addr & ~(kPage - 1); page < addr + len; page += kPage) {
    for (size_t i = hash_slot(page);; i = (i + 1) & (kHashSize - 1)) {
      if (g_hash[i] == 0) break;
      if (g_hash[i] != page + 1) continue;
      const uintptr_t lo = addr > page ? addr : page;
      const uintptr_t hi = addr + len < page + kPage ? addr + len : page + kPage;
      std::memcpy(reinterpret_cast<void*>(lo), g_pool + g_hash_idx[i] * kPage + (lo - page), hi - lo);
      done += hi - lo;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_lock);
  return done;
}

bool contains(uintptr_t p) {
  for (const Heap& h : g_heaps)
    if (p >= h.base && p < h.end) return true;
  return false;
}

bool restores(uintptr_t p) {
  for (const Heap& h : g_heaps)
    if (p >= h.base && p < h.end) return h.full;
  return false;
}
}  // namespace rb::page_cow
