#include "core/link_guard.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/diagnostics.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/orphans.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/alloc_track.h"

namespace rb::link_guard {
namespace {
constexpr uintptr_t kRva = 0x21cd800;
constexpr uint8_t kPrologue[15] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55,
                                   0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
using Fn_t = void(__fastcall*)(uintptr_t, uintptr_t);
Fn_t g_orig = nullptr;
bool g_on = false;
std::atomic<char> g_phase{'-'};
uintptr_t g_lo = 0, g_hi = 0;  // exe image
std::atomic<uint64_t> g_calls{0}, g_entries{0}, g_bad{0}, g_logged{0}, g_faults{0};

template <class T>
bool rd(uintptr_t p, T& out) {
  __try {
    std::memcpy(&out, reinterpret_cast<const void*>(p), sizeof(T));
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// The game's lookup (FUN_1421d9060), read-only: the unordered_map<int, V*> at p1+0x38 (list head), +0x48 (buckets:
// pairs of first/last node), +0x60 (mask), FNV-1a over the key's 4 bytes; node: next +0, key +0x10, value +0x18.
// A key that isn't there is looked up in the entry tree itself (FUN_1421d9140): the index-th entry whose group
// (+0x20) is the key, value at +0x28. FUN_1421d92a0 then returns *(*(V + 0x20) + 0x10).
// Until 2026-12-20 the second part was taken for an insert and skipped, so dead objects found that way weren't seen.
enum class Found { kNone, kObject, kBad };  // kBad: the game would read through a bad pointer

Found from_value(uintptr_t at, uintptr_t& o) {
  uintptr_t v = 0, p = 0;
  if (!rd(at, v) || !v || !rd(v + 0x20, p)) return Found::kBad;
  if (!p) return Found::kNone;
  if (!rd(p + 0x10, o)) return Found::kBad;
  return o ? Found::kObject : Found::kNone;
}

bool next_node(uintptr_t& n);

Found lookup(uintptr_t p1, uint32_t key, uint64_t index, uintptr_t& o) {
  o = 0;
  uintptr_t head = 0, buckets = 0, mask = 0;
  if (!rd(p1 + 0x38, head) || !rd(p1 + 0x48, buckets) || !rd(p1 + 0x60, mask) || !buckets) return Found::kNone;
  uint64_t h = 0xcbf29ce484222325ull;
  for (int i = 0; i < 4; ++i) h = (h ^ ((key >> (8 * i)) & 0xff)) * 0x100000001b3ull;
  const uintptr_t b = buckets + (h & mask) * 0x10;
  uintptr_t first = 0, last = 0, stop = 0;
  if (!rd(b, first) || !rd(b + 8, last)) return Found::kNone;
  if (first != head) {
    if (!rd(last, stop)) return Found::kNone;
    uintptr_t n = first;
    for (int guard = 0; n != stop && n != head && guard < 4096; ++guard) {
      uint32_t k = 0;
      if (!rd(n + 0x10, k)) return Found::kNone;
      if (k == key) return from_value(n + 0x18, o);
      if (!rd(n, n)) return Found::kNone;
    }
  }
  // The tree: first entry of the group, then `index` further.
  uintptr_t end = 0, x = 0;
  if (!rd(p1 + 0x70, end) || !end || !rd(end + 8, x)) return Found::kNone;
  uintptr_t n = end;
  for (int guard = 0; guard < 128; ++guard) {
    uint8_t nil = 1;
    uint32_t g = 0;
    if (!rd(x + 0x19, nil)) return Found::kNone;
    if (nil) break;
    if (!rd(x + 0x20, g)) return Found::kNone;
    if (g >= key) n = x;
    if (!rd(x + (g < key ? 0x10 : 0), x)) return Found::kNone;
  }
  for (uint64_t i = 0; n != end && i < 4096; ++i) {
    uint32_t g = 0;
    if (!rd(n + 0x20, g) || g != key) return Found::kNone;
    if (i == index) return from_value(n + 0x28, o);
    if (!next_node(n)) return Found::kNone;
  }
  return Found::kNone;
}

bool alive(uintptr_t o) {
  uintptr_t vt = 0, fn = 0;
  return rd(o + 0x18, vt) && vt >= g_lo && vt < g_hi && rd(vt + 0x10, fn) && fn >= g_lo && fn < g_hi;
}

void describe(char* out, size_t cap, const char* what, uintptr_t p) {
  alloc_track::Block b;
  if (p && alloc_track::find(p, b))
    sprintf_s(out, cap, "%s %llx: block %llx +0x%llx size 0x%zx heap %llx tag %x callers +0x%x +0x%x +0x%x%s", what,
              (unsigned long long)p, (unsigned long long)b.base, (unsigned long long)(p - b.base), b.size,
              (unsigned long long)b.heap, b.tag, b.caller[0], b.caller[1], b.caller[2],
              orphans::made_since(p, ring::oldest()) ? " (made in the window)" : "");
  else
    sprintf_s(out, cap, "%s %llx: no live tracked block (%s)", what, (unsigned long long)p, diag::addr_note(p));
}

void log_bad(uintptr_t p1, uintptr_t node, uint32_t id, uint32_t group, uintptr_t o1, uintptr_t o2, bool bad1) {
  if (g_logged.fetch_add(1) >= 200) return;
  const uintptr_t o = bad1 ? o1 : o2;
  uint64_t raw[8] = {};
  for (int i = 0; i < 8; ++i) rd(o + i * 8, raw[i]);
  char d1[320], d2[320], d3[320];
  describe(d1, sizeof d1, "owner", p1);
  describe(d2, sizeof d2, "entry", node);
  describe(d3, sizeof d3, bad1 ? "object (entry id)" : "object (group id)", o);
  RB_LOG("[link] DEAD object in a link entry, %s object, pass %c%s, frame %llu: id %u group %u, objects %llx %llx | "
         "%s | %s | %s | object words %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx; entry hidden "
         "for this call",
         bad1 ? "first" : "second", g_phase.load(), sync_test::in_step() ? " (in a test step)" : "",
         (unsigned long long)ring::latest(), id, group, (unsigned long long)o1, (unsigned long long)o2, d1, d2, d3,
         (unsigned long long)raw[0], (unsigned long long)raw[1], (unsigned long long)raw[2], (unsigned long long)raw[3],
         (unsigned long long)raw[4], (unsigned long long)raw[5], (unsigned long long)raw[6], (unsigned long long)raw[7]);
  diag::log_stack("[link] call stack", 0);
}

// In-order successor in the MSVC map (false: unreadable).
bool next_node(uintptr_t& n) {
  uintptr_t r = 0;
  uint8_t nil = 1;
  if (!rd(n + 0x10, r) || !rd(r + 0x19, nil)) return false;
  if (!nil) {
    n = r;
    uintptr_t l = 0;
    while (rd(n, l) && rd(l + 0x19, nil) && !nil) n = l;
    return true;
  }
  uintptr_t p = 0, pr = 0;
  for (;;) {
    if (!rd(n + 8, p) || !rd(p + 0x19, nil)) return false;
    if (nil || !rd(p + 0x10, pr) || pr != n) break;
    n = p;
  }
  n = p;
  return true;
}

// Walks the tree in order (MSVC map: left +0, parent +8, right +0x10, isnil +0x19, value +0x20);
// entry: group +0x20, id +0x58. Returns the entries hidden (their id set to 0).
void check(uintptr_t p1, std::vector<uintptr_t>& hidden) {
  uintptr_t head = 0, n = 0;
  if (!rd(p1 + 0x70, head) || !head || !rd(head, n)) return;
  uint32_t prev_group = 0;
  int64_t index = 0;  // of the entry in its group, counted the way the game does
  for (int guard = 0; n && n != head && guard < 4096; ++guard) {
    ++g_entries;
    uint32_t id = 0, group = 0;
    if (!rd(n + 0x58, id) || !rd(n + 0x20, group)) {
      ++g_faults;
      return;
    }
    index = group == prev_group ? index + 1 : 0;
    prev_group = group;
    if (id) {
      int32_t id_index = 0;
      rd(n + 0x5c, id_index);
      uintptr_t o1 = 0, o2 = 0;
      const Found f1 = lookup(p1, id, static_cast<uint64_t>(static_cast<int64_t>(id_index)), o1);
      const Found f2 = f1 == Found::kObject ? lookup(p1, group, static_cast<uint64_t>(index), o2) : Found::kNone;
      const bool bad1 = f1 == Found::kBad || (f1 == Found::kObject && !alive(o1));
      const bool bad2 = f2 == Found::kBad || (f2 == Found::kObject && !alive(o2));
      if (bad1 || bad2) {
        ++g_bad;
        log_bad(p1, n, id, group, o1, o2, bad1);
        *reinterpret_cast<uint32_t*>(n + 0x58) = 0;
        hidden.push_back(n);
        hidden.push_back(id);
      }
    }
    if (!next_node(n)) {
      ++g_faults;
      return;
    }
  }
}

void __fastcall hook(uintptr_t p1, uintptr_t p2) {
  ++g_calls;
  std::vector<uintptr_t> hidden;
  check(p1, hidden);
  g_orig(p1, p2);
  for (size_t i = 0; i + 1 < hidden.size(); i += 2) {
    uint32_t now = 1;
    // Put the id back unless the call rewrote the entry (or freed it: then leave it alone).
    if (rd(hidden[i] + 0x58, now) && now == 0) *reinterpret_cast<uint32_t*>(hidden[i] + 0x58) = static_cast<uint32_t>(hidden[i + 1]);
  }
}
}  // namespace

void install() {
  g_on = config::get_int(L"debug", L"link_guard", 1) != 0;
  if (!g_on || !build::supported()) return;
  const auto base = mem::image_base();
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  g_lo = base;
  g_hi = base + nt->OptionalHeader.SizeOfImage;
  bool ok = build::prologue_matches(kRva, kPrologue, sizeof(kPrologue), "link entry update");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRva));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  g_on = ok;
  RB_LOG("[link] link entry update hook %s", ok ? "ok" : "FAILED");
}

void set_phase(char p) { g_phase = p; }

void log_stats() {
  if (!g_on) return;
  RB_LOG("[link] %llu calls, %llu entries checked, %llu with a dead object (hidden for that call), %llu read faults",
         (unsigned long long)g_calls.load(), (unsigned long long)g_entries.load(), (unsigned long long)g_bad.load(),
         (unsigned long long)g_faults.load());
}
}  // namespace rb::link_guard
