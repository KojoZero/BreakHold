#include "core/axis_map.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/alloc_track.h"

namespace rb::axis_map {
namespace {
// FUN_143a03ec0(mgr, player, flag): save fighter+0xa1 in mgr's map, then clear it.
constexpr uintptr_t kRvaTrackOff = 0x3a03ec0;
constexpr uint8_t kTrackOffPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10,
                                         0x44, 0x88, 0x44, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x40};
constexpr uintptr_t kOffMap = 0xb0;  // mgr: std::map {head node*, size}
constexpr size_t kNode = 0x20;       // MSVC _Tree_node: left, parent, right, color, isnil, key, value
constexpr size_t kMaxNodes = 16;
constexpr int kMaxMgrs = 4;

using TrackOff_t = void(__fastcall*)(uintptr_t mgr, uint8_t player, uint8_t flag);
TrackOff_t g_orig = nullptr;

using Node = std::array<uint8_t, kNode>;
struct Saved {
  uintptr_t mgr = 0;
  uintptr_t head = 0;
  uint64_t size = 0;
  Node head_bytes{};
  std::vector<std::pair<uintptr_t, Node>> nodes;
  bool valid = false;
};

std::mutex g_m;
uintptr_t g_mgrs[kMaxMgrs] = {};
int g_nmgrs = 0;
Saved g_saved[ring::kSlots][kMaxMgrs];  // per rollback-window slot, per manager
std::atomic<int> g_logged{0};
uint64_t g_loads = 0, g_changed = 0;

bool safe_read(void* dst, uintptr_t src, size_t n) {
  __try {
    std::memcpy(dst, reinterpret_cast<const void*>(src), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
bool safe_write(uintptr_t dst, const void* src, size_t n) {
  __try {
    std::memcpy(reinterpret_cast<void*>(dst), src, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Collects the tree's nodes below `n` (not the head). False if a read fails or it's too big.
bool walk(uintptr_t n, std::vector<std::pair<uintptr_t, Node>>& out) {
  Node b;
  if (!safe_read(b.data(), n, kNode)) return false;
  if (b[0x19]) return true;  // isnil: the head
  if (out.size() >= kMaxNodes) return false;
  out.push_back({n, b});
  uintptr_t l, r;
  std::memcpy(&l, b.data(), 8);
  std::memcpy(&r, b.data() + 0x10, 8);
  return walk(l, out) && walk(r, out);
}

bool capture(uintptr_t mgr, Saved& s) {
  s = Saved{};
  s.mgr = mgr;
  if (!safe_read(&s.head, mgr + kOffMap, 8) || !safe_read(&s.size, mgr + kOffMap + 8, 8) || !s.head) return false;
  if (!safe_read(s.head_bytes.data(), s.head, kNode)) return false;
  uintptr_t root;
  std::memcpy(&root, s.head_bytes.data() + 8, 8);
  // mgr+0xb8 isn't kept as an element count (0 with two entries): only the tree walk is checked.
  if (!walk(root, s.nodes)) return false;
  s.valid = true;
  return true;
}

void __fastcall hook_track_off(uintptr_t mgr, uint8_t player, uint8_t flag) {
  {
    std::lock_guard lock(g_m);
    bool known = false;
    for (int i = 0; i < g_nmgrs; ++i) known |= g_mgrs[i] == mgr;
    if (!known && g_nmgrs < kMaxMgrs) {
      g_mgrs[g_nmgrs++] = mgr;
      alloc_track::Block b;
      const bool tracked = alloc_track::try_find(mgr, b);
      RB_LOG("[axis] sequence manager 0x%llx registered (%s heap +0x%x block 0x%zx caller +0x%x)",
             static_cast<unsigned long long>(mgr), tracked ? "in" : "not in a tracked", tracked ? alloc_track::heap_offset(b.heap) : 0,
             tracked ? b.size : 0, tracked ? b.caller[0] : 0);
    }
  }
  if (g_logged.fetch_add(1) < 40) RB_LOG("[axis] tracking off: mgr 0x%llx player %u flag %u", static_cast<unsigned long long>(mgr), player, flag);
  g_orig(mgr, player, flag);
}
}  // namespace

bool install() {
  if (g_orig) return true;
  if (!build::supported() ||
      !build::prologue_matches(kRvaTrackOff, kTrackOffPrologue, sizeof(kTrackOffPrologue), "axis tracking off"))
    return false;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaTrackOff));
  const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_track_off), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(t) == MH_OK;
  RB_LOG("[axis] tracking-off hook %s", ok ? "ok" : "FAILED");
  return ok;
}

// mgr = heap +0x630 block 0xe0 (caller +0x2abcc67) + 0x10. A manager from an earlier stage or match
// may be freed and its memory reused: only live blocks of that shape are saved (and so restored).
bool live(uintptr_t mgr) {
  alloc_track::Block b;
  return alloc_track::try_find(mgr, b) && b.base + 0x10 == mgr && b.size == 0xe0 && b.caller[0] == 0x2abcc67;
}

void save() {
  std::lock_guard lock(g_m);
  Saved* saved = g_saved[ring::save_slot()];
  for (int i = 0; i < kMaxMgrs; ++i) saved[i] = Saved{};
  for (int i = 0; i < g_nmgrs; ++i) {
    if (!live(g_mgrs[i])) continue;
    if (!capture(g_mgrs[i], saved[i]) && g_logged.fetch_add(1) < 40) {
      const Saved& f = saved[i];
      uint64_t m[8] = {};
      safe_read(m, g_mgrs[i] + 0xa0, sizeof(m));
      uint64_t h[4] = {};
      std::memcpy(h, f.head_bytes.data(), sizeof(h));
      RB_LOG("[axis] save: map of mgr 0x%llx inconsistent: head 0x%llx size %llu, %zu nodes walked | head node %llx %llx %llx "
             "%llx | mgr+0xa0: %llx %llx %llx %llx %llx %llx %llx %llx",
             static_cast<unsigned long long>(g_mgrs[i]), static_cast<unsigned long long>(f.head),
             static_cast<unsigned long long>(f.size), f.nodes.size(), h[0], h[1], h[2], h[3], m[0], m[1], m[2], m[3], m[4],
             m[5], m[6], m[7]);
      for (const auto& [a, b] : f.nodes) {
        uint64_t q[4];
        std::memcpy(q, b.data(), sizeof(q));
        RB_LOG("[axis]   node 0x%llx: %llx %llx %llx %llx", static_cast<unsigned long long>(a), q[0], q[1], q[2], q[3]);
      }
    }
  }
}

void load() {
  std::lock_guard lock(g_m);
  ++g_loads;
  Saved* saved = g_saved[ring::load_slot()];
  for (int i = 0; i < g_nmgrs; ++i) {
    Saved& s = saved[i];
    if (!s.valid || !live(s.mgr)) continue;
    Saved now;
    const bool same = capture(s.mgr, now) && now.head == s.head && now.size == s.size && now.head_bytes == s.head_bytes &&
                      now.nodes == s.nodes;
    if (same) continue;
    uintptr_t head = 0;
    if (!safe_read(&head, s.mgr + kOffMap, 8) || head != s.head) {
      RB_LOG("[axis] load: mgr 0x%llx's map head moved; skipped", static_cast<unsigned long long>(s.mgr));
      continue;
    }
    for (const auto& [addr, bytes] : s.nodes) safe_write(addr, bytes.data(), kNode);
    safe_write(s.head, s.head_bytes.data(), kNode);
    safe_write(s.mgr + kOffMap + 8, &s.size, 8);
    ++g_changed;
    if (g_logged.fetch_add(1) < 40)
      RB_LOG("[axis] load puts mgr 0x%llx's map back: %llu -> %llu entries", static_cast<unsigned long long>(s.mgr),
             static_cast<unsigned long long>(now.valid ? now.nodes.size() : 0), static_cast<unsigned long long>(s.nodes.size()));
  }
}

void close() {
  std::lock_guard lock(g_m);
  for (auto& sl : g_saved)
    for (auto& s : sl) s = Saved{};
  // Managers are per stage/match: forget them; the hook registers the current one again.
  for (auto& m : g_mgrs) m = 0;
  g_nmgrs = 0;
  if (g_loads) RB_LOG("[axis] %llu loads, %llu put a map back", static_cast<unsigned long long>(g_loads),
                      static_cast<unsigned long long>(g_changed));
  g_loads = g_changed = 0;
  g_logged = 0;
}
}  // namespace rb::axis_map
