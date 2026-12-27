#include "core/kept_objs.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/battle_heap.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/alloc_track.h"

namespace rb::kept_objs {
namespace {
struct Root {
  const char* name;
  uintptr_t rva;         // global holding the object pointer
  intptr_t field;        // -1: the object itself; else follow the pointer at object+field
  size_t static_size;    // size when the object is a static in the exe (not a heap block)
  size_t keep_lo, keep_hi;  // [lo, hi) from the object: never restored (0, 0 = none)
};
constexpr Root kRoots[] = {
    // static at +0x5e69db0 (FUN_143977360: FUN_1439cbd90(&+0x5e69db0, ...)), fields up to +0x818.
    // +0x608..+0x660: the area worker's job counter and its two lock-free queues (+0x610 requests,
    // +0x638 second queue; push +0x2c26650, worker pop +0x3b15190, node free list +0x2c279d0). The
    // worker thread and its semaphores (+0x240, +0x228) aren't rolled back: restoring the queue words
    // left the worker woken with a queue that looked empty, spinning in SwitchToThread forever while
    // the main thread waited in +0x3976c20 (freezes on Muscle, The Throwdown, 30th Anniversary,
    // Colosseum: 05-state.md "Area worker queue").
    {"area manager", 0x5e6a5d0, -1, 0x820, 0x608, 0x660},
    {"current area", 0x5e6a5d0, 0x708, 0, 0, 0},
};
constexpr size_t kRoots_n = sizeof(kRoots) / sizeof(kRoots[0]);
constexpr size_t kMaxBlock = 0x100000;

struct Kept {
  uintptr_t obj = 0, base = 0;
  size_t skip_lo = 0, skip_hi = 0;  // make_shared refcounts (uses, weaks), left alone
  size_t keep_lo = 0, keep_hi = 0;  // Root::keep_lo/hi, from base
  std::vector<uint8_t> bytes;
};
Kept g_kept[ring::kSlots][kRoots_n];  // per rollback-window slot
struct Stats {
  uint64_t saves = 0, loads = 0, restored[kRoots_n] = {}, logged[kRoots_n] = {}, untracked[kRoots_n] = {};
  bool described[kRoots_n] = {};
} g_st;

bool in_bheap(uintptr_t p) {
  uintptr_t base = 0, end = 0, wrapper = 0;
  return p && battle_heap::region(base, end, wrapper) && p >= base && p < end;
}

uintptr_t resolve(const Root& r) {
  uintptr_t p = *reinterpret_cast<const uintptr_t*>(mem::image_base() + r.rva);
  if (p && r.field >= 0) p = *reinterpret_cast<const uintptr_t*>(p + r.field);
  return p;
}
}  // namespace

void save() {
  ++g_st.saves;
  const size_t slot = ring::save_slot();
  for (size_t i = 0; i < kRoots_n; ++i) {
    Kept& k = g_kept[slot][i];
    k = Kept{};
    const uintptr_t p = resolve(kRoots[i]);
    if (!p) continue;
    if (in_bheap(p)) {
      if (!g_st.described[i]) {
        g_st.described[i] = true;
        RB_LOG("[kept] %s %llx is in the battle heap (rolled back already)", kRoots[i].name, (unsigned long long)p);
      }
      continue;
    }
    const uintptr_t img = mem::image_base();
    if (p >= img && p < img + 0x9000000) {  // a static in the exe
      if (!kRoots[i].static_size) continue;
      if (!g_st.described[i]) {
        g_st.described[i] = true;
        RB_LOG("[kept] %s is a static at +0x%llx, keeping 0x%zx bytes", kRoots[i].name, (unsigned long long)(p - img),
               kRoots[i].static_size);
      }
      k.obj = k.base = p;
      k.keep_lo = kRoots[i].keep_lo;
      k.keep_hi = kRoots[i].keep_hi;
      k.bytes.assign(reinterpret_cast<const uint8_t*>(p), reinterpret_cast<const uint8_t*>(p) + kRoots[i].static_size);
      continue;
    }
    alloc_track::Block b;
    if (!alloc_track::find(p, b) || b.size > kMaxBlock) {
      if (g_st.untracked[i]++ < 4)
        RB_LOG("[kept] %s %llx isn't a tracked block (or too big: 0x%zx)", kRoots[i].name, (unsigned long long)p, b.size);
      continue;
    }
    if (!g_st.described[i]) {
      g_st.described[i] = true;
      RB_LOG("[kept] %s %llx: block %llx size 0x%zx, heap +0x%x, caller +0x%x +0x%x", kRoots[i].name,
             (unsigned long long)p, (unsigned long long)b.base, b.size, alloc_track::heap_offset(b.heap), b.caller[0],
             b.caller[1]);
    }
    k.obj = p;
    k.base = b.base;
    if (kRoots[i].keep_hi) {
      k.keep_lo = kRoots[i].keep_lo + (p - b.base);
      k.keep_hi = kRoots[i].keep_hi + (p - b.base);
    }
    if (p == b.base + 0x10) {
      k.skip_lo = 8;
      k.skip_hi = 0x10;
    }
    k.bytes.assign(reinterpret_cast<const uint8_t*>(b.base), reinterpret_cast<const uint8_t*>(b.base) + b.size);
  }
}

void load() {
  ++g_st.loads;
  const size_t slot = ring::load_slot();
  for (size_t i = 0; i < kRoots_n; ++i) {
    const Kept& k = g_kept[slot][i];
    if (!k.base) continue;
    alloc_track::Block b;
    const uintptr_t img = mem::image_base();
    const bool is_static = k.base >= img && k.base < img + 0x9000000;
    if (!is_static && (!alloc_track::find(k.base, b) || b.base != k.base || b.size != k.bytes.size())) {
      RB_LOG("[kept] %s block %llx is gone or changed; not restored", kRoots[i].name, (unsigned long long)k.base);
      continue;
    }
    auto* cur = reinterpret_cast<uint8_t*>(k.base);
    const size_t n = k.bytes.size();
    char buf[700];
    int len = 0;
    buf[0] = 0;
    size_t words = 0;
    for (size_t off = 0; off + 8 <= n; off += 8) {
      if (off >= k.skip_lo && off < k.skip_hi) continue;
      if (off >= k.keep_lo && off < k.keep_hi) continue;
      uint64_t a, s;
      std::memcpy(&a, cur + off, 8);
      std::memcpy(&s, &k.bytes[off], 8);
      if (a == s) continue;
      ++words;
      if (len < 600) len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx %llx->%llx", off - (k.obj - k.base),
                                      (unsigned long long)a, (unsigned long long)s);
    }
    if (!words) continue;
    ++g_st.restored[i];
    if (g_st.logged[i]++ < 12) RB_LOG("[kept] load puts %s back (%zu words, offsets from the object):%s", kRoots[i].name, words, buf);
    // Write back everything except the refcounts [skip_lo, skip_hi) and [keep_lo, keep_hi).
    size_t off = 0;
    const auto put = [&](size_t end) {
      if (end > off) std::memcpy(cur + off, k.bytes.data() + off, end - off);
    };
    const size_t ranges[2][2] = {{k.skip_lo, k.skip_hi}, {k.keep_lo, k.keep_hi}};
    const bool skip_first = k.skip_lo <= k.keep_lo;
    for (int r = 0; r < 2; ++r) {
      const auto& g = ranges[skip_first ? r : 1 - r];
      if (g[1] <= g[0]) continue;
      put(g[0]);
      off = std::max(off, g[1]);
    }
    put(n);
  }
}

void close() {
  for (auto& sl : g_kept)
    for (auto& k : sl) k = Kept{};
}

void log_stats() {
  char buf[300];
  int len = 0;
  buf[0] = 0;
  for (size_t i = 0; i < kRoots_n; ++i)
    len += sprintf_s(buf + len, sizeof(buf) - len, "%s %s: %llu restores", i ? ";" : "", kRoots[i].name,
                     (unsigned long long)g_st.restored[i]);
  RB_LOG("[kept] %llu saves, %llu loads;%s", (unsigned long long)g_st.saves, (unsigned long long)g_st.loads, buf);
}
}  // namespace rb::kept_objs
