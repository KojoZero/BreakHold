#include "core/sync_test.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/aux_heap.h"
#include "core/ring.h"
#include "core/res_refs.h"
#include "core/async_req.h"
#include "core/battle_heap.h"
#include "core/world_queue.h"
#include "core/cam_slots.h"
#include "core/kept_objs.h"
#include "core/crt_lists.h"
#include "core/listen_list.h"
#include "core/data_watch.h"
#include "core/orphans.h"
#include "core/area_task.h"
#include "core/crt_objs.h"
#include "core/link_guard.h"
#include "core/rng_watch.h"
#include "core/sound_once.h"
#include "core/watch_stream.h"
#include "core/setup_watch.h"
#include "core/app_queue.h"
#include "core/axis_map.h"
#include "core/config.h"
#include "core/flow_objs.h"
#include "core/fx_seek.h"
#include "core/page_cow.h"
#include "core/perf.h"
#include "core/sampler.h"
#include "hooks/rerun_skip.h"
#include "core/write_watch.h"
#include "core/coll_world.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_display.h"
#include "core/net_online.h"
#include "hooks/alloc_track.h"
#include "hooks/battle_input.h"
#include "hooks/frame_step.h"
#include "hooks/net_guard.h"
#include "hooks/world_update.h"

namespace rb::sync_test {
namespace {
// The battle heap, and heap +0x1530 (animation jobs' scratch; its free list looped in the depth-6 freeze,
// 2026-12-16: an allocation there spun forever holding the heap's mutex). Logs the first problems.
void heap_checks(const char* where) {
  battle_heap::check(where);
  battle_heap::check_slot(0x1530, where);
}
std::atomic<bool> g_want{false};  // set by the hotkey thread
std::atomic<int> g_want_depth{1};
bool g_running = false;           // frame thread's view
// Loopback rollback (toggle_net, Ctrl+F4): see the net_* functions below.
std::atomic<bool> g_net_want{false};
bool g_net_running = false;
std::atomic<bool> g_net_rerun{false};  // in_rerun()
// Online rollback (net_online): wanted while a linked modded peer plays a room match with us (poll_online, every
// frame), apart from the hotkeys (the online lockout's stop_all doesn't touch it). It runs the net machinery with
// the game's own netcode as the input source: g_online.
std::atomic<bool> g_online_want{false};
bool g_online = false;
int g_online_off_frames = 0;  // wanted() false for this many frames in a row
enum class Phase { A, B };
Phase g_phase = Phase::A;
bool g_cycle_ok = false;  // pass A completed (all its frames saved + stepped) and B should load

// Depth (docs/notes/08-rollback-window.md, step 5): pass A is `g_depth` frames, each saved; pass B loads the
// first of them and re-runs all of them in one displayed frame (the game's own frame, then
// frame_step::rerun_frame for the rest) with each frame's recorded timing and inputs. Depth 1 is the
// original test.
int g_depth = 1;
int g_k = 0;                // pass A frames done this cycle
uint64_t g_cycle_frame0 = 0;  // ring frame of the cycle's first save
struct CycleFrame {
  frame_step::Timing pre;
  battle_input::SyncInputs in;
  int steps = 0;
};
CycleFrame g_cf[ring::kSlots];
struct DeepStats {
  uint64_t cycles = 0, aborted_idle = 0, refused = 0, reran = 0;
  uint64_t aborted_round = 0;  // cycles dropped before their load: the round ended in pass A
  double load_ms = 0, rerun_ms = 0, max_ms = 0;  // load + every frame of pass B, per cycle
} g_ds;
double g_t_load0 = 0;  // when pass B's load started

// Gameplay check for the re-run skips (2026-12-17; ini rerun_skip_fns): both fighter objects (0x1c90 bytes each,
// 05-state.md) copied at the end of every pass A frame and compared after the same frame in pass B, where the
// skip list is active in every re-run frame but the last (as in Ctrl+F4). Pointer-like qwords are left out.
constexpr size_t kFighterBytes = 0x1c90;
struct FighterSnap {
  bool ok = false;
  uint8_t b[2][kFighterBytes];
};
FighterSnap g_fsnap_a[16];
struct FighterStats {
  uint64_t frames = 0, frames_diff = 0, last_frames = 0, last_diff = 0;
  std::map<uint32_t, uint64_t> offsets;  // (player << 16 | offset) -> frames it differed
  int lines = 0, pos_lines = 0;
  // Without / with the always-skipped functions (rerun_skip_fns) in pass B (ini rerun_skip_turns).
  uint64_t by_skip[2] = {}, diff_by_skip[2] = {}, pos_by_skip[2] = {};
} g_fs;
bool g_fs_skips = true;  // this cycle's pass B skips them
// Per deep-test candidate (rerun_skip_try), last entry = no candidate (baseline).
struct TrialStats {
  uint64_t cycles = 0, frames = 0, frames_diff = 0, last_frames = 0, last_diff = 0;
  double rerun_ms = 0;
};
std::vector<TrialStats> g_trials;
uint64_t g_trial_cycle = 0;
TrialStats* trial_stats() {
  const int n = rerun_skip::candidates();
  if (!n) return nullptr;
  if (g_trials.size() != static_cast<size_t>(n + 1)) g_trials.assign(n + 1, {});
  const int t = rerun_skip::trial();
  return &g_trials[t < 0 ? n : t];
}

bool snap_fighters(FighterSnap& s) {
  s.ok = false;
  for (int p = 0; p < 2; ++p) {
    const uintptr_t f = battle_input::fighter(p);
    if (!f) return false;
    __try {
      memcpy(s.b[p], reinterpret_cast<const void*>(f), kFighterBytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
    }
  }
  s.ok = true;
  return true;
}

bool ptr_like(uint64_t v) { return (v & 7) == 0 && v >= 0x1000000000ull && v < 0x800000000000ull; }

// Frame k of the cycle (0-based) in pass B against pass A.
void check_fighters(int k) {
  if (k < 0 || k >= 16 || !g_fsnap_a[k].ok) return;
  static FighterSnap b;
  if (!snap_fighters(b)) return;
  const bool last = k == g_depth - 1;
  ++g_fs.frames;
  ++g_fs.by_skip[g_fs_skips];
  if (last) ++g_fs.last_frames;
  int ndiff = 0;
  // A fighter in another place (run 33's online desyncs): always logged, with both positions and every differing offset.
  bool moved = false;
  for (int p = 0; p < 2; ++p) moved |= std::memcmp(g_fsnap_a[k].b[p] + 0x18, b.b[p] + 0x18, 12) != 0;
  if (moved) ++g_fs.pos_by_skip[g_fs_skips];
  if (moved && g_fs.pos_lines++ < 60)
    for (int p = 0; p < 2; ++p) {
      float a3[3], b3[3];
      uint16_t move = 0;
      std::memcpy(a3, g_fsnap_a[k].b[p] + 0x18, 12);
      std::memcpy(b3, b.b[p] + 0x18, 12);
      std::memcpy(&move, g_fsnap_a[k].b[p] + 0x68, 2);
      std::string offs;
      char t[12];
      for (size_t o = 0; o + 8 <= kFighterBytes && offs.size() < 500; o += 8) {
        uint64_t va, vb;
        memcpy(&va, g_fsnap_a[k].b[p] + o, 8);
        memcpy(&vb, b.b[p] + o, 8);
        if (va == vb || ptr_like(va) || ptr_like(vb)) continue;
        sprintf_s(t, " +%zx", o);
        offs += t;
      }
      RB_LOG("[fcheck] POSITION, B frame %d of %d, skips %s, ring frame %llu: P%d move %x A %.3f %.3f %.3f B %.3f %.3f %.3f | "
             "differ:%s", k + 1, g_depth, g_fs_skips ? "on" : "off", (unsigned long long)(g_cycle_frame0 + k), p + 1, move,
             a3[0], a3[1], a3[2], b3[0], b3[1], b3[2], offs.c_str());
    }
  for (int p = 0; p < 2; ++p)
    for (size_t o = 0; o + 8 <= kFighterBytes; o += 8) {
      uint64_t va, vb;
      memcpy(&va, g_fsnap_a[k].b[p] + o, 8);
      memcpy(&vb, b.b[p] + o, 8);
      if (va == vb || ptr_like(va) || ptr_like(vb)) continue;
      ++g_fs.offsets[static_cast<uint32_t>(p << 16 | o)];
      if (ndiff++ < 6 && g_fs.lines < 60) {
        ++g_fs.lines;
        RB_LOG("[fcheck] B frame %d of %d%s: P%d +0x%zx A %016llx B %016llx", k + 1, g_depth, last ? " (last)" : "", p + 1,
               o, (unsigned long long)va, (unsigned long long)vb);
      }
    }
  if (ndiff) {
    ++g_fs.frames_diff;
    ++g_fs.diff_by_skip[g_fs_skips];
    if (last) ++g_fs.last_diff;
  }
  if (TrialStats* ts = trial_stats()) {
    ++ts->frames;
    if (last) ++ts->last_frames;
    if (ndiff) {
      ++ts->frames_diff;
      if (last) ++ts->last_diff;
    }
  }
}

void log_fighter_stats() {
  if (!g_fs.frames) return;
  RB_LOG("[fcheck] fighters (0x%zx bytes each, pointers left out): %llu of %llu B frames differ from A; last frame of "
         "the cycle: %llu of %llu",
         kFighterBytes, (unsigned long long)g_fs.frames_diff, (unsigned long long)g_fs.frames,
         (unsigned long long)g_fs.last_diff, (unsigned long long)g_fs.last_frames);
  for (int s = 0; s < 2; ++s)
    RB_LOG("[fcheck]   skips %s: %llu frames, %llu differ, %llu in the position", s ? "on " : "off",
           (unsigned long long)g_fs.by_skip[s], (unsigned long long)g_fs.diff_by_skip[s], (unsigned long long)g_fs.pos_by_skip[s]);
  std::vector<std::pair<uint32_t, uint64_t>> v(g_fs.offsets.begin(), g_fs.offsets.end());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  for (size_t i = 0; i < v.size() && i < 16; ++i)
    RB_LOG("[fcheck]   P%u +0x%x: %llu frames", (v[i].first >> 16) + 1, v[i].first & 0xffff, (unsigned long long)v[i].second);
  const int n = rerun_skip::candidates();
  if (n && g_trials.size() == static_cast<size_t>(n + 1)) {
    const TrialStats& base = g_trials[n];
    const double base_ms = base.cycles ? base.rerun_ms / base.cycles : 0;
    RB_LOG("[fcheck] candidates (one per cycle, skipped in pass B's re-run frames but the last); baseline: %llu cycles, "
           "re-run %.2f ms per cycle, fighters differ in %llu of %llu frames",
           (unsigned long long)base.cycles, base_ms, (unsigned long long)base.frames_diff, (unsigned long long)base.frames);
    for (int i = 0; i < n; ++i) {
      const TrialStats& t = g_trials[i];
      const double ms = t.cycles ? t.rerun_ms / t.cycles : 0;
      RB_LOG("[fcheck]   %-11s %s: fighters differ in %llu of %llu frames, last frame %llu of %llu | re-run %.2f ms "
             "per cycle (%+.2f vs baseline), %llu cycles",
             rerun_skip::candidate_name(i), t.frames_diff || t.last_diff ? "CHANGES GAMEPLAY" : "fighters same   ",
             (unsigned long long)t.frames_diff, (unsigned long long)t.frames, (unsigned long long)t.last_diff,
             (unsigned long long)t.last_frames, ms, ms - base_ms, (unsigned long long)t.cycles);
    }
  }
}
bool g_test_paused = false;  // the sync test waits for the next round (outside the intro / fight states)
int g_test_flow = -2;        // battle-flow state last seen by the sync test

// Sim timing (game speed + step accumulator) before and after frame A, and A's step count.
frame_step::Timing g_timing_pre, g_timing_a;
int g_steps_a = 0;

// Frame A's result.
std::vector<uint8_t> g_region_a;
uintptr_t g_base_a = 0;
std::vector<std::pair<uintptr_t, size_t>> g_windows;
std::vector<uint8_t> g_exe_a;

// Scratch for B.
std::vector<uint8_t> g_region_b;
std::vector<uint8_t> g_exe_b;
std::vector<uintptr_t> g_headers;

// Allocation sites of gameplay state in the battle heap (notes 05-state): the fighter make_shared
// (block 0x1ca0 = control block + 0x1c90 fighter) and the per-fighter 0x109c0 companion block.
constexpr uint32_t kRvaFighterAlloc = 0x2b9028f;
constexpr uint32_t kRvaCompanionAlloc = 0x2b83b49;

// Aggregates.
constexpr uint32_t kRvaSoundInstAlloc = 0x24cd15f;  // make_shared in FUN_1424cd0f0 (async effect request)
bool g_sound_watched = false;

// Cosmetic block kinds: the async effect request manager's objects (docs/notes/08-rollback-window.md, "Effect
// requests"). A request turns ready (+0x4c) when the loader thread finishes its resource, at a real-time
// moment, so pass B can spawn or seek an effect a frame later than A. Differences in them are counted
// separately and don't make a step a mismatch. ini [debug] cosmetic_effects=0 counts them as mismatches again.
constexpr uint32_t kCosmeticCallers[] = {
    0x24cd15f,  // 0x80 make_shared request (FUN_1424cd0f0, from FUN_14380ca80)
    0x2a6db94,  // 0x78 make_shared (FUN_142a6db30)
    0x2a2543f,  // 0x10000 storage (FUN_142a253d0)
    0x2a2ace9,  // 0x80 make_shared spawn offset (FUN_142a2ac80)
};
int g_cosmetic_on = -1;
// Allocator bookkeeping: the bin table (region base up to the first block header: free-list heads) and the
// payload of free chunks. Live blocks and the heap end matching while these differ = the same free chunks,
// listed in another order (A and B freed in another order) or holding other stale bytes. Not game state;
// counted separately. Block headers (negative offsets) still count. ini [debug] allocator_noise (default 1).
int g_alloc_noise_on = -1;
bool cosmetic(uint32_t caller, int64_t block_size) {
  if (g_cosmetic_on < 0) g_cosmetic_on = config::get_int(L"debug", L"cosmetic_effects", 1) != 0;
  if (!g_cosmetic_on || block_size <= 0) return false;
  for (uint32_t c : kCosmeticCallers)
    if (c == caller) return true;
  return false;
}

struct HeapKey {
  int64_t block_size;  // user size from the header (0 = before the first block: bins)
  uint32_t caller;     // RVA of the allocating call site (0 = unknown)
  int64_t offset;      // offset from the user pointer (negative = header)
  bool operator<(const HeapKey& o) const {
    return std::tie(block_size, caller, offset) < std::tie(o.block_size, o.caller, o.offset);
  }
};
struct Agg {
  uint64_t tests = 0, mismatched = 0, exe_steps = 0, skipped = 0, size_diffs = 0;
  uint64_t idle = 0;              // A frames that ran 0 steps (slow motion, pause)
  uint64_t timing_mismatch = 0;   // B ran a different step count or ended with different timing
  uint64_t slow_frames = 0;       // A frames that started below normal speed
  uint64_t detail_logged = 0;
  uint64_t big_logged = 0;  // large divergences detailed (grouped by block)
  std::map<HeapKey, uint64_t> heap;
  std::map<HeapKey, std::pair<uint64_t, uint64_t>> sample;  // last A -> B values seen per field
  struct Kind {
    uint64_t steps = 0, words = 0;
  };
  std::map<std::pair<uint32_t, long long>, Kind> kinds;  // (caller, block size) -> steps differing, words
  uint64_t fighter_steps = 0;    // steps where a fighter object differed (gameplay state)
  uint64_t cosmetic_steps = 0;   // steps where only cosmetic kinds (effect requests) differed
  uint64_t alloc_steps = 0;      // steps where only allocator bookkeeping (bins, free chunks) differed (or with cosmetic)
  uint64_t companion_steps = 0;  // steps where a fighter's 0x109c0 companion block differed
  std::map<uint32_t, uint64_t> exe;  // RVA of the 8-byte word
  ULONGLONG last_summary = 0;
} g;

// Allocator events outside the battle heap during the test steps (any thread). The battle heap
// rolls back; these heaps don't, so a free in A leaves the restored heap pointing at a freed block.
std::atomic<bool> g_in_step{false};
std::mutex g_ev_mutex;
std::vector<alloc_track::Event> g_events[2];  // [0] = step A, [1] = step B
std::unordered_set<uintptr_t> g_born;           // blocks outside the battle heap allocated in a step since the save
std::map<uintptr_t, int> g_heap_off;           // heap object -> manager offset (cache)
struct EvKey {
  int heap_off;
  uint32_t caller;
  size_t size;
  bool operator<(const EvKey& o) const {
    return std::tie(heap_off, caller, size) < std::tie(o.heap_off, o.caller, o.size);
  }
};
struct EvAgg {
  uint64_t alloc_a = 0, free_a = 0, alloc_b = 0, free_b = 0, double_free = 0, leaked = 0;
};
std::map<EvKey, EvAgg> g_ev_agg;
uint64_t g_ev_cycles_logged = 0, g_double_frees = 0;
std::atomic<int> g_ev_relog{0};  // log the next N cycles' outside events too (relog_events)
constexpr int kBattleHeapOff = 0x9f0;

int heap_off_locked(uintptr_t heap) {
  auto it = g_heap_off.find(heap);
  if (it != g_heap_off.end()) return it->second;
  const int off = alloc_track::heap_offset(heap);
  g_heap_off[heap] = off;
  return off;
}

// Battle-heap allocations/frees from threads outside the world update while the test runs: they
// change the heap between a load and the replay (or during it) and make the replay allocate
// elsewhere. Keyed by (free, caller), with the phase and whether a test step was running.
std::map<std::tuple<bool, uint32_t, char>, uint64_t> g_bh_off;
uint64_t g_bh_off_logged = 0;

// Battle-heap blocks allocated in the current cycle's A and B steps (any thread), to spot frees
// that reach a block across the load (a free of A's block after the load hits B's live block or
// a free one: the replay's twin of the same object, or a double free).
std::unordered_set<uintptr_t> g_bh_alloc[2];
uint64_t g_bh_cross = 0;  // off-step frees of blocks allocated in A, made after the load
// Battle-heap event sequence of pass A; pass B is checked against it as it runs, and the first
// event that differs is logged with B's stack (where the replay takes another path).
struct SeqEv {
  bool free;
  uintptr_t ptr;
  size_t size;
  uint32_t caller;
  bool world;
  uint32_t stack[20];  // image RVAs (A's events only)
};
std::vector<SeqEv> g_seq_a;
int g_seq_tail = 0;  // B events still to log after the split

// Image RVAs of the current stack (skipping our own frames), zero-terminated.
void capture_rvas(uint32_t (&out)[20]) {
  void* frames[32] = {};
  const USHORT n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
  const uintptr_t base = mem::image_base();
  int k = 0;
  for (USHORT j = 0; j < n && k < 20; ++j) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(frames[j]);
    if (a > base && a < base + 0x9000000) out[k++] = static_cast<uint32_t>(a - base);
  }
  if (k < 20) out[k] = 0;
}
void fmt_rvas(const uint32_t (&r)[20], char* buf, size_t cap) {
  int len = 0;
  buf[0] = 0;
  for (int k = 0; k < 20 && r[k] && len < static_cast<int>(cap) - 16; ++k)
    len += sprintf_s(buf + len, cap - len, " +0x%x", r[k]);
}
size_t g_seq_b = 0;
std::atomic<DWORD> g_step_tid{0};  // thread running the test step (other threads' events are left out)
bool g_seq_diverged = false;
uint64_t g_seq_logged = 0;

void on_alloc_event(const alloc_track::Event& e) {
  if (!g_running && !g_net_running) return;
  flow_objs::on_alloc(e);
  std::lock_guard lock(g_ev_mutex);
  if (g_net_running) {  // only what res_refs / coll_world need (born_in_cycle)
    if (heap_off_locked(e.heap) == kBattleHeapOff) return;
    if (e.free)
      g_born.erase(e.ptr);
    else if (g_in_step && g_born.size() < 1000000)
      g_born.insert(e.ptr);
    return;
  }
  if (heap_off_locked(e.heap) == kBattleHeapOff) {
    const bool step = g_in_step.load();
    const int ph = g_phase == Phase::A ? 0 : 1;
    if (step && !e.free) g_bh_alloc[ph].insert(e.ptr);
    const bool step_thread = GetCurrentThreadId() == g_step_tid.load();
    if (step && step_thread && ph == 0 && g_seq_a.size() < 200000) {
      SeqEv ev{e.free, e.ptr, e.size, e.caller, world_update::in_world(), {}};
      capture_rvas(ev.stack);
      g_seq_a.push_back(ev);
    }
    if (step && step_thread && ph == 1 && g_seq_diverged && g_seq_tail > 0) {
      --g_seq_tail;
      uint32_t r[20] = {};
      capture_rvas(r);
      char st[260];
      fmt_rvas(r, st, sizeof(st));
      RB_LOG("[sync]   B then #%zu: %s %p size 0x%zx caller +0x%x %s |%s", g_seq_b++, e.free ? "free " : "alloc",
             reinterpret_cast<void*>(e.ptr), e.size, e.caller, world_update::in_world() ? "W" : "-", st);
    }
    if (step && step_thread && ph == 1 && !g_seq_diverged) {
      const size_t i = g_seq_b++;
      const bool same = i < g_seq_a.size() && g_seq_a[i].free == e.free && g_seq_a[i].ptr == e.ptr &&
                        // a free's size/caller come from the tracker's live map, which isn't rolled back:
                        // a block made before the save and freed in A is unknown when B frees it
                        (e.free || (g_seq_a[i].size == e.size && g_seq_a[i].caller == e.caller));
      if (!same) {
        g_seq_diverged = true;
        if (g_seq_logged++ < 12) {
          void* frames[24] = {};
          const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
          char stack[400];
          int len = 0;
          const uintptr_t base = mem::image_base();
          for (USHORT k = 0; k < n && len < 360; ++k) {
            const uintptr_t a = reinterpret_cast<uintptr_t>(frames[k]);
            if (a > base && a < base + 0x9000000)
              len += sprintf_s(stack + len, sizeof(stack) - len, " +0x%llx", static_cast<unsigned long long>(a - base));
          }
          stack[len] = 0;
          char prev[200] = "";
          if (i > 0 && i - 1 < g_seq_a.size())
            sprintf_s(prev, "; previous (same in both): %s %p size 0x%zx caller +0x%x", g_seq_a[i - 1].free ? "free" : "alloc",
                      reinterpret_cast<void*>(g_seq_a[i - 1].ptr), g_seq_a[i - 1].size, g_seq_a[i - 1].caller);
          if (i < g_seq_a.size())
            RB_LOG("[sync] B LEAVES A's PATH at battle-heap event %zu of %zu: A %s %p size 0x%zx caller +0x%x, B %s %p "
                   "size 0x%zx caller +0x%x, thread %lu, %s%s | B stack%s",
                   i, g_seq_a.size(), g_seq_a[i].free ? "free" : "alloc", reinterpret_cast<void*>(g_seq_a[i].ptr),
                   g_seq_a[i].size, g_seq_a[i].caller, e.free ? "free" : "alloc", reinterpret_cast<void*>(e.ptr), e.size,
                   e.caller, GetCurrentThreadId(), world_update::in_world() ? "in world" : "outside world", prev, stack);
          else
            RB_LOG("[sync] B LEAVES A's PATH: event %zu beyond A's %zu: B %s %p size 0x%zx caller +0x%x%s | B stack%s", i,
                   g_seq_a.size(), e.free ? "free" : "alloc", reinterpret_cast<void*>(e.ptr), e.size, e.caller, prev,
                   stack);
          if (i < g_seq_a.size()) {
            for (size_t j = i; j < g_seq_a.size() && j < i + 10; ++j) {
              const SeqEv& a = g_seq_a[j];
              char st[260];
              fmt_rvas(a.stack, st, sizeof(st));
              RB_LOG("[sync]   A #%zu: %s %p size 0x%zx caller +0x%x %s |%s", j, a.free ? "free " : "alloc",
                     reinterpret_cast<void*>(a.ptr), a.size, a.caller, a.world ? "W" : "-", st);
            }
          }
          g_seq_tail = 10;
        }
      }
    }
    if (world_update::in_world()) return;
    // In a step: 'A'/'B'. Between steps: 'a' = after A, before the load; 'b' = after B.
    const char where = step ? (ph ? 'B' : 'A') : (ph ? 'a' : 'b');
    ++g_bh_off[{e.free, e.caller, where}];
    const bool from_a = g_bh_alloc[0].count(e.ptr) != 0, from_b = g_bh_alloc[1].count(e.ptr) != 0;
    if (e.free && from_a && (where == 'B' || where == 'b')) ++g_bh_cross;
    if (g_bh_off_logged++ < 80) {
      void* frames[12] = {};
      const USHORT n = RtlCaptureStackBackTrace(1, 12, frames, nullptr);
      char stack[200];
      int len = 0;
      const uintptr_t base = mem::image_base();
      for (USHORT i = 0; i < n && len < 170; ++i) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a > base && a < base + 0x9000000)
          len += sprintf_s(stack + len, sizeof(stack) - len, " +0x%llx", static_cast<unsigned long long>(a - base));
      }
      stack[len] = 0;
      RB_LOG("[sync] battle heap %s off the step (%c): %p size 0x%zx alloc caller +0x%x thread %lu%s%s%s |%s",
             e.free ? "free " : "alloc", where, reinterpret_cast<void*>(e.ptr), e.size, e.caller,
             GetCurrentThreadId(), from_a ? ", allocated in A" : "", from_b ? ", allocated in B" : "",
             e.free && !e.size ? ", UNKNOWN block" : "", stack);
    }
    return;
  }
  if (e.free) {
    g_born.erase(e.ptr);
  } else if (g_in_step && g_born.size() < 1000000) {
    g_born.insert(e.ptr);
  }
  if (!g_in_step) return;
  auto& v = g_events[g_phase == Phase::A ? 0 : 1];
  if (v.size() < 4096) v.push_back(e);
}

// After B: what happened outside the battle heap in A and B.
void analyse_events() {
  std::lock_guard lock(g_ev_mutex);
  auto& ea = g_events[0];
  auto& eb = g_events[1];
  if (ea.empty() && eb.empty()) return;
  std::set<uintptr_t> freed_a, alloc_a;
  for (auto& e : ea) {
    const EvKey k{heap_off_locked(e.heap), e.caller, e.size};
    auto& s = g_ev_agg[k];
    if (e.free) {
      ++s.free_a;
      freed_a.insert(e.ptr);
      alloc_a.erase(e.ptr);
    } else {
      ++s.alloc_a;
      alloc_a.insert(e.ptr);
    }
  }
  size_t doubles = 0;
  for (auto& e : eb) {
    const EvKey k{heap_off_locked(e.heap), e.caller, e.size};
    auto& s = g_ev_agg[k];
    if (e.free) {
      ++s.free_b;
      if (freed_a.count(e.ptr)) {  // freed in A, restored heap still owned it, freed again in B
        ++s.double_free;
        ++doubles;
      }
    } else {
      ++s.alloc_b;
    }
  }
  for (auto& e : ea)
    if (!e.free && alloc_a.count(e.ptr)) ++g_ev_agg[EvKey{heap_off_locked(e.heap), e.caller, e.size}].leaked;
  g_double_frees += doubles;
  const bool relog = g_ev_relog.load() > 0;
  if (relog) g_ev_relog.fetch_sub(1);
  if (relog || g_ev_cycles_logged < 5 || (doubles && g_ev_cycles_logged < 20)) {
    ++g_ev_cycles_logged;
    RB_LOG("[sync]   outside battle heap: A %zu events, B %zu events, %zu freed in both", ea.size(), eb.size(), doubles);
    int n = 0;
    for (int ph = 0; ph < 2; ++ph)
      for (auto& e : g_events[ph]) {
        if (++n > (relog ? 60 : 24)) break;
        RB_LOG("[sync]     %c %s heap +0x%x %p size 0x%zx caller +0x%x", ph ? 'B' : 'A', e.free ? "free " : "alloc",
               heap_off_locked(e.heap), reinterpret_cast<void*>(e.ptr), e.size, e.caller);
      }
  }
}

// Not in a loaded module or this thread's stack (those get the crash log's own description).
bool heap_like(uintptr_t addr) {
  if (addr < 0x100000000ull) return false;  // small integers; the game's heaps are far above 4 GB
  HMODULE m = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(addr), &m))
    return false;
  ULONG_PTR lo = 0, hi = 0;
  GetCurrentThreadStackLimits(&lo, &hi);
  return addr < lo || addr >= hi;
}

// Crash-report note: which tracked block an address is in, and the newest recorded free of a block containing it
// (alloc_track free history).
const char* crash_note(uintptr_t addr) {
  static thread_local char buf[700];
  alloc_track::Block b;
  if (addr < 0x10000) return nullptr;
  int len = 0;
  buf[0] = 0;
  if (!alloc_track::try_find(addr, b)) {
    uintptr_t bb = 0, be = 0, bw = 0;
    if (page_cow::contains(addr))
      len = std::snprintf(buf, sizeof buf, "<- untracked, in a page_cow heap (%s)", page_cow::restores(addr) ? "full" : "copy only");
    else if (battle_heap::region(bb, be, bw) && addr >= bb && addr < be)
      len = std::snprintf(buf, sizeof buf, "<- untracked, in the battle heap");
  } else {
    len = std::snprintf(buf, sizeof buf, "<- heap +0x%x block 0x%llx size 0x%zx +0x%llx caller +0x%x",
                        alloc_track::heap_offset(b.heap), static_cast<unsigned long long>(b.base), b.size,
                        static_cast<unsigned long long>(addr - b.base), b.caller[0]);
  }
  alloc_track::FreeRec f;
  uint64_t age = 0;
  if (alloc_track::last_free(addr, f, age) && len >= 0 && len < static_cast<int>(sizeof buf) - 100) {
    len += std::snprintf(buf + len, sizeof buf - len,
                         "%sFREED %u ms ago (%llu frees since): heap +0x%x block 0x%llx size 0x%zx +0x%llx alloc caller "
                         "+0x%x, thread %u, ring frame %llu (loading %llu), %s%s%s | free stack",
                         len ? "; " : "<- ", GetTickCount() - f.ms, (unsigned long long)age, alloc_track::heap_offset(f.heap),
                         (unsigned long long)f.ptr, f.size, (unsigned long long)(addr - f.ptr), f.alloc_caller, f.tid,
                         (unsigned long long)f.latest, (unsigned long long)f.loading,
                         f.flags & alloc_track::kFreeInStep ? "in a test step" : "outside test steps",
                         f.flags & alloc_track::kFreeRerun ? ", during a rollback re-run" : "",
                         f.flags & alloc_track::kFreeSimThread ? ", sim thread" : "");
    for (int k = 0; k < 8 && f.stack[k] && len > 0 && len < static_cast<int>(sizeof buf) - 16; ++k)
      len += std::snprintf(buf + len, sizeof buf - len, " +0x%x", f.stack[k]);
  } else if (len >= 0 && len < static_cast<int>(sizeof buf) - 100 && heap_like(addr)) {
    uint64_t total = 0;
    uint32_t oldest = 0;
    alloc_track::free_history_span(total, oldest);
    if (total)
      len += std::snprintf(buf + len, sizeof buf - len, "%sno free of it in the history (last %llu frees, %u ms)",
                           len ? "; " : "<- ", (unsigned long long)(total < (1u << 19) ? total : (1u << 19)),
                           GetTickCount() - oldest);
  }
  return buf[0] ? buf : nullptr;
}

void copy_exe(std::vector<uint8_t>& out) {
  size_t total = 0;
  for (auto& w : g_windows) total += w.second;
  out.resize(total);
  size_t at = 0;
  for (auto& w : g_windows) {
    std::memcpy(out.data() + at, reinterpret_cast<const void*>(w.first), w.second);
    at += w.second;
  }
}

HeapKey classify(uintptr_t addr) {
  // Largest header <= addr.
  auto it = std::upper_bound(g_headers.begin(), g_headers.end(), addr);
  if (it == g_headers.begin()) return {0, 0, static_cast<int64_t>(addr - g_base_a)};
  const uintptr_t hdr = *(it - 1);
  const int64_t raw = reinterpret_cast<const int64_t*>(hdr)[1];
  const int64_t size = raw < 0 ? -raw : raw;
  HeapKey k{raw < 0 ? size : -size, 0, static_cast<int64_t>(addr) - static_cast<int64_t>(hdr + 0x20)};
  alloc_track::Block b;
  if (alloc_track::find(hdr + 0x20, b)) k.caller = b.caller[0];
  return k;
}

bool allocator_noise(const HeapKey& k) {
  if (g_alloc_noise_on < 0) g_alloc_noise_on = config::get_int(L"debug", L"allocator_noise", 1) != 0;
  if (!g_alloc_noise_on) return false;
  return (k.block_size == 0 && k.caller == 0) || (k.block_size < 0 && k.offset >= 0);
}

template <class M>
std::vector<std::pair<typename M::key_type, uint64_t>> top(const M& m, size_t n) {
  std::vector<std::pair<typename M::key_type, uint64_t>> v(m.begin(), m.end());
  std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
  if (v.size() > n) v.resize(n);
  return v;
}

// One 8-byte word as hex and as two floats (most of the diverging fields are floats).
void fmt_word(char* out, size_t cap, uint64_t v) {
  float lo, hi;
  const uint32_t l = static_cast<uint32_t>(v), h = static_cast<uint32_t>(v >> 32);
  std::memcpy(&lo, &l, 4);
  std::memcpy(&hi, &h, 4);
  sprintf_s(out, cap, "%016llx (%.4g %.4g)", static_cast<unsigned long long>(v), lo, hi);
}

// Every kind of block that differed, grouped: how many steps, how many words, and its top fields
// with the last A -> B values seen. Triage: gameplay (fighters, collision, hits) vs cosmetic.
void kinds_report() {
  std::vector<std::pair<std::pair<uint32_t, long long>, Agg::Kind>> v(g.kinds.begin(), g.kinds.end());
  std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.steps > y.second.steps; });
  std::map<std::pair<uint32_t, long long>, std::vector<std::pair<int64_t, uint64_t>>> fields;
  for (auto& [k, c] : g.heap) fields[{k.caller, static_cast<long long>(k.block_size)}].push_back({k.offset, c});
  RB_LOG("[sync] kinds of block that differed: %zu (steps where a fighter object differed: %llu, a fighter "
         "companion 0x109c0 block: %llu, of %llu)",
         v.size(), (unsigned long long)g.fighter_steps, (unsigned long long)g.companion_steps,
         (unsigned long long)g.tests);
  int lines = 0;
  for (auto& [key, kd] : v) {
    if (lines++ >= 80) break;
    auto& fl = fields[key];
    std::sort(fl.begin(), fl.end(), [](auto& x, auto& y) { return x.second > y.second; });
    const char* tag = key.second == 0              ? " (bin table: allocator, not counted)"
                      : key.second < 0                  ? " (free chunk: payload not counted, header counted)"
                      : key.first == kRvaFighterAlloc   ? " FIGHTER"
                      : key.first == kRvaCompanionAlloc ? " FIGHTER-COMPANION"
                      : cosmetic(key.first, key.second) ? " cosmetic (effect request)"
                      : key.first == 0x2a7ce71          ? " (list node, probably effects; counted)"
                                                         : "";
    RB_LOG("[sync]   kind block 0x%llx caller +0x%x%s: %llu steps, %llu words (%.1f per step), %zu fields",
           static_cast<unsigned long long>(key.second < 0 ? -key.second : key.second), key.first, tag,
           (unsigned long long)kd.steps, (unsigned long long)kd.words, kd.steps ? double(kd.words) / kd.steps : 0.0,
           fl.size());
    for (size_t i = 0; i < fl.size() && i < 4; ++i) {
      const HeapKey hk{key.second, key.first, fl[i].first};
      auto it = g.sample.find(hk);
      char sa[64] = "?", sb[64] = "?";
      if (it != g.sample.end()) {
        fmt_word(sa, sizeof sa, it->second.first);
        fmt_word(sb, sizeof sb, it->second.second);
      }
      RB_LOG("[sync]       off %s0x%llx: %llu steps, last %s -> %s", fl[i].first < 0 ? "-" : "+",
             static_cast<unsigned long long>(fl[i].first < 0 ? -fl[i].first : fl[i].first),
             (unsigned long long)fl[i].second, sa, sb);
    }
  }
}

void mt_report();  // per-module save/load times (below)
size_t words_in_heap_locks(const std::map<uint32_t, uint64_t>& m);  // (below)
void summary(const char* why, size_t n) {
  RB_LOG("[sync] %s: %llu steps tested, %llu heap MISMATCHES, %llu TIMING mismatches, %llu skipped, "
         "%llu idle (0-step) frames, %llu slow-motion frames, %llu heap-size diffs | %zu distinct heap fields | "
         "%llu steps with unrestored exe words differing (%zu words) | not counted: %llu steps with only cosmetic "
         "(effect request) differences, %llu with allocator bookkeeping (bins, free chunks; maybe cosmetic too)",
         why, g.tests, g.mismatched, g.timing_mismatch, g.skipped, g.idle, g.slow_frames, g.size_diffs,
         g.heap.size(), g.exe_steps, g.exe.size(), (unsigned long long)g.cosmetic_steps,
         (unsigned long long)g.alloc_steps);
  if (const size_t kw = words_in_heap_locks(g.exe))
    RB_LOG("[sync]   %zu of the unrestored exe words are page_cow heap mutexes (kept out of loads)", kw);
  for (auto& [k, c] : top(g.heap, n))
    RB_LOG("[sync]   heap %s block 0x%llx caller +0x%x off %s0x%llx : %llu steps", k.block_size < 0 ? "FREE" : "",
           static_cast<unsigned long long>(k.block_size < 0 ? -k.block_size : k.block_size), k.caller,
           k.offset < 0 ? "-" : "+", static_cast<unsigned long long>(k.offset < 0 ? -k.offset : k.offset),
           static_cast<unsigned long long>(c));
  if (g_depth > 1)
    RB_LOG("[sync]   depth %d: %llu cycles, %llu aborted (a 0-step frame in pass A), %llu refused (frame not loadable); "
           "pass B (load + %d frames): avg %.2f ms (load %.2f, re-run %.2f), max %.2f ms",
           g_depth, (unsigned long long)g_ds.cycles, (unsigned long long)g_ds.aborted_idle,
           (unsigned long long)g_ds.refused, g_depth, g_ds.cycles ? (g_ds.load_ms + g_ds.rerun_ms) / g_ds.cycles : 0.0,
           g_ds.cycles ? g_ds.load_ms / g_ds.cycles : 0.0, g_ds.cycles ? g_ds.rerun_ms / g_ds.cycles : 0.0, g_ds.max_ms);
  RB_LOG("[sync]   round ends: %llu cycles dropped before their load", (unsigned long long)g_ds.aborted_round);
  if (g_depth > 1) frame_step::log_task2_skips();
  log_fighter_stats();
  rerun_skip::log_stats();
  net_guard::log_stats();
  frame_step::log_job_overlap();
  alloc_track::log_slot_usage(0x1530, "sync stats");
  battle_heap::log_stats();
  aux_heap::log_stats();
  res_refs::log_stats();
  async_req::log_stats();
  world_queue::log_stats();
  cam_slots::log_stats();
  kept_objs::log_stats();
  crt_objs::log_stats();
  link_guard::log_stats();
  sound_once::log_stats();
  rng_watch::log_stats();
  battle_input::log_sync_stats();
  setup_watch::log_stats();
  crt_lists::log_stats();
  listen_list::log_stats();
  data_watch::log_stats();
  orphans::log_stats();
  app_queue::log_stats();
  page_cow::log_stats();
  flow_objs::log_stats();
  coll_world::log_stats();
  for (auto& [rva, c] : top(g.exe, n / 4))
    RB_LOG("[sync]   exe +0x%x : %llu steps", rva, static_cast<unsigned long long>(c));
  std::lock_guard lock(g_ev_mutex);
  RB_LOG("[sync]   battle heap events off the step thread: %zu kinds; %llu frees of A's blocks after the load",
         g_bh_off.size(), static_cast<unsigned long long>(g_bh_cross));
  for (auto& [k, c] : top(g_bh_off, 20))
    RB_LOG("[sync]     %s caller +0x%x %s: %llu", std::get<0>(k) ? "free " : "alloc", std::get<1>(k),
           std::get<2>(k) == 'a' ? "after A (before the load)" : std::get<2>(k) == 'b' ? "after B"
           : std::get<2>(k) == 'A' ? "during A" : "during B",
           static_cast<unsigned long long>(c));
  RB_LOG("[sync]   outside battle heap during test steps: %zu kinds, %llu freed in both A and B", g_ev_agg.size(),
         static_cast<unsigned long long>(g_double_frees));
  std::vector<std::pair<EvKey, EvAgg>> v(g_ev_agg.begin(), g_ev_agg.end());
  std::sort(v.begin(), v.end(), [](auto& x, auto& y) {
    return x.second.double_free * 1000 + x.second.free_a + x.second.alloc_a >
           y.second.double_free * 1000 + y.second.free_a + y.second.alloc_a;
  });
  if (v.size() > n) v.resize(n);
  for (auto& [k, s] : v)
    RB_LOG("[sync]     heap +0x%x caller +0x%x size 0x%zx: A alloc %llu free %llu | B alloc %llu free %llu | "
           "both-freed %llu, A-alloc-kept %llu",
           k.heap_off, k.caller, k.size, (unsigned long long)s.alloc_a, (unsigned long long)s.free_a,
           (unsigned long long)s.alloc_b, (unsigned long long)s.free_b, (unsigned long long)s.double_free,
           (unsigned long long)s.leaked);
}

void compare() {
  ++g.tests;
  const bool log_detail = g.detail_logged < 3;
  int logged = 0;
  size_t heap_diffs = 0, exe_diffs = 0, cosmetic_diffs = 0, alloc_diffs = 0;
  bool headers_ready = false;

  if (g_region_b.size() != g_region_a.size()) ++g.size_diffs;
  const size_t n = std::min(g_region_a.size(), g_region_b.size()) / 8;
  const auto* a = reinterpret_cast<const uint64_t*>(g_region_a.data());
  const auto* b = reinterpret_cast<const uint64_t*>(g_region_b.data());
  std::map<HeapKey, bool> seen;  // count each field once per step
  struct First {
    uintptr_t addr;
    uint64_t va, vb;
    size_t words;
  };
  std::map<std::pair<uint32_t, long long>, First> by_block;  // (caller, block size) -> first diff
  for (size_t i = 0; i < n; ++i) {
    if (a[i] == b[i]) continue;
    if (!headers_ready) {
      battle_heap::block_headers(g_headers);
      headers_ready = true;
    }
    const uintptr_t addr = g_base_a + i * 8;
    const HeapKey k = classify(addr);
    const bool noise = allocator_noise(k);
    if (cosmetic(k.caller, k.block_size)) ++cosmetic_diffs;
    else if (noise) ++alloc_diffs;
    else ++heap_diffs;
    // Who writes the 0x80 effect request blocks that differ? (2026-12-17 answer: only the step thread, the
    // battle update and the async consumer FUN_14380ddf0; see "Effect requests" in notes 08.) Watches the
    // first one's +0x8 and +0x40 for the rest of the test. ini [debug] sound_watch=1 (default 0).
    if (!g_sound_watched && k.caller == kRvaSoundInstAlloc && k.block_size == 0x80 && data_watch::enabled() &&
        config::get_int(L"debug", L"sound_watch", 0)) {
      g_sound_watched = true;
      const uintptr_t base = addr - static_cast<uintptr_t>(k.offset);
      RB_LOG("[sync] effect request block %p (caller +0x%x) differs at off %lld: watching +0x8 and +0x40",
             reinterpret_cast<void*>(base), k.caller, static_cast<long long>(k.offset));
      if (!data_watch::arm(base + 0x8, "effect req +0x8 (uses)") || !data_watch::arm(base + 0x40, "effect req +0x40"))
        RB_LOG("[sync] sound watch: no free debug register");
    }
    if (!seen[k]) {
      seen[k] = true;
      ++g.heap[k];
      g.sample[k] = {a[i], b[i]};
    }
    auto it = by_block.try_emplace({k.caller, static_cast<long long>(k.block_size)}, First{addr, a[i], b[i], 0}).first;
    ++it->second.words;
    if (log_detail && logged < 24 && !cosmetic(k.caller, k.block_size) && !noise) {
      ++logged;
      RB_LOG("[sync]     heap %p (block 0x%llx caller +0x%x off %lld): %016llx -> %016llx",
             reinterpret_cast<void*>(addr), static_cast<unsigned long long>(k.block_size), k.caller,
             static_cast<long long>(k.offset), static_cast<unsigned long long>(a[i]),
             static_cast<unsigned long long>(b[i]));
    }
  }
  {
    bool fighter = false, companion = false;
    for (auto& [key, f] : by_block) {
      auto& kd = g.kinds[key];
      ++kd.steps;
      kd.words += f.words;
      if (key.second > 0 && key.first == kRvaFighterAlloc) fighter = true;
      if (key.second > 0 && key.first == kRvaCompanionAlloc) companion = true;
    }
    g.fighter_steps += fighter;
    g.companion_steps += companion;
  }
  // A large divergence (many kinds of block, or B's heap ended elsewhere): one line per kind.
  if ((by_block.size() > 6 || g_region_b.size() != g_region_a.size()) && g.big_logged < 3) {
    ++g.big_logged;
    RB_LOG("[sync] step %llu: LARGE divergence: %zu heap words in %zu kinds of block, heap end %zu vs %zu bytes",
           g.tests, heap_diffs, by_block.size(), g_region_a.size(), g_region_b.size());
    int lines = 0;
    for (auto& [key, f] : by_block) {
      if (lines++ >= 60) break;
      RB_LOG("[sync]     block 0x%llx caller +0x%x: %zu words, first at %p: %016llx -> %016llx",
             static_cast<unsigned long long>(key.second < 0 ? -key.second : key.second), key.first, f.words,
             reinterpret_cast<void*>(f.addr), static_cast<unsigned long long>(f.va), static_cast<unsigned long long>(f.vb));
    }
  }

  size_t at = 0;
  for (auto& w : g_windows) {
    for (size_t o = 0; o + 8 <= w.second; o += 8) {
      uint64_t va, vb;
      std::memcpy(&va, g_exe_a.data() + at + o, 8);
      std::memcpy(&vb, g_exe_b.data() + at + o, 8);
      if (va == vb) continue;
      ++exe_diffs;
      const uint32_t rva = static_cast<uint32_t>(w.first + o - mem::rva(0));
      ++g.exe[rva];
    }
    at += w.second;
  }

  // Exe windows aren't restored by load (only heap-pointer chunks are), so exe differences are
  // expected; they're aggregated but don't count as a mismatch. A mismatch = the heap diverged.
  if (exe_diffs) ++g.exe_steps;
  if (heap_diffs || g_region_b.size() != g_region_a.size()) {
    ++g.mismatched;
    if (log_detail) {
      ++g.detail_logged;
      RB_LOG("[sync] step %llu MISMATCH: %zu heap words, %zu exe words, heap end %zu vs %zu bytes (details above)",
             g.tests, heap_diffs, exe_diffs, g_region_a.size(), g_region_b.size());
    } else if (g.mismatched <= 2000) {
      // One short line per mismatched step past the detailed ones, to line them up with other per-cycle
      // logs (e.g. [rng] hit voices started) by frame.
      char kinds[400];
      int kn = 0;
      for (auto& [key, f] : by_block) {
        if (kn > 340) break;
        kn += sprintf_s(kinds + kn, sizeof kinds - kn, " +0x%x/0x%llx:%zu", key.first,
                       static_cast<unsigned long long>(key.second < 0 ? -key.second : key.second), f.words);
      }
      if (!kn) kinds[0] = 0;
      RB_LOG("[sync] step %llu frame %llu mismatch: %zu heap words (+%zu cosmetic, +%zu allocator); kinds "
             "(caller/size:words):%s",
             g.tests, (unsigned long long)ring::latest(), heap_diffs, cosmetic_diffs, alloc_diffs, kinds);
    }
  } else if (alloc_diffs) {
    ++g.alloc_steps;
  } else if (cosmetic_diffs) {
    ++g.cosmetic_steps;
  }

  const ULONGLONG now = GetTickCount64();
  if (now - g.last_summary >= 10'000) {
    g.last_summary = now;
    summary("so far", 12);
    mt_report();
    sampler::report();
  }
}

// Where the world object (and its slow-motion request tree, +0x47b8) lives relative to the
// battle heap: if it's outside, its tree header/size aren't rolled back.
void log_world_location() {
  constexpr uintptr_t kRvaWorldGlobal = 0x5e63390;
  const uintptr_t world = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaWorldGlobal));
  uintptr_t base = 0, end = 0, wrapper = 0;
  if (!world || !battle_heap::region(base, end, wrapper)) return;
  const auto inside = [&](uintptr_t p) { return p >= base && p < end ? "inside" : "OUTSIDE"; };
  const uintptr_t tree = *reinterpret_cast<uintptr_t*>(world + 0x47b8);
  RB_LOG("[sync] world %p %s the battle heap; slow-motion flag %u, tree head %p %s, size %llu", reinterpret_cast<void*>(world),
         inside(world), *reinterpret_cast<uint8_t*>(world + 0x47b4), reinterpret_cast<void*>(tree), inside(tree),
         static_cast<unsigned long long>(*reinterpret_cast<uint64_t*>(world + 0x47c0)));
}

void stop() {
  battle_input::sync_end();
  g_running = false;
  alloc_track::set_listener(nullptr);
  res_refs::close();
  async_req::close();
  world_queue::close();
  cam_slots::close();
  kept_objs::close();
  crt_objs::close();
  crt_lists::close();
  listen_list::fix("close");
  data_watch::mark("test stops");
  orphans::on_close();
  data_watch::disarm_all();
  area_task::on_stop();
  app_queue::close();
  axis_map::close();
  fx_seek::close();
  flow_objs::close();
  page_cow::close();
  aux_heap::close();
  async_req::set_phase('-');
  cam_slots::set_phase('-');
  coll_world::set_phase('-');
  link_guard::set_phase('-');
  setup_watch::set_phase('-');
  summary("STOPPED", 40);
  kinds_report();
  ring::set_depth(1);
  perf::report("sync test stopped");
}
}  // namespace

namespace {
// Per-module cost of save_all / load_all (ms), reported with the [net] / [sync] stats every 10 s, then reset.
struct ModTime {
  const char* name = nullptr;
  double ms = 0, max = 0;
  uint64_t n = 0;
};
ModTime g_mt[96];
int g_mt_n = 0;
std::mutex g_mt_m;  // battle_heap::save also adds from the save worker
std::atomic<int> g_slow_logged{0};
void mt_add(const char* name, double ms) {
  // A single save/load part over 10 ms (2026-12-23: 147 / 128 ms maxima at the start of a match and of round 2),
  // with the time and frame so it can be placed against the intro / fight lines. Not the per-rollback totals (R ...).
  if (ms >= 10 && name[0] != 'R' && g_slow_logged.fetch_add(1) < 400)
    RB_LOG("[perf] slow part: %s %.1f ms (ring frame %llu, thread %lu)", name, ms, (unsigned long long)ring::latest(),
           GetCurrentThreadId());
  std::lock_guard lock(g_mt_m);
  int i = 0;
  while (i < g_mt_n && g_mt[i].name != name) ++i;
  if (i == g_mt_n) {
    if (g_mt_n == 96) return;
    g_mt[g_mt_n++].name = name;
  }
  g_mt[i].ms += ms;
  g_mt[i].n++;
  if (ms > g_mt[i].max) g_mt[i].max = ms;
}
void mt_report() {
  ModTime v[96];
  int n = 0;
  {
    std::lock_guard lock(g_mt_m);
    n = g_mt_n;
    std::copy(g_mt, g_mt + n, v);
    for (int i = 0; i < n; ++i) g_mt[i].ms = g_mt[i].max = 0, g_mt[i].n = 0;
  }
  if (!n) return;
  std::sort(v, v + n, [](const ModTime& x, const ModTime& y) { return x.ms > y.ms; });
  // Top 24 by total, 6 per line (the log line buffer is 1 KB).
  for (int first = 0; first < n && first < 24; first += 6) {
    char line[900];
    int len = 0;
    for (int i = first; i < n && i < first + 6 && len < 760; ++i)
      len += std::snprintf(line + len, sizeof line - len, "%s %s %.3f avg %.2f max (%llu)", i > first ? ";" : "", v[i].name,
                           v[i].n ? v[i].ms / v[i].n : 0.0, v[i].max, (unsigned long long)v[i].n);
    RB_LOG("[perf] save/load modules, ms (top by total%s):%s", first ? ", cont." : "", line);
  }
}
}  // namespace
void mod_time(const char* name, double ms) { mt_add(name, ms); }
#define TM(name, expr)                    \
  do {                                    \
    const double tm_t0_ = perf::now_ms(); \
    expr;                                 \
    mt_add(name, perf::now_ms() - tm_t0_); \
  } while (0)

// Saves every module's state for a new frame (ring::begin_save: the frame becomes ring::latest()). False if
// there's nothing to save (no fighters, menus): page_cow is closed then. `first` = the first frame of a pass
// (modules whose bookkeeping spans a pass save only then).
namespace {
// battle_heap::save on a thread of its own, next to page_cow::save on the caller's (ini [debug] parallel_save,
// default 1). They copy different memory: the battle heap and the exe's .data hot pages, and the other game heaps.
std::atomic<int> g_bw_state{0};  // 0 idle, 1 running, 2 done
HANDLE g_bw_go = nullptr;
bool g_bw_failed = false;  // no worker thread: save on the caller
bool g_bw_first = false, g_bw_ok = false;
double g_bw_ms = 0;
// The worker's job: 0 battle_heap::save, 1 coll_world::net_loaded_objects (next to battle_heap::load_frame).
int g_bw_job = 0;
DWORD WINAPI bheap_worker(void*) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  for (;;) {
    WaitForSingleObject(g_bw_go, INFINITE);
    const double t = perf::now_ms();
    if (g_bw_job == 1) {
      coll_world::net_loaded_objects();
      g_bw_ok = true;
    } else {
      g_bw_ok = battle_heap::save(true, g_bw_first);
    }
    g_bw_ms = perf::now_ms() - t;
    g_bw_state.store(2, std::memory_order_release);
  }
}
bool bheap_worker_start(bool first, int job = 0) {
  if (g_bw_failed) return false;
  if (!g_bw_go) {
    g_bw_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = g_bw_go ? CreateThread(nullptr, 0, bheap_worker, nullptr, 0, nullptr) : nullptr;
    if (!t) {
      g_bw_failed = true;
      RB_LOG("[sync] no save worker thread: battle heap and page_cow save one after the other");
      return false;
    }
    CloseHandle(t);
    RB_LOG("[sync] save worker started: battle heap and page_cow saves run in parallel (ini parallel_save=0: off)");
  }
  g_bw_first = first;
  g_bw_job = job;
  g_bw_state.store(1, std::memory_order_release);
  SetEvent(g_bw_go);
  return true;
}
bool bheap_worker_join(double& ms) {
  while (g_bw_state.load(std::memory_order_acquire) != 2) YieldProcessor();
  g_bw_state.store(0, std::memory_order_relaxed);
  ms = g_bw_ms;
  return g_bw_ok;
}
// Online / loopback (net_save, the rollback's load_all): coll_world's save and load go next to the battle heap's
// (ini [debug] parallel_coll, default 1). g_coll_saved / g_coll_loaded: done there (else the caller does it).
bool g_coll_with_save = false, g_coll_saved = false, g_coll_with_load = false, g_coll_loaded = false;
bool parallel_coll() {
  static const bool on = config::get_int(L"debug", L"parallel_coll", 1) != 0;
  return on;
}
// The other heaps' mutexes: battle_heap's load never puts their .data words back (a copy taken while one was held,
// by a game thread or by page_cow's save next to it, would come back locked and hang the game). Per save.
uintptr_t g_heap_locks[16];
size_t g_heap_lock_n = 0;
void keep_heap_locks() {
  g_heap_lock_n = page_cow::heap_locks(g_heap_locks, std::size(g_heap_locks));
  battle_heap::keep_exe(g_heap_locks, g_heap_lock_n, page_cow::kMutexSize);
}
size_t words_in_heap_locks(const std::map<uint32_t, uint64_t>& m) {
  size_t n = 0;
  for (const auto& [rva, c] : m) {
    const uintptr_t a = mem::rva(rva);
    for (size_t i = 0; i < g_heap_lock_n; ++i)
      if (a + 8 > g_heap_locks[i] && a < g_heap_locks[i] + page_cow::kMutexSize) {
        ++n;
        break;
      }
  }
  return n;
}
// Whether the two saves may run at the same time: page_cow locks its heaps' mutexes while battle_heap copies its
// region (restored whole) and the exe's .data (where keep_exe covers them), so none may sit in the region. aux_heap's held frees (heaps +0x190 / +0x630, the CRT heap) go back before the battle
// heap's save then; with its +0x1470 redirect into the battle heap on, the old order stays.
bool parallel_save_ok() {
  static const bool on = config::get_int(L"debug", L"parallel_save", 1) != 0;
  if (!on || aux_heap::redirect_on()) return false;
  static uintptr_t s_img_end = 0;
  if (!s_img_end) {
    const uintptr_t b = mem::image_base();
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(b + reinterpret_cast<const IMAGE_DOS_HEADER*>(b)->e_lfanew);
    s_img_end = b + nt->OptionalHeader.SizeOfImage;
  }
  uintptr_t base = 0, end = 0, wrapper = 0;
  bool clash = false;
  if (battle_heap::region(base, end, wrapper))
    for (size_t i = 0; i < g_heap_lock_n; ++i)
      clash = clash || (g_heap_locks[i] + page_cow::kMutexSize > base && g_heap_locks[i] < end);
  static bool s_logged = false;
  if (!s_logged) {
    s_logged = true;
    int in_img = 0;
    for (size_t i = 0; i < g_heap_lock_n; ++i) in_img += g_heap_locks[i] >= mem::image_base() && g_heap_locks[i] < s_img_end;
    RB_LOG("[sync] page_cow heap locks: %zu, %d of them in the exe image (kept out of battle heap loads)%s", g_heap_lock_n,
           in_img, clash ? "; one is IN the battle heap: saves run one after the other" : "");
  }
  return !clash;
}
}  // namespace

bool save_all(bool first) {
  const double t_save = perf::now_ms();
  double t_bheap = 0, t_cow = 0, t_pair = 0;
  TM("S cam_slots::release_holds", cam_slots::release_holds());
  TM("S async_req::pre_save", async_req::pre_save());
  TM("S frame_step::note_jobs", frame_step::note_jobs(0));
  ring::begin_save();  // the frame whose state the modules save now (depth 1: the load below takes it back)
  // Deferred releases first: what they destroy belongs in the snapshot.
  TM("S res_refs::save", res_refs::save(true));
  keep_heap_locks();
  if (battle_input::fighter(0) && parallel_save_ok()) {
    // These read, or write outside the battle heap and the exe (aux_heap's held frees, cam_slots' pins), so they go
    // first: the battle heap copy is the same either way, and none of them can run while it copies (world_queue
    // locks the world; the frees lock their heaps). page_cow still saves after them (+0x190 is one of its heaps).
    TM("S aux_heap::save", aux_heap::save(true));
    TM("S world_queue::save", world_queue::save());
    TM("S cam_slots::save", cam_slots::save());
    TM("S kept_objs::save", kept_objs::save());
    TM("S crt_objs::save", crt_objs::save());
    TM("S crt_lists::save", crt_lists::save());
    const double t0 = perf::now_ms();
    const bool threaded = bheap_worker_start(first);
    bool saved = false;
    if (!threaded) {
      saved = battle_heap::save(true, first);
      t_bheap = perf::now_ms() - t0;
    }
    double t = perf::now_ms();
    page_cow::save();
    t_cow = perf::now_ms() - t;
    // Online / loopback: coll_world's save (its own heap, +0x1470, and our copies) while the battle heap's goes on.
    if (threaded && g_coll_with_save) {
      TM("S coll_world::net_saved", coll_world::net_saved());
      g_coll_saved = true;
    }
    if (threaded) saved = bheap_worker_join(t_bheap);
    t_pair = perf::now_ms() - t0;
    mt_add("S battle_heap::save", t_bheap);
    mt_add("S page_cow::save", t_cow);
    mt_add("S battle_heap || page_cow (wall)", t_pair);
    if (!saved) {
      page_cow::close();
      return false;
    }
    // async_req's pump writes into the battle heap (its queue storage and pool): after that heap's save, as before.
    TM("S async_req::save", async_req::save(true));
  } else {
    double t = perf::now_ms();
    const bool saved = battle_input::fighter(0) && battle_heap::save(true, first);
    t_bheap = perf::now_ms() - t;
    mt_add("S battle_heap::save", t_bheap);
    if (!saved) {
      page_cow::close();  // no read-only heaps outside test cycles (menus, loading, match end)
      return false;
    }
    TM("S aux_heap::save", aux_heap::save(true));
    TM("S async_req::save", async_req::save(true));
    TM("S world_queue::save", world_queue::save());
    TM("S cam_slots::save", cam_slots::save());
    TM("S kept_objs::save", kept_objs::save());
    TM("S crt_objs::save", crt_objs::save());
    TM("S crt_lists::save", crt_lists::save());
    t = perf::now_ms();
    TM("S page_cow::save", page_cow::save());
    t_cow = perf::now_ms() - t;
    t_pair = t_bheap + t_cow;
  }
  if (first) app_queue::save();  // its A/B bookkeeping spans the whole pass
  TM("S axis_map::save", axis_map::save());
  TM("S fx_seek::on_save", fx_seek::on_save());
  TM("S flow_objs::save", flow_objs::save());
  TM("S area_task::on_save", area_task::on_save());
  TM("S rng_watch::save", rng_watch::save());
  TM("S sound_once::on_save", sound_once::on_save());
  {
    char m[48];
    sprintf_s(m, "saved frame %llu", (unsigned long long)ring::latest());
    TM("S orphans::on_save", orphans::on_save());
    TM("S data_watch::mark", data_watch::mark(m));
  }
  const double all = perf::now_ms() - t_save;
  perf::add(perf::kSave, all);
  perf::add(perf::kSaveBheap, t_bheap);
  perf::add(perf::kSaveCow, t_cow);
  perf::add(perf::kSaveOther, all - t_pair);
  return true;
}

// Loads frame `target` into every module (ring::begin_load). False if it can't be loaded (then nothing was
// changed, except page_cow being closed when the battle heap refused).
bool load_all(uint64_t target, bool can) {
  const double t_load = perf::now_ms();
  TM("L frame_step::note_jobs", frame_step::note_jobs(1));
  if (can) TM("L ring::begin_load", ring::begin_load(target));
  TM("L async_req::pre_load", async_req::pre_load());
  TM("L world_queue::pre_load", world_queue::pre_load());
  TM("L cam_slots::pre_load", cam_slots::pre_load());
  double t = perf::now_ms();
  // The collision bodies and objects (their own heap, +0x1470) on the save worker meanwhile; joined before anything
  // that could free them (res_refs, aux_heap). can_load was checked, so the battle heap's load goes ahead (it refuses
  // after that only if the heap moved, between matches).
  g_coll_loaded = false;
  const bool coll_par = can && g_coll_with_load && parallel_save_ok() && bheap_worker_start(false, 1);
  const bool loaded = can && battle_heap::load_frame(target, true);
  const double t_bheap = perf::now_ms() - t;
  mt_add("L battle_heap::load_frame", t_bheap);
  if (coll_par) {
    double w = 0;
    bheap_worker_join(w);
    mt_add("L coll: bodies + collision objects (worker)", w);
    mt_add("L battle_heap || coll objects (wall)", perf::now_ms() - t);
    g_coll_loaded = true;
  }
  if (!loaded) {
    TM("L page_cow::close", page_cow::close());
    return false;
  }
  TM("L aux_heap::load", aux_heap::load(true));
  TM("L res_refs::load", res_refs::load(true));
  TM("L async_req::load", async_req::load(true));
  TM("L world_queue::load", world_queue::load());
  TM("L cam_slots::load", cam_slots::load());
  TM("L kept_objs::load", kept_objs::load());
  TM("L crt_objs::load", crt_objs::load());
  TM("L crt_lists::load", crt_lists::load());
  // ini [debug] cow_keep_armed=1: stays read-only between cycles and the next save re-protects only the
  // pages written since (save 24 ms -> 0.35 ms, F4 near half speed). Off by default: a freeze under F4
  // followed it (2026-12-15 21:23, not confirmed as the cause; background threads hit read-only pages
  // all the time instead of half of it).
  static const bool keep = config::get_int(L"debug", L"cow_keep_armed", 0) != 0;
  t = perf::now_ms();
  TM("L page_cow::load_frame", page_cow::load_frame(target, keep));
  const double t_cow = perf::now_ms() - t;
  TM("L app_queue::load", app_queue::load());
  TM("L axis_map::load", axis_map::load());
  TM("L fx_seek::on_load", fx_seek::on_load());
  TM("L flow_objs::load", flow_objs::load());
  TM("L area_task::on_load", area_task::on_load());
  TM("L rng_watch::load", rng_watch::load());
  TM("L sound_once::on_load", sound_once::on_load());
  TM("L watch_stream::on_load", watch_stream::on_load());
  TM("L listen_list::fix", listen_list::fix("load"));
  {
    char m[48];
    sprintf_s(m, "loaded frame %llu", (unsigned long long)ring::loading());
    TM("L orphans::on_load", orphans::on_load());
    TM("L data_watch::mark", data_watch::mark(m));
  }
  const double all = perf::now_ms() - t_load;
  perf::add(perf::kLoad, all);
  perf::add(perf::kLoadBheap, t_bheap);
  perf::add(perf::kLoadCow, t_cow);
  perf::add(perf::kLoadOther, all - t_bheap - t_cow);
  return true;
}

// ---- Loopback rollback (docs/notes/08-rollback-window.md, "Loopback rollback") ----
// Every frame is saved into the ring. The remote player (ini [debug] net_remote, default 1 = P2) plays on a
// prediction: the newest input that has "arrived". What its pad really sent in frame f arrives `net_delay`
// frames later (default 4); if it differs from the input frame f used, the next frame loads f and re-runs
// f .. latest with the corrected inputs (the game's own frame for f, frame_step::rerun_frame for the rest,
// each saved again), then runs the live frame. The local player's inputs are replayed as recorded. Phases
// stay '-' (no A/B steering): differences between passes in effect timing are cosmetic.
// Rollback only runs during a round: from its intro to its KO. Battle-flow state = the variant at holder +0x378 /
// index +0x380 (holder +0x5e5e0c0; docs/notes/05-state.md).
//   round states: 6 = round intro, 1 = fight (seen in the runs of 2026-12-17: the round clock at holder +0x222
//   ticks only in 1; every round starts 6 -> 1; KO is 1 -> 2). Fixed, not learned: a one-off clock change in the
//   post-match state 3 once fooled a learner. ini [debug] net_fight_state / net_intro_state override them.
// Rollback from an intro or fight state on; when the state leaves them (KO, round end, match end):
//   Settle: new frames take the arrived input only (delay mode) and are never compared; saves and rollbacks go
//           on until every frame from before the change has its input arrived and checked.
//   Delay:  no saves, no loads, modules closed; the remote plays with the arrived input (net_delay frames late).
// Back to Rollback when the fight state returns (next round). Cutscene / save side effects of re-runs (crashes of
// 2026-12-17) are then out of the picture at round ends.
namespace {
enum class NetMode { Rollback, Settle, Delay };
NetMode g_net_mode = NetMode::Rollback;
uint64_t g_settle_frame = 0;  // first ring frame of the settle (frames from it on aren't compared)
int g_fight_state = 1;        // flow variant index of the fight
int g_intro_state = 6;        // ... and of the round intro
int g_flow_last = -2;         // previous frame's state
uint64_t g_flow_logged = 0;
uint64_t g_net_clock = 0;     // live frames run (all modes): arrival timing
constexpr uintptr_t kRvaFlowHolder = 0x5e5e0c0;
const char* mode_name(NetMode m) { return m == NetMode::Rollback ? "rollback" : m == NetMode::Settle ? "settle" : "delay"; }
// The battle-flow variant index (-1 if unreadable), and its state object's vtable RVA.
int flow_state(uint32_t* vt_rva = nullptr) {
  __try {
    const uintptr_t h = mem::rva(kRvaFlowHolder);
    const int idx = *reinterpret_cast<const volatile uint8_t*>(h + 0x380);
    if (vt_rva) {
      const uintptr_t obj = *reinterpret_cast<const volatile uintptr_t*>(h + 0x378);
      const uintptr_t vt = obj ? *reinterpret_cast<const volatile uintptr_t*>(obj) : 0;
      *vt_rva = vt > mem::image_base() ? static_cast<uint32_t>(vt - mem::image_base()) : 0;
    }
    return idx;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -1;
  }
}
// The round states (intro, fight) from ini, defaults 6 / 1. Read at each start of the loopback or the sync test.
void read_round_states() {
  g_fight_state = config::get_int(L"debug", L"net_fight_state", 1);
  g_intro_state = config::get_int(L"debug", L"net_intro_state", 6);
}
bool is_round(int st) { return st >= 0 && (st == g_fight_state || st == g_intro_state); }
struct NetFrame {
  uint64_t frame = UINT64_MAX;  // ring frame this slot describes
  frame_step::Timing pre;       // timing before it ran
  uint16_t local = 0, used = 0, actual = 0;
  bool local_valid = false, used_valid = false, known = false;  // known: its actual remote input arrived
  int steps = 0;
  // Online: the session frame (pad_sync index) consumed in it (UINT32_MAX: none, held), and the one whose inputs
  // were in the devices when it ran (the newest consumed so far).
  uint32_t dev_idx = UINT32_MAX, dev_in = UINT32_MAX;
  bool held = false;  // online: pause bit 0x100 in effect (pad_sync waited): 0 steps, also when re-run
};
NetFrame g_nf[ring::kSlots];
struct InFlight {
  uint64_t frame;  // ring frame (UINT64_MAX in delay mode: nothing to correct)
  uint64_t clock;  // g_net_clock when sent
  uint16_t value;
};
std::deque<InFlight> g_net_flight;  // remote device inputs not yet arrived
uint16_t g_net_pred = 0;      // newest arrived remote input
uint64_t g_net_live = 0;      // frame number of the latest live frame
int g_net_delay = 4, g_net_remote_p = 1;
uint64_t g_net_target = UINT64_MAX;  // rollback to this frame at the next before()
uint64_t g_net_resim_end = 0;        // the frame the rollback started from (latest live frame)
bool g_net_in_resim = false;         // the game's own frame is re-running g_net_target
struct NetStats {
  uint64_t frames = 0, steps = 0, idle = 0, skipped = 0, arrived = 0, mispredicted = 0, rollbacks = 0, resim_frames = 0,
           too_old = 0, refused = 0, max_depth = 0, step_mismatch = 0, settle_frames = 0, delay_frames = 0, settles = 0,
           shared = 0, longest_wait = 0, final_skips = 0;
  double ms = 0, max_ms = 0;
  ULONGLONG last = 0;
  // Per rollback depth (0 = no rollback, kDepthRows-1 = that or deeper). Work: the rollback frame's parts, from the
  // load to the live frame's end. Late: the next frame's release by the frame limiter (what sets the frame time graph),
  // compared with its 16.68 ms slot: the frame of this depth ran into the next one's time.
  static constexpr int kDepthRows = 8;
  struct Depth {
    uint64_t n = 0, releases = 0, late = 0, long_frames = 0;
    double work_ms = 0, work_max = 0, load = 0, wait = 0, target = 0, rr_game = 0, rr_save = 0, live = 0, late_ms = 0,
           late_max = 0;
  } depth[kDepthRows];
} g_ns;
// A release more than kLateMs past its slot counts as late; one more than kLongMs (a load or a pause) is counted
// apart, outside the averages.
constexpr double kLateMs = 0.5, kLongMs = 100.0;
int g_frame_depth = 0;  // this frame's rollback depth (0: none)
int g_prev_depth = 0;   // the previous frame's (the limiter's release in this frame is late if that one ran long)
// This rollback frame's parts (ms), summed into its depth's row at the live frame's end.
struct Phases {
  double load = 0, wait = 0, target = 0, rr_game = 0, rr_save = 0, live = 0;
} g_ph;
double g_release_t = 0;  // when the limiter let this frame's sim go on
int depth_row(int d) { return d < NetStats::kDepthRows ? d : NetStats::kDepthRows - 1; }
void depth_note_work(double ms) {
  NetStats::Depth& r = g_ns.depth[depth_row(g_frame_depth)];
  ++r.n;
  r.work_ms += ms;
  if (ms > r.work_max) r.work_max = ms;
  r.load += g_ph.load;
  r.wait += g_ph.wait;
  r.target += g_ph.target;
  r.rr_game += g_ph.rr_game;
  r.rr_save += g_ph.rr_save;
  r.live += g_ph.live;
}
void depth_frame_start() {
  g_prev_depth = g_frame_depth;
  g_frame_depth = 0;
  g_ph = Phases{};
  g_release_t = 0;
}
void depth_log() {
  char buf[2048];
  int len = 0;
  for (int d = 0; d < NetStats::kDepthRows; ++d) {
    const NetStats::Depth& r = g_ns.depth[d];
    if (!r.releases && !r.n && !r.long_frames) continue;
    const double n = r.n ? static_cast<double>(r.n) : 1.0;
    int w = d ? sprintf_s(buf + len, sizeof(buf) - len,
                          " | depth %d%s: %llu rollbacks, work %.2f avg %.2f max (load %.2f, limiter wait %.2f, target "
                          "%.2f, re-run game %.2f, re-run save %.2f, live %.2f); next frame late %llu of %llu",
                          d, d == NetStats::kDepthRows - 1 ? "+" : "", (unsigned long long)r.n, r.work_ms / n,
                          r.work_max, r.load / n, r.wait / n, r.target / n, r.rr_game / n, r.rr_save / n, r.live / n,
                          (unsigned long long)r.late, (unsigned long long)r.releases)
              : sprintf_s(buf + len, sizeof(buf) - len, " | no rollback: next frame late %llu of %llu",
                          (unsigned long long)r.late, (unsigned long long)r.releases);
    if (w <= 0) break;
    len += w;
    if (r.late) {
      w = sprintf_s(buf + len, sizeof(buf) - len, " (by %.2f avg, %.2f max)", r.late_ms / static_cast<double>(r.late),
                    r.late_max);
      if (w <= 0) break;
      len += w;
    }
    if (r.long_frames) {
      w = sprintf_s(buf + len, sizeof(buf) - len, " (+%llu over %.0f ms, left out)", (unsigned long long)r.long_frames,
                    kLongMs);
      if (w <= 0) break;
      len += w;
    }
  }
  if (len) RB_LOG("[net] frames by rollback depth (ms; late = released by the frame limiter past its slot)%s", buf);
}
double g_net_t0 = 0;
uint32_t g_last_dev_in = UINT32_MAX;  // online: newest consumed session frame
uint32_t g_online_epoch = 0;          // net_online::epoch() of the frames in g_nf
std::atomic<bool> g_rb_frame{false};  // this frame loaded an older one (frame_rolled_back)
// Time the re-run frames after the step job take, per frame (re-runs and the live frame), running average: what
// the frame limiter is asked to leave free (pending_rerun_ms).
double g_rerun_per_frame_ms = 3.0;
std::atomic<double> g_pending_rerun_ms{0};

NetFrame& nf(uint64_t f) { return g_nf[ring::slot_of(f)]; }

// Online: frame f was spent waiting for the other player: pad_sync held it, it consumed no session frame and ran 0
// steps. The next frame then shares its save (a load goes back to before the wait, and the re-run goes straight to the
// step). With a save of its own per waited frame, a wait of more than ~6 frames pushed the predicted frames out of the
// ring before their inputs came (run 22: 36 frames waited, 5 wrong predictions left as they were, desync).
bool waited(uint64_t f) {
  const NetFrame& n = nf(f);
  return g_online && n.frame == f && n.held && n.steps == 0 && n.dev_idx == UINT32_MAX && n.dev_in != UINT32_MAX;
}
uint64_t g_wait_run = 0;  // waited frames sharing the latest save
int g_wait_logged = 0;

// The remote input frame f runs with: its actual one once arrived, else the prediction.
uint16_t net_input_for(uint64_t f) {
  const NetFrame& n = nf(f);
  // A settle frame ran on the input that had arrived then (delay mode): the same again.
  if (n.frame == f && g_net_mode != NetMode::Rollback && f >= g_settle_frame) return n.used;
  return n.frame == f && n.known ? n.actual : g_net_pred;
}

void net_log_stats(const char* why) {
  const double avg = g_ns.rollbacks ? g_ns.ms / static_cast<double>(g_ns.rollbacks) : 0;
  RB_LOG("[net] %s: %llu frames (%llu steps, %llu idle, %llu not saved), %llu inputs arrived, %llu mispredicted -> "
         "%llu rollbacks, %llu frames re-run (deepest %llu), %llu too old to fix, %llu refused loads, %llu re-run step "
         "count differences; rollback %.2f ms avg, %.2f max (delay %d frames, remote P%d); %llu round ends, %llu settle "
         "frames, %llu delay-mode frames; now %s",
         why, (unsigned long long)g_ns.frames, (unsigned long long)g_ns.steps, (unsigned long long)g_ns.idle,
         (unsigned long long)g_ns.skipped, (unsigned long long)g_ns.arrived, (unsigned long long)g_ns.mispredicted,
         (unsigned long long)g_ns.rollbacks, (unsigned long long)g_ns.resim_frames, (unsigned long long)g_ns.max_depth,
         (unsigned long long)g_ns.too_old, (unsigned long long)g_ns.refused, (unsigned long long)g_ns.step_mismatch, avg,
         g_ns.max_ms, g_net_delay, g_net_remote_p + 1, (unsigned long long)g_ns.settles,
         (unsigned long long)g_ns.settle_frames, (unsigned long long)g_ns.delay_frames, mode_name(g_net_mode));
}

// Mode switch: the ring history goes, the inputs in flight stay (they keep the remote's delay chain), but none of
// them can correct a frame any more.
void net_forget_frames() {
  g_net_rerun = false;
  for (NetFrame& n : g_nf) n = NetFrame{};
  for (InFlight& a : g_net_flight) a.frame = UINT64_MAX;
  g_net_target = UINT64_MAX;
  g_net_in_resim = false;
}

void net_reset_history() {
  g_net_rerun = false;
  for (NetFrame& n : g_nf) n = NetFrame{};
  g_net_flight.clear();
  g_net_target = UINT64_MAX;
  g_net_in_resim = false;
}

bool g_warm = true;  // ini [debug] net_warm (warm_save)
// Online re-run frames that ran only final inputs (net_online::final_upto) aren't saved: no rollback can go back to
// them (ring::skip_save). Ini [debug] net_skip_final (default 1).
bool g_skip_final = true;
// Online: the rollback's target frame (the game's own frame, before the re-runs) leaves out the functions in ini
// [debug] target_skip_fns (rerun_skip.cpp), timed ("R target frame" lines). Ini [debug] net_skip_target: 0 never, 1
// every other rollback (to compare both), 2 always (default). Both re-run skips there: ~5.1 -> ~3.2 ms per rollback.
// Only with [debug] experimental_optimizations=1 (default 0; a [debug] key, so only with [general] debug=1; user
// 2026-12-23): it stretched vertices once on screen (07-perf.md) and is suspected in a desync during a stage hazard.
int g_skip_target = 2;
bool g_target_skips = false;
double g_target_t0 = 0;
std::atomic<uint64_t> g_warm_saves{0};

void net_start(bool online) {
  g_online = online;
  g_last_dev_in = UINT32_MAX;
  g_net_delay = config::get_int(L"debug", L"net_delay", 4);
  if (g_net_delay < 1) g_net_delay = 1;
  if (g_net_delay > static_cast<int>(ring::kSlots) - 2) g_net_delay = static_cast<int>(ring::kSlots) - 2;
  g_net_remote_p = config::get_int(L"debug", L"net_remote", 1) ? 1 : 0;
  g_ns = NetStats{};
  g_ns.last = GetTickCount64();
  g_frame_depth = 0;
  g_prev_depth = 0;
  g_net_pred = 0;
  g_net_live = 0;
  g_net_clock = 0;
  g_wait_run = 0;
  g_wait_logged = 0;
  g_net_mode = NetMode::Delay;  // until a round state shows (the first frame decides)
  g_warm = config::get_int(L"debug", L"net_warm", 1) != 0;
  g_skip_final = config::get_int(L"debug", L"net_skip_final", 1) != 0;
  {
    static const bool experimental = config::get_int(L"debug", L"experimental_optimizations", 0) != 0;
    g_skip_target = experimental ? config::get_int(L"debug", L"net_skip_target", 2) : 0;
    if (online)
      RB_LOG("[net] experimental optimizations %s (rollback target frame skips)", experimental ? "ON" : "off");
  }
  g_warm_saves = 0;
  net_reset_history();
  {
    uint32_t vt = 0;
    const int now = flow_state(&vt);
    read_round_states();
    g_flow_last = now;
    RB_LOG("[net] battle-flow state now %d (state object vtable +0x%x); rollback in states %d (intro) and %d (fight)",
           now, vt, g_intro_state, g_fight_state);
  }
  {
    std::lock_guard lock(g_ev_mutex);
    g_born.clear();
  }
  alloc_track::set_listener(&on_alloc_event);
  diag::set_addr_note(&crash_note);
  ring::set_depth(ring::kSlots - 1);
  async_req::begin_cycle();
  app_queue::set_net(true);
  g_net_running = true;
  if (online) {
    net_online::begin();
    RB_LOG("[net] ONLINE rollback ON: the remote player's missing inputs are predicted, mispredictions roll back "
           "(rollback in the round states, the game's lockstep elsewhere)");
    return;
  }
  RB_LOG("[net] loopback rollback ON: P%d's input is predicted and its real input arrives %d frames late; "
         "mispredictions roll back (Ctrl+F4 again to stop)",
         g_net_remote_p + 1, g_net_delay);
}

// Every module's window state is committed and dropped (entering delay mode, or stopping). `between_rounds` (online,
// settled after a round, warm saves on): page_cow stays armed and flow_objs keeps its object list, so the next round's
// first save is incremental (2026-12-23: 330 ms at round 1's intro, 110 ms at round 2's, from re-arming).
void net_close_modules(bool between_rounds = false);
void net_close_modules(bool between_rounds) {
  coll_world::net_close();
  res_refs::close();
  async_req::close();
  world_queue::close();
  cam_slots::close();
  kept_objs::close();
  crt_objs::close();
  crt_lists::close();
  listen_list::fix("close");
  data_watch::mark("net test stops");
  orphans::on_close();
  area_task::on_stop();
  app_queue::close();
  axis_map::close();
  fx_seek::close();
  if (between_rounds) {
    flow_objs::pause();
  } else {
    flow_objs::close();
    page_cow::close();
  }
  aux_heap::close();
}

// Delay mode online (character intro, between rounds, results): the battle heap and page_cow keep saving each frame
// (copies only: nothing the game sees), so their copies stay current and the round's first save is a small one.
// No loads target these frames: net_forget_frames clears the history when rollback starts.
void warm_save() {
  if (!battle_input::fighter(0)) {
    page_cow::close();
    return;
  }
  const double t0 = perf::now_ms();
  ring::begin_save();
  keep_heap_locks();
  if (!battle_heap::save(true, false)) {
    page_cow::close();
    return;
  }
  const double t1 = perf::now_ms();
  page_cow::save();
  const double t2 = perf::now_ms();
  mt_add("W battle_heap::save (warm)", t1 - t0);
  mt_add("W page_cow::save (warm)", t2 - t1);
  const uint64_t n = g_warm_saves++;
  if (n == 0) RB_LOG("[net] warm saves between rounds: on (first one %.1f ms)", t2 - t0);
  // The two block-map walks the round intro's first save did (26 ms each, 2026-12-23), one per frame, after the
  // first two warm saves (the full page_cow copy and the loading's dirty pages).
  if (n == 2) TM("W flow_objs::prepare", flow_objs::prepare());
  if (n == 3) TM("W coll_world::net_prepare", coll_world::net_prepare());
}

// The sync test pauses outside rounds: modules as at stop (no saves, no holds) until the next cycle's save.
void test_pause_modules() {
  net_close_modules();
  async_req::set_phase('-');
  cam_slots::set_phase('-');
  coll_world::set_phase('-');
  link_guard::set_phase('-');
  setup_watch::set_phase('-');
}

void net_stop() {
  battle_input::sync_end();
  g_in_step = false;
  g_net_running = false;
  alloc_track::set_listener(nullptr);
  cam_slots::log_stats();
  app_queue::log_stats();
  net_close_modules();
  app_queue::set_net(false);
  ring::set_depth(1);
  if (g_online) {
    net_online::end();
    RB_LOG("[net] ONLINE rollback STOPPED: %llu frames, %llu mispredicted -> %llu rollbacks, %llu frames re-run "
           "(deepest %llu), %llu too old to fix, %llu refused loads, %llu re-run step count differences",
           (unsigned long long)g_ns.frames, (unsigned long long)g_ns.mispredicted, (unsigned long long)g_ns.rollbacks,
           (unsigned long long)g_ns.resim_frames, (unsigned long long)g_ns.max_depth, (unsigned long long)g_ns.too_old,
           (unsigned long long)g_ns.refused, (unsigned long long)g_ns.step_mismatch);
    g_online = false;
  } else {
    net_log_stats("STOPPED");
  }
  perf::report("net test stopped");
}

// Saves the frame about to run (it becomes ring::latest()) and records its timing.
bool net_save(bool live) {
  g_coll_with_save = parallel_coll();
  g_coll_saved = false;
  const bool ok = save_all(live);
  g_coll_with_save = false;
  if (!ok) return false;
  if (!g_coll_saved) TM("S coll_world::net_saved", coll_world::net_saved());
  {
    std::lock_guard lock(g_ev_mutex);
    g_born.clear();
  }
  NetFrame& n = nf(ring::latest());
  n.frame = ring::latest();
  frame_step::get_timing(n.pre);
  n.steps = 0;
  n.local_valid = n.used_valid = false;
  if (live) n.known = false;  // a new frame (re-run frames keep what arrived for them)
  return true;
}

// After frame f's step(s): what it used.
void net_record(uint64_t f, int steps) {
  NetFrame& n = nf(f);
  if (g_online) {  // the inputs are net_online's
    n.steps = steps;
    world_queue::mark();
    return;
  }
  const battle_input::NetInputs in = battle_input::net_captured();
  n.steps = steps;
  n.local = in.local;
  n.local_valid = in.local_valid;
  n.used = in.remote_used;
  // Frames from the settle on ran on the arrived input (delay mode): nothing to correct.
  n.used_valid = in.remote_valid && !(g_net_mode != NetMode::Rollback && f >= g_settle_frame);
  world_queue::mark();
}

// End of a live frame f: its remote input leaves, older ones arrive; a misprediction schedules a rollback.
// f = UINT64_MAX: a delay-mode frame (not in the ring).
void net_live_end(uint64_t f, int steps) {
  ++g_ns.frames;
  ++g_net_clock;
  if (g_net_mode == NetMode::Settle) ++g_ns.settle_frames;
  if (g_net_mode == NetMode::Delay) ++g_ns.delay_frames;
  g_ns.steps += steps > 0 ? steps : 0;
  if (steps < 1) ++g_ns.idle;
  const battle_input::NetInputs in = battle_input::net_captured();
  if (in.remote_valid) g_net_flight.push_back({f, g_net_clock, in.remote_device});
  while (!g_net_flight.empty() && g_net_flight.front().clock + static_cast<uint64_t>(g_net_delay) <= g_net_clock) {
    const InFlight a = g_net_flight.front();
    const uint64_t fa = a.frame;
    const uint16_t v = a.value;
    g_net_flight.pop_front();
    ++g_ns.arrived;
    g_net_pred = v;
    if (fa == UINT64_MAX) continue;
    NetFrame& n = nf(fa);
    if (n.frame != fa) {  // left the window (or history reset): nothing to correct against
      continue;
    }
    n.actual = v;
    n.known = true;
    if (n.used_valid && n.used != v) {
      ++g_ns.mispredicted;
      if (fa < ring::oldest()) {
        ++g_ns.too_old;
        continue;
      }
      if (g_net_target == UINT64_MAX || fa < g_net_target) g_net_target = fa;
    }
  }
  const ULONGLONG now = GetTickCount64();
  if (now - g_ns.last >= 10'000) {
    g_ns.last = now;
    net_log_stats("so far");
    frame_step::log_limiter_stats();
    mt_report();
    sampler::report();
  }
}

// Settle -> Delay once every frame before the settle has its input arrived and no rollback is pending.
bool settle_done() {
  if (g_net_target != UINT64_MAX) return false;
  if (g_online) {
    const uint32_t pred = net_online::newest_predicted(), conf = net_online::confirmed_upto();
    return pred == UINT32_MAX || (conf != UINT32_MAX && conf >= pred);
  }
  for (const InFlight& a : g_net_flight)
    if (a.frame != UINT64_MAX && a.frame < g_settle_frame) return false;
  return true;
}

bool net_before() {
  depth_frame_start();
  g_rb_frame = false;
  g_pending_rerun_ms = 0;
  if (g_online && net_online::epoch() != g_online_epoch) {
    // Session frames restarted at 0 (new round): the history's numbers mean other frames.
    g_online_epoch = net_online::epoch();
    net_forget_frames();
    g_last_dev_in = UINT32_MAX;
  }
  {
    uint32_t vt = 0;
    const int st = flow_state(&vt);
    if (st != g_flow_last) {
      if (g_flow_logged++ < 200)
        RB_LOG("[net] battle-flow state %d -> %d (state object vtable +0x%x) at frame %llu, mode %s", g_flow_last, st, vt,
               (unsigned long long)ring::latest(), mode_name(g_net_mode));
      g_flow_last = st;
    }
    const bool round = is_round(st);
    if (g_net_mode == NetMode::Rollback && !round) {
      g_net_mode = NetMode::Settle;
      g_settle_frame = ring::latest() + 1;  // the frame about to be saved
      ++g_ns.settles;
      RB_LOG("[net] round over (flow state %d): settling from frame %llu, delay mode for new frames", st,
             (unsigned long long)g_settle_frame);
    } else if (g_net_mode != NetMode::Rollback && round) {
      RB_LOG("[net] round state %d (%s): rollback on (was %s)", st, st == g_fight_state ? "fight" : "intro",
             mode_name(g_net_mode));
      if (g_net_mode == NetMode::Delay) net_forget_frames();
      g_net_mode = NetMode::Rollback;
    } else if (g_net_mode == NetMode::Settle && settle_done()) {
      RB_LOG("[net] settled at frame %llu: delay mode, no saves until the next round", (unsigned long long)ring::latest());
      net_close_modules(g_online && g_warm);
      net_forget_frames();
      g_net_mode = NetMode::Delay;
    }
  }
  // Online: predictions only in rollback mode (settle and delay: the game waits for the input, as stock), and
  // only while the first frame that ran an unconfirmed input is at most kSlots - 5 (7) frames back: that frame has to
  // stay loadable (window 11) until its correction arrives. Waited frames share one save (waited()). (3 of 7
  // until run 18: with the 12-frame ring it kept prediction at 4 frames, below the limit of 6.)
  if (g_online) {
    bool ok = g_net_mode == NetMode::Rollback;
    if (ok) {
      const uint32_t conf = net_online::confirmed_upto();
      const uint64_t latest = ring::latest();
      for (uint64_t f = ring::oldest(); f <= latest; ++f) {
        const NetFrame& n = nf(f);
        if (n.frame != f || n.dev_idx == UINT32_MAX || (conf != UINT32_MAX && n.dev_idx <= conf)) continue;
        if (latest - f + 1 >= ring::kSlots - 4) ok = false;
        break;
      }
    }
    net_online::set_predict(ok);
  }
  if (g_net_mode == NetMode::Delay) {  // a plain frame with the arrived input
    g_net_live = UINT64_MAX;
    if (g_online && g_warm) warm_save();
    if (!g_online) battle_input::net_frame(g_net_remote_p, g_net_pred);
    g_in_step = false;
    return true;
  }
  if (g_net_target != UINT64_MAX) {
    const uint64_t target = g_net_target;
    g_net_target = UINT64_MAX;
    const uint64_t from = ring::latest();
    const bool can = nf(target).frame == target && target <= from && target >= ring::oldest() &&
                     battle_heap::can_load(target) && (!page_cow::latest_frame() || page_cow::can_load(target));
    if (!can) {
      if (g_ns.refused++ < 10)
        RB_LOG("[net] can't load frame %llu (latest %llu, oldest %llu, battle heap %s, page_cow %s)",
               (unsigned long long)target, (unsigned long long)from, (unsigned long long)ring::oldest(),
               battle_heap::can_load(target) ? "ok" : "NO",
               !page_cow::latest_frame() || page_cow::can_load(target) ? "ok" : "NO");
    } else {
      g_net_t0 = perf::now_ms();
      g_net_rerun = true;  // the load's own frees count as the rollback's
      sampler::begin();  // profile the whole rollback: load, target frame, re-run frames, live frame (net_after ends it)
      const bool hold_now = g_online && frame_step::hold_requested();
      g_coll_with_load = parallel_coll();
      const bool loaded_all = load_all(target, true);
      g_coll_with_load = false;
      if (loaded_all) {
        // pad_sync in this frame answers for the live frame: it starts from the live pause bit, not the loaded one.
        if (g_online) frame_step::request_hold(hold_now);
        if (g_coll_loaded)
          TM("L coll_world::net_loaded", coll_world::net_loaded_rest());
        else
          TM("L coll_world::net_loaded", coll_world::net_loaded());
        g_rb_frame = true;
        ++g_ns.rollbacks;
        const uint64_t depth = from - target + 1;
        if (depth > g_ns.max_depth) g_ns.max_depth = depth;
        g_frame_depth = static_cast<int>(depth);
        if (g_online) net_display::note_rollback(depth);
        if (g_online && g_ns.rollbacks <= 60)
          RB_LOG("[net] rollback %llu: frames %llu..%llu (session frames %d..%d), battle-flow state %d",
                 (unsigned long long)g_ns.rollbacks, (unsigned long long)target, (unsigned long long)from,
                 static_cast<int>(nf(target).dev_in), static_cast<int>(nf(from).dev_in), g_flow_last);
        // After the step job: frames target+1..from and the live one.
        g_pending_rerun_ms = g_rerun_per_frame_ms * static_cast<double>(depth);
        // A latest frame spent waiting isn't re-run: the live frame takes its place in the ring.
        const bool drop_wait = from > target && waited(from);
        g_net_resim_end = drop_wait ? from - 1 : from;
        if (drop_wait) ++g_ns.shared;
        g_net_in_resim = true;
        const NetFrame& n = nf(target);
        frame_step::set_timing(n.pre);
        if (g_online)
          net_online::set_redeliver(n.dev_in, n.held);  // after pad_sync, which consumes the live frame's index
        else
          battle_input::net_frame(g_net_remote_p, net_input_for(target), n.local_valid ? n.local : -1);
        g_target_skips = g_online && rerun_skip::any_target() &&
                         (g_skip_target >= 2 || (g_skip_target == 1 && (g_ns.rollbacks & 1)));
        if (g_target_skips) rerun_skip::set_target_active(true);
        g_target_t0 = perf::now_ms();
        g_ph.load = g_target_t0 - g_net_t0;
        g_step_tid = GetCurrentThreadId();
        g_in_step = true;
        return true;
      }
      sampler::end();
      net_reset_history();  // the load refused after all (page_cow closed): start over
      if (g_ns.refused++ < 10) RB_LOG("[net] load of frame %llu failed", (unsigned long long)target);
    }
  }
  frame_step::Timing t_now;
  frame_step::get_timing(t_now);
  const uint64_t last = ring::latest();
  if (waited(last) && last == g_net_live && nf(last).pre.speed == t_now.speed && nf(last).pre.acc == t_now.acc) {
    // This frame shares the waited frame's save (its record is overwritten when it's done).
    ++g_ns.shared;
    if (++g_wait_run > g_ns.longest_wait) g_ns.longest_wait = g_wait_run;
  } else {
    if (g_wait_run >= ring::kSlots - 6 && g_wait_logged++ < 50)
      RB_LOG("[net] waited %llu frames for the other player (session frame %d); one save for all of them",
             (unsigned long long)g_wait_run, static_cast<int>(g_last_dev_in));
    g_wait_run = 0;
    if (!net_save(true)) {
      ++g_ns.skipped;
      net_reset_history();
      return false;
    }
  }
  g_net_live = ring::latest();
  if (!g_online) battle_input::net_frame(g_net_remote_p, g_net_pred);
  g_step_tid = GetCurrentThreadId();
  g_in_step = true;
  return true;
}

// ---- online (net_online) ----
// A frame ran (f: its ring frame, UINT64_MAX in delay mode): the session frame it consumed.
// A re-run frame must step the sim as often as it did the first time, else the PCs drift apart for good.
void online_check_steps(uint64_t f, const NetFrame& old, int steps) {
  if (steps == old.steps) return;
  if (g_ns.step_mismatch++ < 20)
    RB_LOG("[net] re-run of frame %llu (session frame %d, %s) ran %d steps, %d the first time", (unsigned long long)f,
           static_cast<int>(old.dev_idx), old.held ? "held" : "not held", steps, old.steps);
}

void online_frame_done(uint64_t f, uint32_t consumed, bool held) {
  if (consumed != UINT32_MAX) g_last_dev_in = consumed;
  if (f == UINT64_MAX) return;
  NetFrame& n = nf(f);
  n.dev_idx = consumed;
  n.dev_in = g_last_dev_in;
  n.held = held;
}

// End of a live frame: a misprediction found since the last one schedules a rollback to the first ring frame that
// ran with that session frame's input (or a newer one).
void online_live_end(int steps) {
  ++g_ns.frames;
  ++g_net_clock;
  if (g_net_mode == NetMode::Settle) ++g_ns.settle_frames;
  if (g_net_mode == NetMode::Delay) ++g_ns.delay_frames;
  g_ns.steps += steps > 0 ? steps : 0;
  if (steps < 1) ++g_ns.idle;
  const uint32_t mis = net_online::take_mispredicted();
  if (mis != UINT32_MAX) {
    ++g_ns.mispredicted;
    uint64_t target = UINT64_MAX;
    if (g_net_mode != NetMode::Delay && ring::latest() != UINT64_MAX) {
      for (uint64_t f = ring::oldest(); f <= ring::latest(); ++f) {
        const NetFrame& n = nf(f);
        if (n.frame != f || n.dev_in == UINT32_MAX || n.dev_in < mis) continue;
        // The oldest frame in the ring already past it: the one that ran it has left the window.
        if (f == ring::oldest() && n.dev_in != mis) break;
        target = f;
        break;
      }
    }
    if (target == UINT64_MAX) {
      if (g_ns.too_old++ < 10)
        RB_LOG("[net] session frame %u mispredicted but no saved frame ran it (ring %llu..%llu, mode %s): LEFT AS IS",
               mis, (unsigned long long)ring::oldest(), (unsigned long long)ring::latest(), mode_name(g_net_mode));
    } else if (g_net_target == UINT64_MAX || target < g_net_target) {
      g_net_target = target;
    }
  }
  const ULONGLONG now = GetTickCount64();
  if (now - g_ns.last >= 10'000) {
    g_ns.last = now;
    const double avg = g_ns.rollbacks ? g_ns.ms / static_cast<double>(g_ns.rollbacks) : 0;
    RB_LOG("[net] online so far: %llu frames (%llu idle, %llu not saved), %llu mispredicted -> %llu rollbacks, %llu "
           "frames re-run (deepest %llu), %llu too old, %llu refused loads, %llu re-run step count differences; "
           "rollback %.2f ms avg, %.2f max; %llu waited frames without a save of their own (longest wait %llu); %llu "
           "re-run frames not saved (inputs final); now %s",
           (unsigned long long)g_ns.frames, (unsigned long long)g_ns.idle, (unsigned long long)g_ns.skipped,
           (unsigned long long)g_ns.mispredicted, (unsigned long long)g_ns.rollbacks,
           (unsigned long long)g_ns.resim_frames, (unsigned long long)g_ns.max_depth, (unsigned long long)g_ns.too_old,
           (unsigned long long)g_ns.refused, (unsigned long long)g_ns.step_mismatch, avg, g_ns.max_ms,
           (unsigned long long)g_ns.shared, (unsigned long long)g_ns.longest_wait, (unsigned long long)g_ns.final_skips,
           mode_name(g_net_mode));
    depth_log();
    frame_step::log_limiter_stats();
    sound_once::log_stats();
    watch_stream::log_stats();
    mt_report();
    sampler::report();
  }
}

void online_after(int steps) {
  g_in_step = false;
  battle_input::sync_end();
  const uint32_t consumed = net_online::take_consumed();
  net_online::set_redeliver(UINT32_MAX);
  if (!g_net_in_resim) {
    online_frame_done(g_net_live, consumed, frame_step::hold_applied());
    if (g_net_live != UINT64_MAX) net_record(g_net_live, steps);
    net_online::note_scene(consumed, !is_round(flow_state()));
    online_live_end(steps);
    // Hashed in rounds only: loading and cutscenes needn't match between the PCs.
    if (g_net_target == UINT64_MAX && g_net_mode != NetMode::Delay) net_online::frame_simulated(consumed);
    return;
  }
  // The game's own frame re-ran the target with its inputs (set_redeliver); the session frame pad_sync consumed in
  // it belongs to the live frame. Re-run the rest, then the live frame.
  g_net_in_resim = false;
  if (g_target_skips) rerun_skip::set_target_active(false);
  mt_add(g_target_skips ? "R target frame (game's own), target_skip_fns on" : "R target frame (game's own), target_skip_fns off",
         perf::now_ms() - g_target_t0);
  g_target_skips = false;
  const bool live_held = net_online::take_live_hold();
  struct ProfEnd {
    ~ProfEnd() { sampler::end(); }
  } prof_end;
  uint64_t f = ring::latest();  // the target
  const double t_rr0 = perf::now_ms();
  if (g_release_t >= g_target_t0) {
    g_ph.wait = g_release_t - g_target_t0;
    g_ph.target = t_rr0 - g_release_t;
  } else {
    g_ph.target = t_rr0 - g_target_t0;
  }
  struct RerunCost {
    double t0;
    uint64_t frames;
    ~RerunCost() {
      if (!frames) return;
      const double per = (perf::now_ms() - t0) / static_cast<double>(frames);
      g_rerun_per_frame_ms += (per - g_rerun_per_frame_ms) * 0.1;
      mt_add("R after the step job (re-runs + live)", perf::now_ms() - t0);
    }
  } rerun_cost{t_rr0, g_net_resim_end - f + 1};
  online_check_steps(f, nf(f), steps);
  net_record(f, steps);
  ++g_ns.resim_frames;
  net_online::note_scene(nf(f).dev_idx, !is_round(flow_state()));
  net_online::frame_simulated(nf(f).dev_idx);
  struct SkipScope {
    SkipScope() {
      rerun_skip::set_trial(-1);
      rerun_skip::set_active(true);
    }
    ~SkipScope() { rerun_skip::set_active(false); }
  } skip_scope;
  while (f < g_net_resim_end) {
    ++f;
    const NetFrame old = nf(f);
    if (old.frame != f) {
      RB_LOG("[net] frame %llu missing from the history during a re-run", (unsigned long long)f);
      net_reset_history();
      return;
    }
    // A frame that runs only final inputs is never loaded again: no save (its record stays, for the targets' search).
    const uint32_t fin = g_skip_final ? net_online::final_upto() : UINT32_MAX;
    if (fin != UINT32_MAX && old.dev_in != UINT32_MAX && old.dev_in <= fin) {
      ring::skip_save();
      ++g_ns.final_skips;
      mt_add("R re-run frame: save skipped (inputs final)", 0);
    } else {
      const double t_s = perf::now_ms();
      const bool resaved = net_save(false);
      mt_add("R re-run frame: save", perf::now_ms() - t_s);
      g_ph.rr_save += perf::now_ms() - t_s;
      if (!resaved) {
        ++g_ns.skipped;
        net_reset_history();
        return;
      }
    }
    if (old.dev_in != UINT32_MAX) net_online::deliver(old.dev_in);
    frame_step::request_hold(old.held);
    g_step_tid = GetCurrentThreadId();
    g_in_step = true;
    frame_step::Timing t;
    frame_step::get_timing(t);
    const double t_r = perf::now_ms();
    const int n_steps = frame_step::rerun_frame(t);
    mt_add("R re-run frame: game", perf::now_ms() - t_r);
    g_ph.rr_game += perf::now_ms() - t_r;
    g_in_step = false;
    online_check_steps(f, old, n_steps);
    net_record(f, n_steps < 0 ? 0 : n_steps);
    ++g_ns.resim_frames;
    net_online::note_scene(old.dev_idx, !is_round(flow_state()));
    net_online::frame_simulated(old.dev_idx);
  }
  // The live frame, with the session frame consumed in the game's own frame.
  const double t_live0 = perf::now_ms();
  rerun_skip::set_active(false);
  g_net_rerun = false;
  if (!net_save(true)) {
    ++g_ns.skipped;
    net_reset_history();
    return;
  }
  g_net_live = ring::latest();
  online_frame_done(g_net_live, consumed, live_held);
  if (nf(g_net_live).dev_in != UINT32_MAX) net_online::deliver(nf(g_net_live).dev_in);
  frame_step::request_hold(live_held);
  g_step_tid = GetCurrentThreadId();
  g_in_step = true;
  frame_step::Timing t;
  frame_step::get_timing(t);
  const int live_steps = frame_step::rerun_frame(t);
  g_in_step = false;
  net_record(g_net_live, live_steps < 0 ? 0 : live_steps);
  const double ms = perf::now_ms() - g_net_t0;
  g_ph.live = perf::now_ms() - t_live0;
  g_ns.ms += ms;
  if (ms > g_ns.max_ms) g_ns.max_ms = ms;
  depth_note_work(ms);
  net_online::note_scene(consumed, !is_round(flow_state()));
  online_live_end(live_steps < 0 ? 0 : live_steps);
  if (g_net_target == UINT64_MAX) net_online::frame_simulated(consumed);
}

void net_after(int steps) {
  if (g_online) {
    online_after(steps);
    return;
  }
  g_in_step = false;
  if (g_net_live == UINT64_MAX && !g_net_in_resim) {  // delay mode
    battle_input::sync_end();
    net_live_end(UINT64_MAX, steps);
    return;
  }
  if (!g_net_in_resim) {
    net_record(g_net_live, steps);
    battle_input::sync_end();
    net_live_end(g_net_live, steps);
    return;
  }
  // The game's own frame re-ran the rollback's target; re-run the rest, then the live frame.
  g_net_in_resim = false;
  struct ProfEnd {
    ~ProfEnd() { sampler::end(); }
  } prof_end;
  uint64_t f = ring::latest();  // the target
  const double t_rr0 = perf::now_ms();
  const uint64_t rr_frames = g_net_resim_end - f + 1;  // re-runs + the live frame
  struct RerunCost {
    double t0;
    uint64_t frames;
    ~RerunCost() {
      if (!frames) return;
      const double per = (perf::now_ms() - t0) / static_cast<double>(frames);
      g_rerun_per_frame_ms += (per - g_rerun_per_frame_ms) * 0.1;
      mt_add("R after the step job (re-runs + live)", perf::now_ms() - t0);
    }
  } rerun_cost{t_rr0, rr_frames};
  if (steps != nf(f).steps) ++g_ns.step_mismatch;
  net_record(f, steps);
  battle_input::sync_end();
  ++g_ns.resim_frames;
  // Re-run frames before the live one may leave out the systems listed in ini rerun_skip_fns (experiment).
  struct SkipScope {
    SkipScope() {
      rerun_skip::set_trial(-1);  // deep-test candidates aren't used here
      rerun_skip::set_active(true);
    }
    ~SkipScope() { rerun_skip::set_active(false); }
  } skip_scope;
  while (f < g_net_resim_end) {
    ++f;
    const NetFrame old = nf(f);
    const double t_s = perf::now_ms();
    const bool resaved = net_save(false);
    mt_add("R re-run frame: save", perf::now_ms() - t_s);
    g_ph.rr_save += perf::now_ms() - t_s;
    if (!resaved) {
      ++g_ns.skipped;
      net_reset_history();
      return;
    }
    if (old.frame != f) {
      RB_LOG("[net] frame %llu missing from the history during a re-run", (unsigned long long)f);
      net_reset_history();
      return;
    }
    NetFrame& n = nf(f);
    n.local = old.local;
    n.local_valid = old.local_valid;
    battle_input::net_frame(g_net_remote_p, net_input_for(f), old.local_valid ? old.local : -1);
    g_step_tid = GetCurrentThreadId();
    g_in_step = true;
    frame_step::Timing t;
    frame_step::get_timing(t);
    const double t_r = perf::now_ms();
    const int n_steps = frame_step::rerun_frame(t);
    mt_add("R re-run frame: game", perf::now_ms() - t_r);
    g_ph.rr_game += perf::now_ms() - t_r;
    g_in_step = false;
    if (n_steps != old.steps) ++g_ns.step_mismatch;
    net_record(f, n_steps < 0 ? 0 : n_steps);
    battle_input::sync_end();
    ++g_ns.resim_frames;
  }
  // The live frame.
  rerun_skip::set_active(false);
  g_net_rerun = false;
  if (!net_save(true)) {
    ++g_ns.skipped;
    net_reset_history();
    return;
  }
  g_net_live = ring::latest();
  battle_input::net_frame(g_net_remote_p, g_net_pred);
  g_step_tid = GetCurrentThreadId();
  g_in_step = true;
  frame_step::Timing t;
  frame_step::get_timing(t);
  const int live_steps = frame_step::rerun_frame(t);
  g_in_step = false;
  net_record(g_net_live, live_steps < 0 ? 0 : live_steps);
  battle_input::sync_end();
  const double ms = perf::now_ms() - g_net_t0;
  g_ns.ms += ms;
  if (ms > g_ns.max_ms) g_ns.max_ms = ms;
  depth_note_work(ms);
  net_live_end(g_net_live, live_steps < 0 ? 0 : live_steps);
}
}  // namespace

void toggle_net() {
  if (g_want || g_running) {
    RB_LOG("[net] the sync test is on: F4 / Shift+F4 it off first");
    return;
  }
  const bool now = !g_net_want.load();
  g_net_want = now;
  RB_LOG("[net] loopback rollback %s", now ? "requested ON (Ctrl+F4 again to stop)" : "requested OFF");
}

// Online match (net_probe): turn off whichever test is requested; it stops at its next frame as with the hotkeys.
bool stop_all() {
  const bool was = g_want.exchange(false) | g_net_want.exchange(false);
  if (was) RB_LOG("[sync] tests requested OFF (online match)");
  return was;
}

void toggle(int depth) {
  if (g_net_want || g_net_running) {
    RB_LOG("[sync] loopback rollback is on: Ctrl+F4 it off first");
    return;
  }
  const bool now = !g_want.load();
  if (now) g_want_depth = depth < 1 ? 1 : depth > static_cast<int>(ring::kSlots) - 1 ? static_cast<int>(ring::kSlots) - 1 : depth;
  g_want = now;
  RB_LOG("[sync] %s", now ? "requested ON (F4 again to stop)" : "requested OFF");
}

bool active() { return g_want || g_running || g_net_want || g_net_running || g_online_want; }

void poll_online() {
  // Not while the sync test runs (the online lockout stops it first). Off only after 30 frames in a row, so a
  // one-frame read gap doesn't restart the mode.
  const bool w = net_online::wanted() && !g_running;
  if (w) {
    g_online_off_frames = 0;
    if (!g_online_want.exchange(true)) RB_LOG("[net] online rollback wanted: linked modded peer, room or ranked match");
  } else if (g_online_want.load() && ++g_online_off_frames >= 30) {
    g_online_want = false;
    RB_LOG("[net] online rollback no longer wanted (match over or peer gone)");
  }
}
bool net_on() { return g_net_want || g_net_running; }
bool online_rollback() { return g_net_running && g_online; }
bool online_saves() { return online_rollback() && g_net_mode != NetMode::Delay; }
bool in_step() { return g_in_step.load(); }
bool in_rerun() { return g_net_rerun.load(); }
bool frame_rolled_back() { return g_rb_frame.load(); }
double pending_rerun_ms() { return g_pending_rerun_ms.load(); }
void note_release(double late_ms) {
  if (!g_net_running || !g_online) return;
  g_release_t = perf::now_ms();
  if (late_ms < 0) return;  // limiter state not readable
  NetStats::Depth& r = g_ns.depth[depth_row(g_prev_depth)];
  if (late_ms > kLongMs) {
    ++r.long_frames;
    return;
  }
  ++r.releases;
  if (late_ms > kLateMs) {
    ++r.late;
    r.late_ms += late_ms;
    if (late_ms > r.late_max) r.late_max = late_ms;
  }
}
bool born_in_cycle(uintptr_t p) {
  std::lock_guard lock(g_ev_mutex);
  return g_born.count(p) != 0;
}
unsigned long step_thread() { return g_step_tid.load(); }
void relog_events(int cycles) { g_ev_relog = cycles; }

bool before() {
  const bool online_want = g_online_want.load();
  if ((online_want || g_net_want) != g_net_running || (g_net_running && online_want != g_online)) {
    if (g_net_running) {
      net_stop();
      return false;
    }
    net_start(online_want);
  }
  if (g_net_running) return net_before();
  if (g_want != g_running) {
    if (g_running) {
      stop();
      return false;
    }
    g = Agg{};
    {
      std::lock_guard lock(g_ev_mutex);
      g_ev_agg.clear();
      g_events[0].clear();
      g_events[1].clear();
      g_ev_cycles_logged = g_double_frees = 0;
      g_bh_off.clear();
      g_bh_off_logged = 0;
      g_bh_cross = 0;
    }
    alloc_track::set_listener(&on_alloc_event);
    diag::set_addr_note(&crash_note);
    g.last_summary = GetTickCount64();
    g_windows.clear();
    battle_heap::exe_windows(g_windows);
    g_phase = Phase::A;
    g_cycle_ok = false;
    g_depth = g_want_depth.load();
    g_k = 0;
    g_ds = DeepStats{};
    ring::set_depth(static_cast<size_t>(g_depth));
    g_running = true;
    g_sound_watched = false;
    read_round_states();
    g_test_paused = false;
    g_test_flow = -2;
    RB_LOG("[sync] ON (depth %d): %zu exe windows; game runs at half speed or less", g_depth, g_windows.size());
    log_world_location();
    write_watch::log_status();
    // Who writes the fighter field that differs in most steps (block +0x650, high dword: B = A + depth,
    // 2026-12-17)? Fixed by model_motions; off by default since (it takes a debug register the random-number
    // index watch uses). ini [debug] fighter_watch=1 turns it on; fighter_watch_off = offset in the block.
    if (data_watch::enabled() && config::get_int(L"debug", L"fighter_watch", 0)) {
      const int who = config::get_int(L"debug", L"fighter_watch_player", 1);  // 0 = P1, 1 = P2
      const uintptr_t f = battle_input::fighter(who);
      alloc_track::Block b;
      if (f && alloc_track::find(f, b)) {
        const uintptr_t at = b.base + static_cast<uintptr_t>(config::get_int(L"debug", L"fighter_watch_off", 0x654));
        RB_LOG("[sync] P%d fighter %p in block %p size 0x%zx caller +0x%x (fighter at block +0x%llx); watching block "
               "+0x%llx",
               who + 1, reinterpret_cast<void*>(f), reinterpret_cast<void*>(b.base), b.size, b.caller[0],
               (unsigned long long)(f - b.base), (unsigned long long)(at - b.base));
        if (!data_watch::arm(at, who ? "P2 fighter field" : "P1 fighter field")) RB_LOG("[sync] fighter watch: no free debug register");
      } else {
        RB_LOG("[sync] P%d fighter %p: block not found", who + 1, reinterpret_cast<void*>(f));
      }
    }
  }
  if (!g_running) return false;

  // Only during rounds (as the loopback): outside the intro / fight states no cycle starts, and a cycle the state
  // leaves them in (a KO in pass A) is dropped before its load, so B never re-runs a round end.
  {
    uint32_t vt = 0;
    const int st = flow_state(&vt);
    if (st != g_test_flow) {
      RB_LOG("[sync] battle-flow state %d -> %d (state object vtable +0x%x)", g_test_flow, st, vt);
      g_test_flow = st;
    }
    if (!is_round(st)) {
      const bool mid = g_phase == Phase::B || g_k > 0;
      if (mid) {
        ++g_ds.aborted_round;
        g_phase = Phase::A;
        g_cycle_ok = false;
        g_k = 0;
        battle_input::sync_end();
      }
      if (!g_test_paused) {
        RB_LOG("[sync] round over (flow state %d)%s: test paused until the next round", st,
               mid ? ", the cycle in progress dropped before its load" : "");
        test_pause_modules();
        g_test_paused = true;
      }
      return false;
    }
    if (g_test_paused) {
      RB_LOG("[sync] round state %d (%s): test on again", st, st == g_fight_state ? "fight" : "intro");
      g_test_paused = false;
    }
  }

  if (g_phase == Phase::A) {
    heap_checks("before the save (after B or the gap after it)");
    if (g_k == 0) async_req::begin_cycle();
    if (!save_all(g_k == 0)) {
      ++g.skipped;
      g_k = 0;
      return false;
    }
    if (g_k == 0) g_cycle_frame0 = ring::latest();
    if (g_k == 0) rng_watch::a_start();
    async_req::set_phase('A');
    cam_slots::set_phase('A');
    coll_world::set_phase('A');
    link_guard::set_phase('A');
    setup_watch::set_phase('A');
    frame_step::get_timing(g_cf[g_k].pre);
    if (g_k == 0) g_timing_pre = g_cf[0].pre;
    if (g_cf[g_k].pre.speed < 1.0f) ++g.slow_frames;
    battle_input::sync_capture();
    {
      std::lock_guard lock(g_ev_mutex);
      g_born.clear();  // blocks made since the latest save
      if (g_k == 0) {  // the cycle's records
        g_events[0].clear();
        g_events[1].clear();
        g_bh_alloc[0].clear();
        g_bh_alloc[1].clear();
        g_seq_a.clear();
      }
    }
    g_step_tid = GetCurrentThreadId();
    g_in_step = true;
    return true;
  }
  // Phase B
  heap_checks("before the load (after A or the gap after it)");
  const double t_load = perf::now_ms();
  g_t_load0 = t_load;
  // The cycle's first frame (depth 1: the latest). Every module must still have it.
  const uint64_t target = g_cycle_frame0;
  const bool loadable = g_cycle_ok && battle_heap::can_load(target) &&
                        (!page_cow::latest_frame() || page_cow::can_load(target));
  if (g_cycle_ok && !loadable && g_ds.refused++ < 10)
    RB_LOG("[sync] can't load frame %llu (battle heap %s, page_cow %s; latest %llu)", (unsigned long long)target,
           battle_heap::can_load(target) ? "ok" : "NO", !page_cow::latest_frame() || page_cow::can_load(target) ? "ok" : "NO",
           (unsigned long long)ring::latest());
  if (!load_all(target, loadable)) {
    ++g.skipped;
    g_phase = Phase::A;
    g_cycle_ok = false;
    g_k = 0;
    battle_input::sync_end();
    return false;
  }
  rng_watch::b_start();
  async_req::set_phase('B');
  cam_slots::set_phase('B');
  coll_world::set_phase('B');
  link_guard::set_phase('B');
  setup_watch::set_phase('B');
  heap_checks("right after the load");
  {
    std::lock_guard lock(g_ev_mutex);
    g_seq_b = 0;
    g_seq_diverged = false;
    g_seq_tail = 0;
  }
  frame_step::set_timing(g_cf[0].pre);  // same speed + accumulator -> same step count as A
  battle_input::sync_replay(g_cf[0].in);
  g_step_tid = GetCurrentThreadId();
  g_in_step = true;
  return true;
}

void after(int steps) {
  if (g_net_running) {
    net_after(steps);
    return;
  }
  if (!g_running) return;
  g_in_step = false;
  battle_input::sync_end();
  heap_checks(g_phase == Phase::A ? "at the end of A" : "at the end of B");
  if (g_phase == Phase::A) {
    if (steps < 1) {  // slow motion between steps, pause, menu: nothing ran, save again next frame
      ++g.idle;
      if (g_k > 0) {  // a deep cycle starts over (a 0-step frame isn't re-run yet)
        ++g_ds.aborted_idle;
        g_k = 0;
      }
      return;
    }
    g_cf[g_k].in = battle_input::sync_captured();
    g_cf[g_k].steps = steps;
    if (g_k < 16) snap_fighters(g_fsnap_a[g_k]);
    {
      char m[48];
      sprintf_s(m, "end of A frame %d", g_k + 1);
      data_watch::mark(m);
    }
    if (g_k + 1 >= g_depth) rng_watch::a_end();
    world_queue::mark();
    if (++g_k < g_depth) return;  // more frames in this pass
    g_k = 0;
    g_steps_a = 0;
    for (int k = 0; k < g_depth; ++k) g_steps_a += g_cf[k].steps;
    frame_step::get_timing(g_timing_a);
    battle_heap::copy_region(g_region_a, g_base_a);
    copy_exe(g_exe_a);
    cam_slots::probe("after A");
    g_cycle_ok = true;
    g_phase = Phase::B;
    return;
  }
  g_phase = Phase::A;
  g_cycle_ok = false;
  if (const int nc = g_depth > 1 ? rerun_skip::candidates() : 0) {  // this cycle's candidate (or none: baseline)
    const int t = static_cast<int>(g_trial_cycle++ % (nc + 1));
    rerun_skip::set_trial(t == nc ? -1 : t);
  }
  // Every cycle skips them, as online. Taking turns (build 6b2827f1) showed no difference in 7692 frames without the
  // skips. ini [debug] rerun_skip_turns=1 brings it back.
  static const bool turns = config::get_int(L"debug", L"rerun_skip_turns", 0) != 0;
  g_fs_skips = !turns || rerun_skip::candidates() > 0 || (g_ds.cycles & 1);
  if (steps == g_cf[0].steps) check_fighters(0);
  // Deep: the cycle's other frames, right here on the step job's thread (one displayed frame).
  if (g_depth > 1) {
    if (steps != g_cf[0].steps) {
      if (g.timing_mismatch++ < 10)
        RB_LOG("[sync] TIMING mismatch in re-run frame 1 of %d: A ran %d steps, B %d", g_depth, g_cf[0].steps, steps);
      ++g.skipped;
      return;
    }
    const double t0 = perf::now_ms();
    for (int k = 1; k < g_depth; ++k) {
      battle_input::sync_replay(g_cf[k].in);
      g_step_tid = GetCurrentThreadId();
      g_in_step = true;
      {
        char m[48];
        sprintf_s(m, "re-run frame %d of %d starts", k + 1, g_depth);
        data_watch::mark(m);
      }
      rerun_skip::set_active(g_fs_skips && k < g_depth - 1);  // as in Ctrl+F4: the last frame runs everything
      const int n = frame_step::rerun_frame(g_cf[k].pre);
      rerun_skip::set_active(false);
      g_in_step = false;
      battle_input::sync_end();
      ++g_ds.reran;
      if (n == g_cf[k].steps) check_fighters(k);
      {
        char where[48];
        sprintf_s(where, "after re-run frame %d of %d", k + 1, g_depth);
        heap_checks(where);
      }
      if (n != g_cf[k].steps) {
        if (g.timing_mismatch++ < 10)
          RB_LOG("[sync] TIMING mismatch in re-run frame %d of %d: A ran %d steps, B %d", k + 1, g_depth, g_cf[k].steps, n);
        ++g.skipped;
        return;
      }
      steps += n;
    }
    const double t1 = perf::now_ms();
    if (TrialStats* ts = trial_stats()) {
      ++ts->cycles;
      ts->rerun_ms += t1 - t0;
    }
    ++g_ds.cycles;
    g_ds.rerun_ms += t1 - t0;
    g_ds.load_ms += t0 - g_t_load0;  // load + the game's own frame (first re-run) + its tasks
    if (t1 - g_t_load0 > g_ds.max_ms) g_ds.max_ms = t1 - g_t_load0;
  }
  page_cow::after_b();
  cam_slots::probe("after B");
  analyse_events();
  frame_step::Timing tb;
  frame_step::get_timing(tb);
  if (steps != g_steps_a || tb.speed != g_timing_a.speed || tb.acc != g_timing_a.acc) {
    if (g.timing_mismatch++ < 10)
      RB_LOG("[sync] TIMING mismatch: from speed %.4f acc %.4f, A ran %d steps -> speed %.4f acc %.4f, "
             "B ran %d steps -> speed %.4f acc %.4f",
             g_timing_pre.speed, g_timing_pre.acc, g_steps_a, g_timing_a.speed, g_timing_a.acc, steps, tb.speed, tb.acc);
    if (steps != g_steps_a) {
      ++g.skipped;
      return;
    }
  }
  uintptr_t base_b = 0;
  rng_watch::b_end();
  battle_heap::copy_region(g_region_b, base_b);
  copy_exe(g_exe_b);
  if (base_b != g_base_a) {
    ++g.skipped;
    return;
  }
  compare();
}
}  // namespace rb::sync_test
