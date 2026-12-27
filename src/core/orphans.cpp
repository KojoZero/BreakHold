#include "core/orphans.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <atomic>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "core/battle_heap.h"
#include "core/config.h"
#include "core/log.h"
#include "core/page_cow.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/alloc_track.h"

namespace rb::orphans {
namespace {
struct Rec {
  uintptr_t heap = 0;
  size_t size = 0;
  uint32_t caller = 0;
  uint64_t frame = 0;
  uint32_t st[12] = {};  // game frames (RVAs) of the allocation
  uint32_t ms = 0;       // log time
};

void capture(uint32_t* out, size_t n) {
  void* f[40];
  const USHORT got = RtlCaptureStackBackTrace(2, 40, f, nullptr);
  const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  size_t k = 0;
  for (USHORT i = 0; i < got && k < n; ++i) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(f[i]);
    if (a >= exe && a - exe < 0x10000000) out[k++] = static_cast<uint32_t>(a - exe);
  }
}
std::mutex g_m;
std::unordered_map<uintptr_t, Rec> g_born;     // made in a step, frame still loadable
std::unordered_map<uintptr_t, Rec> g_orphans;  // made in a dropped frame, still alive
std::atomic<bool> g_on{false};
std::atomic<uint64_t> g_n_made{0}, g_n_orphaned{0}, g_n_freed_later{0}, g_n_freed_after_close{0};
std::atomic<bool> g_closed{false};
HANDLE g_reporter = nullptr;

bool rolled_back(uintptr_t p) {
  uintptr_t base = 0, end = 0, wrapper = 0;
  if (battle_heap::region(base, end, wrapper) && p >= base && p < end) return true;
  return page_cow::restores(p);
}

void on_event(const alloc_track::Event& e) {
  if (!g_on.load()) return;
  if (e.free) {
    std::lock_guard lock(g_m);
    g_born.erase(e.ptr);
    if (g_orphans.erase(e.ptr)) {
      ++g_n_freed_later;
      if (g_closed.load()) ++g_n_freed_after_close;
    }
    return;
  }
  if (!sync_test::in_step() || rolled_back(e.ptr)) {
    std::lock_guard lock(g_m);  // a reused address isn't the old orphan any more
    g_born.erase(e.ptr);
    g_orphans.erase(e.ptr);
    return;
  }
  Rec r{e.heap, e.size, e.caller, ring::latest()};
  if (!alloc_track::lean_stacks()) capture(r.st, 12);  // log-only detail (r.st zeroed otherwise)
  r.ms = static_cast<uint32_t>(GetTickCount64() & 0xffffffff);
  std::lock_guard lock(g_m);
  g_orphans.erase(e.ptr);
  g_born[e.ptr] = r;
  ++g_n_made;
}

void report(const char* when, size_t top) {
  struct Key {
    int heap;
    uint32_t c0, c1;
    size_t size;
    bool operator<(const Key& o) const { return std::tie(heap, c0, c1, size) < std::tie(o.heap, o.c0, o.c1, o.size); }
  };
  std::map<Key, std::pair<size_t, uintptr_t>> groups;
  std::unordered_map<uintptr_t, Rec> by_ptr;
  std::vector<std::pair<uintptr_t, Rec>> all;
  {
    std::lock_guard lock(g_m);
    all.assign(g_orphans.begin(), g_orphans.end());
  }
  size_t bytes = 0;
  for (const auto& [p, r] : all) {
    alloc_track::Block b;
    uint32_t c1 = 0;
    if (alloc_track::find(p, b) && b.base == p) c1 = b.caller[1];
    auto& g = groups[Key{alloc_track::heap_offset(r.heap), r.caller, c1, r.size}];
    if (g.first++ == 0) {
      g.second = p;
      by_ptr[p] = r;
    }
    bytes += r.size;
  }
  RB_LOG("[orphan] %s: %zu blocks (%zu bytes) made in dropped frames still alive, in %zu groups; %llu freed since "
         "they were orphaned (%llu after the test)",
         when, all.size(), bytes, groups.size(), (unsigned long long)g_n_freed_later.load(),
         (unsigned long long)g_n_freed_after_close.load());
  std::vector<std::pair<Key, std::pair<size_t, uintptr_t>>> v(groups.begin(), groups.end());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
  const uint32_t now = static_cast<uint32_t>(GetTickCount64() & 0xffffffff);
  for (size_t i = 0; i < v.size() && i < top; ++i) {
    const Rec& r = by_ptr[v[i].second.second];
    char st[200];
    int len = 0;
    st[0] = 0;
    for (int k = 0; k < 12 && r.st[k] && len < 180; ++k) len += sprintf_s(st + len, sizeof(st) - len, " +0x%x", r.st[k]);
    const auto* w = reinterpret_cast<const uint32_t*>(v[i].second.second);
    RB_LOG("[orphan]   %5zu x heap +0x%x size 0x%zx caller +0x%x +0x%x (e.g. %llx, made %.1f s ago; words %08x %08x %08x %08x "
           "%08x %08x) |%s",
           v[i].second.first, v[i].first.heap, v[i].first.size, v[i].first.c0, v[i].first.c1,
           (unsigned long long)v[i].second.second, (now - r.ms) / 1000.0, w[0], w[1], w[2], w[3], w[4], w[5], st);
  }
}

DWORD WINAPI reporter(LPVOID) {
  size_t last = SIZE_MAX;
  for (int i = 0; i < 80; ++i) {  // 20 minutes
    Sleep(15000);
    if (!g_closed.load()) return 0;  // a new test started
    size_t n;
    {
      std::lock_guard lock(g_m);
      n = g_orphans.size();
    }
    if (n != last) {
      report("later", 25);
      last = n;
    }
    if (n == 0) break;
  }
  return 0;
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"orphans", 1)) return;
  g_on = true;
  alloc_track::set_watcher(&on_event);
  RB_LOG("[orphan] tracking blocks made in dropped frames (heaps that aren't rolled back)");
}

void on_save() {
  if (!g_on.load()) return;
  g_closed = false;
  const uint64_t before = ring::oldest();
  std::lock_guard lock(g_m);
  for (auto it = g_born.begin(); it != g_born.end();)
    it = it->second.frame < before ? g_born.erase(it) : std::next(it);
}

void on_load() {
  if (!g_on.load()) return;
  const uint64_t from = ring::loading();
  std::lock_guard lock(g_m);
  for (auto it = g_born.begin(); it != g_born.end();) {
    if (it->second.frame >= from) {
      g_orphans[it->first] = it->second;
      ++g_n_orphaned;
      it = g_born.erase(it);
    } else {
      ++it;
    }
  }
}

void on_close() {
  if (!g_on.load()) return;
  {
    std::lock_guard lock(g_m);
    g_born.clear();
  }
  g_closed = true;
  report("test stops", 40);
  if (g_reporter) {
    WaitForSingleObject(g_reporter, 0);
    CloseHandle(g_reporter);
  }
  g_reporter = CreateThread(nullptr, 0, reporter, nullptr, 0, nullptr);
}

bool is_orphan(uintptr_t p) {
  if (!g_on.load()) return false;
  std::lock_guard lock(g_m);
  return g_orphans.count(p) != 0;
}

bool made_since(uintptr_t p, uint64_t frame) {
  if (!g_on.load() || !p) return false;
  alloc_track::Block b;
  if (!alloc_track::find(p, b)) return false;
  std::lock_guard lock(g_m);
  if (g_orphans.count(b.base)) return true;
  auto it = g_born.find(b.base);
  return it != g_born.end() && it->second.frame >= frame;
}

void log_stats() {
  if (!g_on.load()) return;
  size_t born, orph;
  {
    std::lock_guard lock(g_m);
    born = g_born.size();
    orph = g_orphans.size();
  }
  RB_LOG("[orphan] %llu blocks made in steps outside rolled-back heaps, %llu orphaned by loads (%zu still alive, %llu "
         "freed); %zu in loadable frames",
         (unsigned long long)g_n_made.load(), (unsigned long long)g_n_orphaned.load(), orph,
         (unsigned long long)g_n_freed_later.load(), born);
}
}  // namespace rb::orphans
