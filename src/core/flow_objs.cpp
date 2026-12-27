#include "core/flow_objs.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"

namespace rb::flow_objs {
namespace {
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;
constexpr uintptr_t kOffSmallHeap = 0x190;
constexpr size_t kMaxSize = 0x4000;
// The battle-flow state machine's code: the holder's variant switches (FUN_14288ad90 KO, FUN_1428c2b00
// state 8, ...), its states and their containers all allocate in heap +0x190 from this range. Seen in the
// A/B compare (KO 2026-12-15): 0x18 round in progress (+0x28cf5aa, +0x8 advances every step), 0x30 KO state
// (+0x288613a, +0x20 countdown from 0xb4), 0x30-multiple vector storage (+0x2886cae), 0x50 map heads
// (+0x2840def), 0x68 list heads (+0x288b63f). The world update (+0x2835f70, +0x2836300) is in it too.
constexpr uint32_t kCodeLo = 0x2830000, kCodeHi = 0x28e0000;

struct Obj {
  size_t size;
  uint32_t caller;
};
struct Saved {
  uintptr_t ptr;
  size_t size;
  uint32_t caller;
  std::vector<uint8_t> bytes;
};

// Flow holder (static, the variant's owner): copied at each save for the diagnostic in load().
constexpr uintptr_t kRvaHolder = 0x5e5e0c0;
constexpr size_t kHolderSize = 0x1000;  // the diagnostic looks past the object too (a random state from +0x3e0 runs past +0x600)
uint64_t g_holder_saved[ring::kSlots][kHolderSize / 8];  // per rollback-window slot
int g_holder_logged = 0;
std::mutex g_m;
std::unordered_map<uintptr_t, Obj> g_live;  // tracked flow objects (live, by our bookkeeping)
std::vector<Saved> g_saved[ring::kSlots];
bool g_init = false, g_enabled = true, g_cfg = false;
uintptr_t g_heap = 0;
struct Stats {
  uint64_t saves = 0, loads = 0, restored = 0, changed = 0, reused = 0, dropped = 0;
} g_st;

bool is_flow_caller(uint32_t c) { return c >= kCodeLo && c < kCodeHi; }

uintptr_t small_heap() {
  if (g_heap) return g_heap;
  const uintptr_t mgr = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaMemManager));
  if (mgr) g_heap = *reinterpret_cast<uintptr_t*>(mgr + kOffSmallHeap);
  return g_heap;
}

bool safe_copy(void* d, const void* s, size_t n) {
  __try {
    std::memcpy(d, s, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void collect(void*, uintptr_t ptr, size_t size, uint32_t c0, uint32_t) {
  if (is_flow_caller(c0) && size <= kMaxSize) g_live[ptr] = Obj{size, c0};
}

bool enabled() {
  if (!g_cfg) {
    g_cfg = true;
    g_enabled = config::get_int(L"debug", L"flow_objs", 1) != 0;
  }
  return g_enabled;
}
}  // namespace

void on_alloc(const alloc_track::Event& e) {
  if (!g_init || e.heap != small_heap()) return;
  std::lock_guard lock(g_m);
  if (e.free)
    g_live.erase(e.ptr);
  else if (is_flow_caller(e.caller) && e.size <= kMaxSize)
    g_live[e.ptr] = Obj{e.size, e.caller};
}

void prepare() {
  if (!enabled() || !small_heap() || g_init) return;
  std::lock_guard lock(g_m);
  g_live.clear();
  alloc_track::for_each_block(g_heap, &collect, nullptr);
  g_init = true;
  RB_LOG("[flow] %zu battle-flow objects live before the first round", g_live.size());
}

void save() {
  if (!enabled() || !small_heap()) return;
  if (!g_init) {
    std::lock_guard lock(g_m);
    g_live.clear();
    alloc_track::for_each_block(g_heap, &collect, nullptr);  // the ones made before the test started
    g_init = true;
    RB_LOG("[flow] %zu battle-flow objects live at the first save", g_live.size());
  }
  const size_t slot = ring::save_slot();
  std::memcpy(g_holder_saved[slot], reinterpret_cast<const void*>(mem::rva(kRvaHolder)), kHolderSize);
  std::lock_guard lock(g_m);
  std::vector<Saved>& saved = g_saved[slot];
  saved.clear();
  for (const auto& [p, o] : g_live) {
    Saved s{p, o.size, o.caller, std::vector<uint8_t>(o.size)};
    if (safe_copy(s.bytes.data(), reinterpret_cast<const void*>(p), o.size)) saved.push_back(std::move(s));
  }
  ++g_st.saves;
}

// Diagnostic: words of the flow holder (+0x5e5e0c0) that pass A changed, logged at the load (A's value
// vs the saved one): the first 10 cycles in which any changed, then whenever the set of changed words
// is new.

void load() {
  if (!g_init) return;
  const size_t slot = ring::load_slot();
  const uint64_t* holder_saved = g_holder_saved[slot];
  const std::vector<Saved>& saved = g_saved[slot];
  if (g_holder_logged < 200) {
    const auto* cur = reinterpret_cast<const uint64_t*>(mem::rva(kRvaHolder));
    char buf[700];
    int len = 0, n = 0;
    size_t first = 0, last = 0;
    buf[0] = 0;
    uint64_t sig[kHolderSize / 8 / 64] = {};
    for (size_t i = 0; i < kHolderSize / 8; ++i) {
      if (cur[i] == holder_saved[i]) continue;
      sig[i / 64] |= 1ull << (i % 64);
      if (!n) first = i * 8;
      last = i * 8;
      ++n;
      if (len < 620)
        len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx %llx->%llx", i * 8, (unsigned long long)holder_saved[i],
                         (unsigned long long)cur[i]);
    }
    // Past the first 10, only when the set of changed words is new.
    static uint64_t s_last[kHolderSize / 8 / 64] = {};
    const bool fresh = std::memcmp(sig, s_last, sizeof(sig)) != 0;
    std::memcpy(s_last, sig, sizeof(sig));
    if (n && (g_holder_logged < 10 || fresh)) {
      ++g_holder_logged;
      RB_LOG("[flow] holder words pass A changed that the load left changed: %d (+0x%zx..+0x%zx):%s", n, first, last, buf);
    }
  }
  std::lock_guard lock(g_m);
  // Objects made since the save are dropped from the bookkeeping (the restored state doesn't hold them);
  // objects freed since the save are back (aux_heap held the free).
  g_st.dropped += g_live.size() > saved.size() ? g_live.size() - saved.size() : 0;
  g_live.clear();
  for (const Saved& s : saved) {
    alloc_track::Block b;
    if (alloc_track::find(s.ptr, b) && (b.base != s.ptr || b.size != s.size)) {
      ++g_st.reused;  // the address belongs to another block now: leave it
      continue;
    }
    auto* dst = reinterpret_cast<uint8_t*>(s.ptr);
    if (std::memcmp(dst, s.bytes.data(), s.size) != 0) {
      ++g_st.changed;
      safe_copy(dst, s.bytes.data(), s.size);
    }
    ++g_st.restored;
    g_live[s.ptr] = Obj{s.size, s.caller};
  }
  ++g_st.loads;
}

void close() {
  std::lock_guard lock(g_m);
  g_live.clear();
  for (auto& sv : g_saved) sv.clear();
  g_init = false;
}

void pause() {
  std::lock_guard lock(g_m);
  for (auto& sv : g_saved) sv.clear();
}

void log_stats() {
  if (!g_st.saves) return;
  RB_LOG("[flow] %llu saves, %llu loads: %llu objects put back (%llu changed), %llu addresses reused, %llu made since "
         "the save dropped",
         (unsigned long long)g_st.saves, (unsigned long long)g_st.loads, (unsigned long long)g_st.restored,
         (unsigned long long)g_st.changed, (unsigned long long)g_st.reused, (unsigned long long)g_st.dropped);
}
}  // namespace rb::flow_objs
