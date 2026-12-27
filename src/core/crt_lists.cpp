#include "core/crt_lists.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "core/build.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/alloc_track.h"

namespace rb::crt_lists {
namespace {
constexpr uintptr_t kRvaCtor = 0x28d5aa0;  // FUN_1428d5aa0(obj) -> obj
constexpr uint8_t kCtorPro[] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
                                0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x50};
constexpr uintptr_t kRvaVtable = 0x4d84bb8;
constexpr size_t kObjSize = 0x8b8;
constexpr size_t kOffList = 0x888, kOffListSize = 0x890;
constexpr size_t kNodeSize = 0x28;  // next, prev, shared_ptr {ptr, ctrl}, byte
constexpr size_t kMaxNodes = 256;
constexpr size_t kMaxBlock = 0x4000;  // control block / object copies

using Ctor_t = uintptr_t(__fastcall*)(uintptr_t);
Ctor_t g_orig_ctor = nullptr;

std::mutex g_m;
std::vector<uintptr_t> g_objs;  // registered by the constructor hook

struct Block {  // a CRT block's bytes
  uintptr_t addr = 0;
  std::vector<uint8_t> bytes;
};
struct Entry {
  uintptr_t node, ptr, ctrl;
};
struct ObjSnap {
  uintptr_t obj = 0;
  std::vector<uint8_t> bytes;  // the object
  uintptr_t head = 0;
  uint8_t head_bytes[kNodeSize] = {};
  std::vector<Entry> entries;
  std::vector<std::array<uint8_t, kNodeSize>> nodes;
  std::vector<Block> ctrls;  // distinct control blocks (whole CRT block when HeapSize knows it)
  std::vector<Block> objs;   // pointed-to objects outside their control block
};
struct Slot {
  uint64_t frame = ~0ull;
  std::vector<ObjSnap> objs;
};
Slot g_slots[ring::kSlots];
std::map<uintptr_t, std::vector<uintptr_t>> g_last_sig;  // per object: last logged list (for change logs)
std::atomic<uint64_t> g_saves{0}, g_loads{0}, g_restored_objs{0}, g_list_changes{0}, g_ref_adjust{0}, g_resurrected{0},
    g_skipped_dead{0};
std::atomic<int> g_logged{0};

uintptr_t __fastcall hook_ctor(uintptr_t obj) {
  const uintptr_t r = g_orig_ctor(obj);
  std::lock_guard lock(g_m);
  if (std::find(g_objs.begin(), g_objs.end(), obj) == g_objs.end()) {
    g_objs.push_back(obj);
    if (g_logged.fetch_add(1) < 40) RB_LOG("[lists] sequence object %llx made (%zu known)", (unsigned long long)obj, g_objs.size());
  }
  return r;
}

bool read_bytes(uintptr_t a, void* out, size_t n) {
  __try {
    std::memcpy(out, reinterpret_cast<const void*>(a), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
bool write_bytes(uintptr_t a, const void* in, size_t n) {
  __try {
    std::memcpy(reinterpret_cast<void*>(a), in, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Size of the block starting at p (0 if we can't tell). A game heap block: from the tracker. Otherwise only a
// block the process heap validates: HeapSize on anything else (an interior pointer, another heap's block) is a
// heap-corruption fail-fast (0xc0000374) that no __try catches (2026-12-16, first save of the first build).
size_t crt_size(uintptr_t p) {
  if (!p) return 0;
  alloc_track::Block b;
  if (alloc_track::find(p, b)) return b.base == p && b.size <= kMaxBlock ? b.size : 0;
  const HANDLE heap = GetProcessHeap();
  if (!HeapValidate(heap, 0, reinterpret_cast<LPCVOID>(p))) return 0;
  const SIZE_T s = HeapSize(heap, 0, reinterpret_cast<LPCVOID>(p));
  return s == static_cast<SIZE_T>(-1) || s > kMaxBlock ? 0 : s;
}

bool alive(uintptr_t obj) {
  uintptr_t vt = 0;
  return read_bytes(obj, &vt, 8) && vt == mem::rva(kRvaVtable);
}

bool snap(uintptr_t obj, ObjSnap& s) {
  s.obj = obj;
  s.bytes.resize(kObjSize);
  if (!read_bytes(obj, s.bytes.data(), kObjSize)) return false;
  std::memcpy(&s.head, s.bytes.data() + kOffList, 8);
  uint64_t size = 0;
  std::memcpy(&size, s.bytes.data() + kOffListSize, 8);
  if (!s.head || size > kMaxNodes || !read_bytes(s.head, s.head_bytes, kNodeSize)) return s.head == 0;
  uintptr_t n = 0;
  std::memcpy(&n, s.head_bytes, 8);
  for (size_t i = 0; n && n != s.head && i < kMaxNodes; ++i) {
    std::array<uint8_t, kNodeSize> nb;
    if (!read_bytes(n, nb.data(), kNodeSize)) break;
    Entry e{n, 0, 0};
    std::memcpy(&e.ptr, nb.data() + 0x10, 8);
    std::memcpy(&e.ctrl, nb.data() + 0x18, 8);
    s.entries.push_back(e);
    s.nodes.push_back(nb);
    if (e.ctrl && std::none_of(s.ctrls.begin(), s.ctrls.end(), [&](const Block& b) { return b.addr == e.ctrl; })) {
      Block b;
      b.addr = e.ctrl;
      const size_t cs = crt_size(e.ctrl);
      b.bytes.resize(cs ? cs : 16);  // at least vtable + uses + weaks
      if (read_bytes(e.ctrl, b.bytes.data(), b.bytes.size())) s.ctrls.push_back(std::move(b));
      // The object, when it isn't inside its control block (make_shared puts it there).
      if (e.ptr && !(cs && e.ptr >= e.ctrl && e.ptr < e.ctrl + cs)) {
        Block o;
        o.addr = e.ptr;
        const size_t os = crt_size(e.ptr);
        if (os) {
          o.bytes.resize(os);
          if (read_bytes(e.ptr, o.bytes.data(), os)) s.objs.push_back(std::move(o));
        }
      }
    }
    std::memcpy(&n, nb.data(), 8);
  }
  return true;
}

int32_t uses_of(uintptr_t ctrl) {
  int32_t u = 0;
  read_bytes(ctrl + 8, &u, 4);
  return u;
}

void log_list(const char* why, const ObjSnap& s) {
  std::vector<uintptr_t> sig;
  for (const Entry& e : s.entries) sig.push_back(e.ptr);
  auto& last = g_last_sig[s.obj];
  if (sig == last) return;
  last = sig;
  ++g_list_changes;
  if (g_logged.fetch_add(1) >= 120) return;
  char buf[512];
  int len = 0;
  for (size_t i = 0; i < s.entries.size() && len < 440; ++i) {
    const Entry& e = s.entries[i];
    uint8_t flag = s.nodes[i][0x20];
    len += sprintf_s(buf + len, sizeof(buf) - len, " [%llx ctrl %llx uses %d b%u]", (unsigned long long)e.ptr,
                     (unsigned long long)e.ctrl, e.ctrl ? uses_of(e.ctrl) : 0, flag);
  }
  buf[len] = 0;
  RB_LOG("[lists] %s, frame %llu: object %llx list %zu entries:%s", why, (unsigned long long)ring::latest(),
         (unsigned long long)s.obj, s.entries.size(), buf);
}

void restore(const ObjSnap& s) {
  // The list's references now (before the bytes go back), per control block.
  std::map<uintptr_t, int> now_refs, saved_refs;
  {
    ObjSnap cur;
    if (alive(s.obj) && snap(s.obj, cur))
      for (const Entry& e : cur.entries)
        if (e.ctrl) ++now_refs[e.ctrl];
  }
  for (const Entry& e : s.entries)
    if (e.ctrl) ++saved_refs[e.ctrl];
  // Control blocks: one destroyed since the save (uses 0) comes back whole; otherwise only the count
  // changes by the list's references the load brings back (+) or drops (-).
  for (const Block& b : s.ctrls) {
    const int32_t u = uses_of(b.addr);
    if (u <= 0) {
      write_bytes(b.addr, b.bytes.data(), b.bytes.size());
      for (const Block& o : s.objs) {
        // its separate object, if any
        for (const Entry& e : s.entries)
          if (e.ctrl == b.addr && e.ptr == o.addr) write_bytes(o.addr, o.bytes.data(), o.bytes.size());
      }
      ++g_resurrected;
      continue;
    }
    const int delta = saved_refs[b.addr] - now_refs[b.addr];
    if (delta) {
      InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(b.addr + 8), delta);
      ++g_ref_adjust;
    }
  }
  // Blocks only the current list holds: the load drops the list's reference.
  for (const auto& [ctrl, n] : now_refs) {
    if (saved_refs.count(ctrl)) continue;
    // Not released through the game (its destructor would run on our thread): count only, and only if
    // others still hold it.
    if (uses_of(ctrl) > n) {
      InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(ctrl + 8), -n);
      ++g_ref_adjust;
    }
  }
  // Nodes, head, object.
  for (size_t i = 0; i < s.entries.size(); ++i) write_bytes(s.entries[i].node, s.nodes[i].data(), kNodeSize);
  if (s.head) write_bytes(s.head, s.head_bytes, kNodeSize);
  write_bytes(s.obj, s.bytes.data(), kObjSize);
  ++g_restored_objs;
}
}  // namespace

bool install() {
  if (!build::prologue_matches(kRvaCtor, kCtorPro, sizeof(kCtorPro), "sequence object constructor")) return false;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaCtor));
  const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_ctor), reinterpret_cast<void**>(&g_orig_ctor)) == MH_OK &&
                  rb::hooking::enable(t) == MH_OK;
  RB_LOG("[lists] sequence object constructor hook %s", ok ? "ok" : "FAILED");
  return ok;
}

void save() {
  std::lock_guard lock(g_m);
  Slot& sl = g_slots[ring::save_slot()];
  sl.frame = ring::latest();
  sl.objs.clear();
  // Objects whose vtable is gone were destroyed (and not held): forget them.
  g_objs.erase(std::remove_if(g_objs.begin(), g_objs.end(), [](uintptr_t o) { return !alive(o); }), g_objs.end());
  for (uintptr_t o : g_objs) {
    ObjSnap s;
    if (!snap(o, s)) continue;
    log_list("save", s);
    sl.objs.push_back(std::move(s));
  }
  ++g_saves;
}

void load() {
  std::lock_guard lock(g_m);
  const Slot& sl = g_slots[ring::load_slot()];
  if (sl.frame != ring::loading()) return;
  for (const ObjSnap& s : sl.objs) {
    // Also when pass A destroyed it: its free in the step was held by aux_heap's +0x190 hold, which has
    // given the block back by now (its vtable is gone until these bytes go back).
    restore(s);
    if (std::find(g_objs.begin(), g_objs.end(), s.obj) == g_objs.end()) g_objs.push_back(s.obj);
    ObjSnap now;
    if (snap(s.obj, now)) log_list("load", now);
  }
  ++g_loads;
}

void close() {
  std::lock_guard lock(g_m);
  for (Slot& s : g_slots) {
    s.frame = ~0ull;
    s.objs.clear();
  }
  g_last_sig.clear();
}

void log_stats() {
  size_t n;
  {
    std::lock_guard lock(g_m);
    n = g_objs.size();
  }
  RB_LOG("[lists] %zu sequence objects; %llu saves, %llu loads, %llu objects put back, %llu list changes seen, %llu "
         "reference counts adjusted, %llu control blocks brought back whole",
         n, (unsigned long long)g_saves.load(), (unsigned long long)g_loads.load(), (unsigned long long)g_restored_objs.load(),
         (unsigned long long)g_list_changes.load(), (unsigned long long)g_ref_adjust.load(),
         (unsigned long long)g_resurrected.load());
}
}  // namespace rb::crt_lists
