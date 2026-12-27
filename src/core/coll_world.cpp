#include "core/coll_world.h"

#include <windows.h>

#include <atomic>
#include <map>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <MinHook.h>

#include "core/hooking.h"

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/page_cow.h"
#include "core/perf.h"
#include "core/sync_test.h"
#include "hooks/alloc_track.h"

namespace rb::coll_world {
namespace {
constexpr uintptr_t kRvaAdd = 0x10897f0;     // bool (world, body, flag)
constexpr uintptr_t kRvaRemove = 0x1089aa0;  // void (world, body)
constexpr uint8_t kAddPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
                                    0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57};
constexpr uint8_t kRemovePrologue[] = {0x40, 0x55, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57,
                                       0x48, 0x8D, 0x6C, 0x24, 0xC1, 0x48, 0x81, 0xEC};

constexpr uintptr_t kRvaAreaObjOff = 0x39b7e60;  // void (area object): remove its bodies, clear +0x91
constexpr uint8_t kOffPrologue[] = {0x40, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF1};
// Physics object removal from its scene (scene+0x3e0 world): removes obj+0x20 (body), runs the object's
// destructor (vtbl+0x20) and frees it through scene+0x3f8. Miyabi: pass B called it with a null body.
constexpr uintptr_t kRvaPhysRemove = 0x15634e0;
constexpr uint8_t kPhysRemovePrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89,
                                           0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x49};
using PhysRemoveFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t);
PhysRemoveFn g_phys_remove = nullptr;
std::atomic<int> g_phys_logged{0};
using OffFn = void(__fastcall*)(uintptr_t);
OffFn g_off = nullptr;
std::atomic<int> g_off_logged{0};
using AddFn = bool(__fastcall*)(uintptr_t, uintptr_t, char);
using RemoveFn = void(__fastcall*)(uintptr_t, uintptr_t);
AddFn g_add = nullptr;
RemoveFn g_remove = nullptr;
std::atomic<char> g_phase{'-'};
std::atomic<bool> g_net{false};  // the loopback rollback saves every frame: attach/detach journaled in all of them
std::atomic<uint64_t> g_adds[3], g_removes[3], g_null_world{0};
std::atomic<int> g_logged{0};

// Rigid-body attach/detach on collision objects (0x400, ctor +0x30105d0, built by the asset loader
// +0x9a0770 in the general heap +0x1470, which isn't rolled back). Both run from the physics command list
// +0x2ef7000. Attach (+0x3048fa0) creates the body in the physics heap (+0x1b30, page_cow) if obj+0x2a8 is
// null and stores it there; detach (+0x301e620) removes it and nulls +0x2a8. Chinese Festival stage
// transition: pass A attached the new area's bodies, the load freed them but left +0x2a8, pass B skipped
// the attach and the collision jobs crashed on the dead body (+0x3035a7f, [[obj+0x2a8]+8] null).
// Fix: pass A's first touch of an object outside the rolled-back heaps saves the fields these write;
// the load puts them back.
constexpr uintptr_t kRvaAttach = 0x3048fa0;  // void (obj, scene, ctx, ...)
constexpr uint8_t kAttachPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57,
                                       0x48, 0x83, 0xEC, 0x60, 0x81, 0xA1, 0xB8, 0x02, 0x00, 0x00};
constexpr uintptr_t kRvaDetach = 0x301e620;  // void (obj, scene, ctx)
constexpr uint8_t kDetachPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20,
                                       0x81, 0xA1, 0xB8, 0x02, 0x00, 0x00};
using BodyFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
BodyFn g_attach = nullptr, g_detach = nullptr;
struct BodySaved {
  uintptr_t obj;
  uint32_t f40, f78, f2b8;
  uint64_t f150, f2a8;
};
std::mutex g_body_mutex;
// Per rollback-window slot: the fields as of that frame's save, for objects first touched in the steps after it.
std::vector<BodySaved> g_body_saved[ring::kSlots];
uint64_t g_body_frame[ring::kSlots] = {};  // the save each journal belongs to (a skipped frame number has none)
std::atomic<uint64_t> g_body_calls[2][3], g_body_journaled{0}, g_body_restored{0}, g_body_gone{0};
std::atomic<int> g_body_logged{0};

// Per-cycle record of adds/removes in each pass, compared when the next cycle starts (pass A of the
// next cycle): calls only one pass made are logged. Pass B's state is the one play continues from, so
// a body only B removed stays gone (Miyabi: the falling character goes through the floor).
struct Ev {
  char kind;  // 'a' add, 'r' remove
  bool in_step;
  uintptr_t world, body;
  unsigned long tid;
  std::string stack;
};
std::mutex g_ev_mutex;
std::vector<Ev> g_ev[2];
uint64_t g_cycle = 0;
int g_diff_logged = 0;

std::string short_stack() {
  void* frames[12] = {};
  const USHORT n = RtlCaptureStackBackTrace(2, 12, frames, nullptr);
  std::string out;
  const uintptr_t img = mem::image_base();
  char buf[24];
  for (USHORT k = 0; k < n; ++k) {
    const uintptr_t x = reinterpret_cast<uintptr_t>(frames[k]);
    if (x > img && x < img + 0x9000000) {
      sprintf_s(buf, " +0x%llx", (unsigned long long)(x - img));
      out += buf;
    }
  }
  return out;
}

void record(char kind, uintptr_t world, uintptr_t body) {
  const char p = g_phase.load();
  if (p != 'A' && p != 'B') return;
  Ev e{kind, sync_test::in_step(), world, body, GetCurrentThreadId(), short_stack()};
  std::lock_guard lock(g_ev_mutex);
  auto& v = g_ev[p == 'A' ? 0 : 1];
  if (v.size() < 4096) v.push_back(std::move(e));
}

// Called when pass A of a new cycle starts: compares the last cycle's A and B records.
void compare_cycle() {
  std::lock_guard lock(g_ev_mutex);
  ++g_cycle;
  auto& a = g_ev[0];
  auto& b = g_ev[1];
  if (a.empty() && b.empty()) return;
  std::vector<bool> used(b.size(), false);
  std::vector<const Ev*> only_a, only_b;
  for (const Ev& x : a) {
    bool found = false;
    for (size_t i = 0; i < b.size() && !found; ++i)
      if (!used[i] && b[i].kind == x.kind && b[i].world == x.world && b[i].body == x.body) used[i] = found = true;
    if (!found) only_a.push_back(&x);
  }
  for (size_t i = 0; i < b.size(); ++i)
    if (!used[i]) only_b.push_back(&b[i]);
  if ((!only_a.empty() || !only_b.empty()) && g_diff_logged < 120) {
    RB_LOG("[coll] cycle %llu: A %zu calls, B %zu calls; only in A %zu, only in B %zu", (unsigned long long)g_cycle,
           a.size(), b.size(), only_a.size(), only_b.size());
    auto dump = [](const char* tag, const std::vector<const Ev*>& v) {
      for (const Ev* e : v) {
        if (g_diff_logged++ >= 120) return;
        RB_LOG("[coll]   only in %s: %s world %llx body %llx, thread %lu, %s |%s", tag,
               e->kind == 'a' ? "add   " : "remove", (unsigned long long)e->world,
               (unsigned long long)e->body, e->tid, e->in_step ? "in the step" : "outside the step", e->stack.c_str());
      }
    };
    dump("A", only_a);
    dump("B", only_b);
  }
  a.clear();
  b.clear();
}

int phase_index() {
  const char p = g_phase.load();
  return p == 'A' ? 0 : p == 'B' ? 1 : 2;
}

void where(uintptr_t p, char* out, size_t cap) {
  if (!p) {
    sprintf_s(out, cap, "null");
    return;
  }
  uintptr_t base = 0, end = 0, wrapper = 0;
  if (battle_heap::region(base, end, wrapper) && p >= base && p < end) {
    sprintf_s(out, cap, "%llx (battle heap)", (unsigned long long)p);
    return;
  }
  const uintptr_t img = mem::image_base();
  if (p >= img && p < img + 0x9000000) {
    sprintf_s(out, cap, "%llx (exe +0x%llx)", (unsigned long long)p, (unsigned long long)(p - img));
    return;
  }
  if (page_cow::contains(p)) {
    sprintf_s(out, cap, "%llx (page_cow heap)", (unsigned long long)p);
    return;
  }
  alloc_track::Block b;
  if (alloc_track::try_find(p, b))
    sprintf_s(out, cap, "%llx (heap +0x%x block +0x%llx of 0x%zx, caller +0x%x)", (unsigned long long)p,
              alloc_track::heap_offset(b.heap), (unsigned long long)(p - b.base), b.size, b.caller[0]);
  else
    sprintf_s(out, cap, "%llx (untracked)", (unsigned long long)p);
}

void log_call(const char* what, uintptr_t world, uintptr_t body) {
  if (g_phase.load() == '-' || g_logged.fetch_add(1) >= 80) return;
  char w[120], b[120];
  where(world, w, sizeof(w));
  where(body, b, sizeof(b));
  void* frames[8] = {};
  const USHORT n = RtlCaptureStackBackTrace(2, 8, frames, nullptr);
  char st[120];
  int len = 0;
  st[0] = 0;
  const uintptr_t img = mem::image_base();
  for (USHORT k = 0; k < n && len < 100; ++k) {
    const uintptr_t x = reinterpret_cast<uintptr_t>(frames[k]);
    if (x > img && x < img + 0x9000000) len += sprintf_s(st + len, sizeof(st) - len, " +0x%llx", (unsigned long long)(x - img));
  }
  const uint64_t count = world ? *reinterpret_cast<const uint64_t*>(world + 0x50) : 0;
  RB_LOG("[coll] %s phase %c: world %s (%llu bodies), body %s (refs %d, world %llx, index %lld) |%s", what, g_phase.load(), w,
         (unsigned long long)count, b, body ? *reinterpret_cast<const int*>(body + 8) : 0,
         body ? (unsigned long long)*reinterpret_cast<const uint64_t*>(body + 0x68) : 0ull,
         body ? (long long)*reinterpret_cast<const int64_t*>(body + 0x70) : 0ll, st);
}

bool __fastcall hook_add(uintptr_t world, uintptr_t body, char flag) {
  ++g_adds[phase_index()];
  record('a', world, body);
  log_call("add   ", world, body);
  return g_add(world, body, flag);
}

std::atomic<int> g_plain_logged{0};
void __fastcall hook_remove(uintptr_t world, uintptr_t body) {
  ++g_removes[phase_index()];
  // Plain play (no sync test): compact log to compare with the sync passes (Miyabi fall).
  // The area change's bulk removes (area objects off +0x39b7ebf, area objects destroyed +0x29861cb) are
  // left out: they match the sync passes and used the whole budget.
  if (g_phase.load() == '-' && g_plain_logged.load() < 200) {
    const std::string st = short_stack();
    if (st.rfind(" +0x39b7ebf", 0) != 0 && st.rfind(" +0x29861cb", 0) != 0 && g_plain_logged.fetch_add(1) < 200)
      RB_LOG("[coll] plain remove: world %llx body %llx, thread %lu |%s", (unsigned long long)world,
             (unsigned long long)body, GetCurrentThreadId(), st.c_str());
  }
  record('r', world, body);
  log_call("remove", world, body);
  if (!world) {  // the A.P.O. replay crash: skip instead of reading world+0x40
    if (g_null_world++ < 8) RB_LOG("[coll] remove with a null world (body %llx) skipped", (unsigned long long)body);
    return;
  }
  g_remove(world, body);
}

void __fastcall hook_off(uintptr_t obj) {
  if (g_phase.load() != '-' && obj && *reinterpret_cast<const uint8_t*>(obj + 0x91) && g_off_logged.fetch_add(1) < 24) {
    const size_t vo = *reinterpret_cast<const uint8_t*>(obj + 0x95) ? 0x58 : 0x40;
    const uintptr_t vb = *reinterpret_cast<const uintptr_t*>(obj + vo), ve = *reinterpret_cast<const uintptr_t*>(obj + vo + 8);
    char o[120], v[120];
    where(obj, o, sizeof(o));
    where(vb, v, sizeof(v));
    char pairs[600];
    int len = 0;
    pairs[0] = 0;
    for (uintptr_t it = vb; it && it < ve && it < vb + 3 * 8 && len < 500; it += 8) {
      const uintptr_t pr = *reinterpret_cast<const uintptr_t*>(it);
      char w[120];
      where(pr, w, sizeof(w));
      len += sprintf_s(pairs + len, sizeof(pairs) - len, " | pair %s = {%llx, %llx}", w,
                       pr ? (unsigned long long)*reinterpret_cast<const uint64_t*>(pr) : 0ull,
                       pr ? (unsigned long long)*reinterpret_cast<const uint64_t*>(pr + 8) : 0ull);
    }
    RB_LOG("[coll] area object off, phase %c: obj %s, list %s (%llu pairs)%s", g_phase.load(), o, v,
           (unsigned long long)((ve - vb) / 8), pairs);
  }
  g_off(obj);
}

uintptr_t __fastcall hook_phys_remove(uintptr_t scene, uintptr_t out, uintptr_t obj) {
  if (g_phase.load() != '-' && obj && g_phys_logged.fetch_add(1) < 60) {
    char o[160], b[160], w[160];
    where(obj, o, sizeof(o));
    const auto* q = reinterpret_cast<const uintptr_t*>(obj);
    where(q[4], b, sizeof(b));
    where(*reinterpret_cast<const uintptr_t*>(scene + 0x3e0), w, sizeof(w));
    const uintptr_t img = mem::image_base();
    RB_LOG("[coll] physics object remove, phase %c, %s: obj %s vtbl +0x%llx | body (+0x20) %s | +0xf0 %llx +0x100 %llx "
           "+0x110 %llx | world %s",
           g_phase.load(), sync_test::in_step() ? "in the step" : "outside the step", o,
           (unsigned long long)(q[0] > img ? q[0] - img : q[0]), b, (unsigned long long)q[0x1e], (unsigned long long)q[0x20],
           (unsigned long long)q[0x22], w);
  }
  return g_phys_remove(scene, out, obj);
}

bool rolled_back(uintptr_t p) {
  uintptr_t base = 0, end = 0, wrapper = 0;
  if (battle_heap::region(base, end, wrapper) && p >= base && p < end) return true;
  return page_cow::restores(p);
}

void body_touch(int which, uintptr_t obj) {
  const int pi = phase_index();
  ++g_body_calls[which][pi];
  if (!obj) return;
  const auto* q = reinterpret_cast<const uint8_t*>(obj);
  const uint64_t body = *reinterpret_cast<const uint64_t*>(q + 0x2a8);
  if (pi != 2 && g_body_logged.fetch_add(1) < 60) {
    char o[160];
    where(obj, o, sizeof(o));
    RB_LOG("[coll] body %s phase %c, %s, thread %lu: obj %s, +0x2a8 %llx |%s", which ? "detach" : "attach",
           g_phase.load(), sync_test::in_step() ? "in the step" : "outside the step", GetCurrentThreadId(), o,
           (unsigned long long)body, short_stack().c_str());
  }
  if ((pi != 0 && !g_net.load()) || rolled_back(obj) || sync_test::born_in_cycle(obj)) return;
  std::lock_guard lock(g_body_mutex);
  std::vector<BodySaved>& journal = g_body_saved[ring::save_slot()];
  for (const BodySaved& s : journal)
    if (s.obj == obj) return;
  journal.push_back({obj, *reinterpret_cast<const uint32_t*>(q + 0x40), *reinterpret_cast<const uint32_t*>(q + 0x78),
                          *reinterpret_cast<const uint32_t*>(q + 0x2b8), *reinterpret_cast<const uint64_t*>(q + 0x150),
                          body});
  ++g_body_journaled;
}

void __fastcall hook_attach(uintptr_t obj, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  body_touch(0, obj);
  g_attach(obj, a2, a3, a4, a5, a6);
}

void __fastcall hook_detach(uintptr_t obj, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  body_touch(1, obj);
  g_detach(obj, a2, a3, a4, a5, a6);
}

// At the load: put back what pass A's attach/detach changed. An object freed since (its asset unloaded)
// is left alone.
// Loading frame j from latest k: journals k, k-1, ..., j newest first, so an object touched in several of
// those frames ends with its state at the oldest one.
void body_restore_one(std::vector<BodySaved>& journal) {
  for (const BodySaved& s : journal) {
    alloc_track::Block b;
    if (!alloc_track::try_find(s.obj, b) || b.base != s.obj) {
      ++g_body_gone;
      continue;
    }
    auto* q = reinterpret_cast<uint8_t*>(s.obj);
    if (*reinterpret_cast<uint64_t*>(q + 0x2a8) != s.f2a8 && g_body_logged.fetch_add(1) < 60)
      RB_LOG("[coll] load: obj %llx +0x2a8 %llx -> %llx (pass A's attach/detach undone)", (unsigned long long)s.obj,
             (unsigned long long)*reinterpret_cast<uint64_t*>(q + 0x2a8), (unsigned long long)s.f2a8);
    *reinterpret_cast<uint32_t*>(q + 0x40) = s.f40;
    *reinterpret_cast<uint32_t*>(q + 0x78) = s.f78;
    *reinterpret_cast<uint32_t*>(q + 0x2b8) = s.f2b8;
    *reinterpret_cast<uint64_t*>(q + 0x150) = s.f150;
    *reinterpret_cast<uint64_t*>(q + 0x2a8) = s.f2a8;
    ++g_body_restored;
  }
  journal.clear();
}
void body_restore() {
  std::lock_guard lock(g_body_mutex);
  const uint64_t to = ring::loading(), from = ring::loaded_from();
  for (uint64_t m = from; m >= to && m + ring::kSlots > from; --m) {
    if (g_body_frame[ring::slot_of(m)] != m) continue;  // not saved (ring::skip_save): its slot is an older frame's
    body_restore_one(g_body_saved[ring::slot_of(m)]);
    if (!m) break;
  }
}

// Diagnostic (Chinese Festival stage transition, 2nd platform): the physics step's island/solver reset
// +0x158ffa0 frees each element of an array (obj+0x98 count, +0xa8 data) through *obj (an allocator with a
// 0x400 inline buffer that falls back to heap +0x1cb0), and element+0x18 through the global +0x5d503d8.
// Pass B crashed freeing a stale element (its header inside a live block). Logs where things live.
constexpr uintptr_t kRvaIslandReset = 0x158ffa0;
constexpr uint8_t kIslandResetPrologue[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20,
                                            0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x40};
using ResetFn = void(__fastcall*)(uintptr_t);
ResetFn g_island_reset = nullptr;
std::atomic<int> g_reset_logged{0};
uintptr_t g_last_reset_obj = 0;

// The slab allocators the solver allocates through (*obj; vtable alloc +0xd53410, free +0xd53610): 32-byte slots
// in a 0x400 inline buffer (in heap +0x1bf0), per-slot counters/bitmaps in the object itself (+0x20 base,
// +0x28.., +0x48 + slot*0x14), larger blocks from a fallback heap (+0x18). The objects are in untracked
// memory, so pass A's slot use survived the load. Their state [+0x20, +0x2d0) is copied at each save and
// put back at the load; allocators are registered the first time the reset sees them.
constexpr size_t kSlabBegin = 0x20, kSlabEnd = 0x2d0;
struct Slab {
  uintptr_t obj;
  bool saved[ring::kSlots];  // per rollback-window slot
  uint8_t state[ring::kSlots][kSlabEnd - kSlabBegin];
};
std::mutex g_slab_mutex;
std::vector<Slab> g_slabs;
std::atomic<uint64_t> g_slab_restores{0};

void slab_register(uintptr_t a) {
  if (!a || rolled_back(a)) return;
  std::lock_guard lock(g_slab_mutex);
  for (const Slab& s : g_slabs)
    if (s.obj == a) return;
  if (g_slabs.size() >= 64) return;
  g_slabs.push_back({a, {}, {}});
  RB_LOG("[coll] slab allocator %llx registered (vtable +0x%llx, inline %llx, fallback heap +0x%x)", (unsigned long long)a,
         (unsigned long long)(*reinterpret_cast<const uintptr_t*>(a) - mem::image_base()),
         (unsigned long long)*reinterpret_cast<const uintptr_t*>(a + 0x20),
         alloc_track::heap_offset(*reinterpret_cast<const uintptr_t*>(a + 0x18)));
}

void slab_save() {
  std::lock_guard lock(g_slab_mutex);
  const size_t k = ring::save_slot();
  for (Slab& s : g_slabs) {
    std::memcpy(s.state[k], reinterpret_cast<const void*>(s.obj + kSlabBegin), sizeof(s.state[k]));
    s.saved[k] = true;
  }
}

void slab_load() {
  std::lock_guard lock(g_slab_mutex);
  const size_t k = ring::load_slot();
  for (const Slab& s : g_slabs) {
    if (!s.saved[k]) continue;
    if (std::memcmp(s.state[k], reinterpret_cast<const void*>(s.obj + kSlabBegin), sizeof(s.state[k])) != 0) ++g_slab_restores;
    std::memcpy(reinterpret_cast<void*>(s.obj + kSlabBegin), s.state[k], sizeof(s.state[k]));
  }
}

// Page pools (vtable +0x4c24a60, ctor FUN_140d55910(obj, heap), dtor FUN_140d55a80): a 128 KB block from `heap`
// at +0x20 in 1 KB pages (+0x28 counters, +0x48 page bitmaps, 128 page records of 0x18 from +0xc8: slot
// size, count, slot bitmap). The physics scene frees its bodies' slots through one (scene+0x3c8, vtable +0x58
// -> FUN_140d9f720). The block is in heap +0x1b30 (rolled back whole), the pool object in heap +0xd0 (not):
// pass A freed a body's slot, emptying its page (record reset, slot size 0); the load brought the body back,
// pass B didn't remove it, the next pass A freed the slot again into the reset record and divided by zero
// (+0xdb0980, 2026-12-16 twice, the same body both times). Each pool whose block is rolled back while the pool
// isn't has [+0x08, +0xcc8) copied at each save and put back at the load.
constexpr uintptr_t kRvaPoolCtor = 0xd55910, kRvaPoolDtor = 0xd55a80, kRvaPoolVtable = 0x4c24a60;
constexpr uint8_t kPoolCtorPro[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x56, 0x57, 0x41, 0x56, 0x48,
                                    0x83, 0xEC, 0x50, 0x48, 0xC7, 0x40, 0xC8, 0xFE, 0xFF, 0xFF, 0xFF, 0x48};
constexpr uint8_t kPoolDtorPro[] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
                                    0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x48};
constexpr size_t kPoolBegin = 0x08, kPoolEnd = 0xcc8;
struct Pool {
  uintptr_t obj;
  bool saved[ring::kSlots];
  uint8_t state[ring::kSlots][kPoolEnd - kPoolBegin];
};
std::mutex g_pool_mutex;
std::vector<uintptr_t> g_pool_objs;      // every live pool (ctor/dtor hooks)
std::vector<std::unique_ptr<Pool>> g_pools;  // the ones being saved (block rolled back, pool not)
std::atomic<uint64_t> g_pool_restores{0}, g_pool_dtor_in_step{0};
using PoolCtorFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
using PoolDtorFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
PoolCtorFn g_pool_ctor = nullptr;
PoolDtorFn g_pool_dtor = nullptr;

uintptr_t __fastcall hook_pool_ctor(uintptr_t obj, uintptr_t heap) {
  const uintptr_t r = g_pool_ctor(obj, heap);
  std::lock_guard lock(g_pool_mutex);
  if (std::find(g_pool_objs.begin(), g_pool_objs.end(), obj) == g_pool_objs.end()) g_pool_objs.push_back(obj);
  return r;
}
thread_local bool t_in_pool_dtor = false;  // a pool's destructor frees its slots: not a sign of a live pool
std::atomic<uintptr_t> g_pool_last{0};      // the pool last seen by the slot free (skips the lock on repeats)
void forget_pool(uintptr_t obj) {  // lock held
  g_pool_objs.erase(std::remove(g_pool_objs.begin(), g_pool_objs.end(), obj), g_pool_objs.end());
  g_pools.erase(std::remove_if(g_pools.begin(), g_pools.end(), [&](const auto& p) { return p->obj == obj; }), g_pools.end());
  g_pool_last.compare_exchange_strong(obj, 0);
}
// The other destructor (+0xd6c430: rcx = pool, edx bit 0 = delete): pools the game made before the hooks end here too.
constexpr uintptr_t kRvaPoolDtor2 = 0xd6c430;
constexpr uint8_t kPoolDtor2Pro[] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48,
                                     0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24};
using PoolDtor2Fn = uintptr_t(__fastcall*)(uintptr_t, uint32_t);
PoolDtor2Fn g_pool_dtor2 = nullptr;
uintptr_t __fastcall hook_pool_dtor2(uintptr_t obj, uint32_t flags) {
  {
    std::lock_guard lock(g_pool_mutex);
    forget_pool(obj);
  }
  t_in_pool_dtor = true;
  const uintptr_t r = g_pool_dtor2(obj, flags);
  t_in_pool_dtor = false;
  return r;
}
void __fastcall hook_pool_dtor(uintptr_t obj, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  {
    std::lock_guard lock(g_pool_mutex);
    forget_pool(obj);
    if (sync_test::in_step() && g_pool_dtor_in_step++ < 8)
      RB_LOG("[coll] page pool %llx destroyed in a test step (a load can't bring it back)", (unsigned long long)obj);
  }
  t_in_pool_dtor = true;
  g_pool_dtor(obj, a2, a3, a4);
  t_in_pool_dtor = false;
}

// Why a known pool is or isn't saved (2026-12-23: no pool was ever saved, yet +0xdb0980 came back). Lock held.
const char* pool_state(uintptr_t o, char* out, size_t cap) {
  const bool vt = *reinterpret_cast<const uintptr_t*>(o) == mem::rva(kRvaPoolVtable);
  const uintptr_t block = *reinterpret_cast<const uintptr_t*>(o + 0x20);
  const bool saved = std::any_of(g_pools.begin(), g_pools.end(), [&](const auto& p) { return p->obj == o; });
  char w[160];
  where(o, w, sizeof(w));
  sprintf_s(out, cap, "%s: vtable %s, block %llx %s, pool %s, %s", w, vt ? "ok" : "OTHER", (unsigned long long)block,
            !block ? "(none)" : rolled_back(block) ? "rolled back" : "not rolled back", rolled_back(o) ? "rolled back" : "not rolled back",
            saved ? "SAVED" : !vt || !block || !rolled_back(block) || rolled_back(o) ? "not needed" : "NOT saved");
  return out;
}
uint32_t g_pool_saves = 0;  // since the last close
void pool_report() {  // lock held
  RB_LOG("[coll] page pools: %zu known (ctor hook or a slot free), %zu saved with the rollback", g_pool_objs.size(), g_pools.size());
  int n = 0;
  for (uintptr_t o : g_pool_objs) {
    if (n++ >= 16) break;
    char s[400];
    RB_LOG("[coll]   pool %s", pool_state(o, s, sizeof(s)));
  }
}

// Guard on the page pool's slot free (+0xd9f720, rcx = pool + 0x20, rdx = the slot; the caller ignores the result).
// A slot freed into a page whose record was reset (slot size 0) divides by zero at +0xdb0980: a rollback brought a body
// back whose slot the pool already took back. Skipped (the page is empty already), and logged with the pool's state.
constexpr uintptr_t kRvaPoolFree = 0xd9f720;
constexpr uint8_t kPoolFreePro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89,
                                    0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x83,
                                    0xEC, 0x30, 0x48, 0x8B, 0xF9, 0x49, 0x8B, 0xE8};
using PoolFreeFn = bool(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
PoolFreeFn g_pool_free = nullptr;
std::atomic<uint32_t> g_pool_free_skips{0};
bool __fastcall hook_pool_free(uintptr_t pages, uintptr_t slot, uintptr_t a3, uintptr_t a4) {
  // Pools are made before the hooks (2026-12-23: the ctor hook saw none): they become known at their first free.
  if (const uintptr_t o = pages - 0x20; !t_in_pool_dtor && g_pool_last.exchange(o) != o &&
                                         *reinterpret_cast<const uintptr_t*>(o) == mem::rva(kRvaPoolVtable)) {
    std::lock_guard lock(g_pool_mutex);
    if (std::find(g_pool_objs.begin(), g_pool_objs.end(), o) == g_pool_objs.end()) g_pool_objs.push_back(o);
  }
  const uintptr_t block = *reinterpret_cast<const uintptr_t*>(pages);
  if (block && slot >= block && slot < block + 128 * 0x400) {
    const uintptr_t page = (slot - block) >> 10;
    const auto size = *reinterpret_cast<const volatile int32_t*>(pages + (page + 7) * 0x18 + 8);
    if (size == 0) {
      const uint32_t n = g_pool_free_skips.fetch_add(1);
      if (n < 16) {
        std::lock_guard lock(g_pool_mutex);
        char s[400];
        const uintptr_t o = pages - 0x20;
        const bool known = std::find(g_pool_objs.begin(), g_pool_objs.end(), o) != g_pool_objs.end();
        RB_LOG("[coll] skipped a slot free into an emptied page (slot %llx, page %llu, #%u): pool %s; %s",
               (unsigned long long)slot, (unsigned long long)page, n + 1, pool_state(o, s, sizeof(s)), known ? "known" : "NOT known");
      }
      return false;
    }
  }
  return g_pool_free(pages, slot, a3, a4);
}

void pool_save() {
  std::lock_guard lock(g_pool_mutex);
  if (++g_pool_saves == 600) pool_report();  // ~10 s into the first rollback of a match
  // Pick up pools whose block is rolled back (page_cow's heaps are known once the test runs).
  for (uintptr_t o : g_pool_objs) {
    if (std::any_of(g_pools.begin(), g_pools.end(), [&](const auto& p) { return p->obj == o; })) continue;
    if (*reinterpret_cast<const uintptr_t*>(o) != mem::rva(kRvaPoolVtable)) continue;
    const uintptr_t block = *reinterpret_cast<const uintptr_t*>(o + 0x20);
    if (!block || !rolled_back(block) || rolled_back(o) || g_pools.size() >= 256) continue;
    auto p = std::make_unique<Pool>();
    p->obj = o;
    std::fill(std::begin(p->saved), std::end(p->saved), false);
    char w[160];
    where(o, w, sizeof(w));
    RB_LOG("[coll] page pool %s saved with the rollback (block %llx, heap +0x%x)", w, (unsigned long long)block,
           alloc_track::heap_offset(*reinterpret_cast<const uintptr_t*>(o + 0x18)));
    g_pools.push_back(std::move(p));
  }
  // A pool whose vtable changed was destroyed some other way: never written to again.
  for (auto it = g_pools.begin(); it != g_pools.end();)
    if (*reinterpret_cast<const uintptr_t*>((*it)->obj) != mem::rva(kRvaPoolVtable)) {
      RB_LOG("[coll] page pool %llx no longer has the pool vtable: dropped", (unsigned long long)(*it)->obj);
      g_pool_objs.erase(std::remove(g_pool_objs.begin(), g_pool_objs.end(), (*it)->obj), g_pool_objs.end());
      it = g_pools.erase(it);
    } else {
      ++it;
    }
  const size_t k = ring::save_slot();
  for (auto& p : g_pools) {
    std::memcpy(p->state[k], reinterpret_cast<const void*>(p->obj + kPoolBegin), sizeof(p->state[k]));
    p->saved[k] = true;
  }
}

void pool_load() {
  std::lock_guard lock(g_pool_mutex);
  const size_t k = ring::load_slot();
  for (const auto& p : g_pools) {
    if (!p->saved[k] || *reinterpret_cast<const uintptr_t*>(p->obj) != mem::rva(kRvaPoolVtable)) continue;
    if (std::memcmp(p->state[k], reinterpret_cast<const void*>(p->obj + kPoolBegin), sizeof(p->state[k])) != 0) ++g_pool_restores;
    std::memcpy(reinterpret_cast<void*>(p->obj + kPoolBegin), p->state[k], sizeof(p->state[k]));
  }
}

void pool_forget() {  // test stopped: saved states are stale; the pools stay known
  std::lock_guard lock(g_pool_mutex);
  g_pool_saves = 0;
  for (auto& p : g_pools) std::fill(std::begin(p->saved), std::end(p->saved), false);
}

// Sync test stopped: forget the allocators (they belong to a stage and may be freed before the next
// test; the island reset registers the live ones again).
void slab_forget() {
  std::lock_guard lock(g_slab_mutex);
  g_slabs.clear();
}

// Whole collision objects (0x400, ctor +0x30105d0, allocated by the asset loader +0x9a0770 in heap +0x1470).
// They carry physics state (+0x2a8 rigid body, +0x200 a physics-heap object, flags) but live in a heap
// that isn't rolled back. Chinese Festival stage transition, end of the fall: pass B read [obj+0x200]+0x100
// (rolled-back slot, null) in the collision query +0x3029a98. All live objects are copied at each save
// and put back at the load if they changed (and are still allocated).
constexpr uintptr_t kRvaCollObjCtor = 0x30105d0;
constexpr uint8_t kCollObjCtorPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89,
                                            0x7C, 0x24, 0x18, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xDA};
constexpr uintptr_t kRvaLoaderBegin = 0x9a0770, kRvaLoaderEnd = 0x9a35a1;  // FUN_1409a0770
constexpr size_t kCollObjSize = 0x400;
using CollCtorFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                          uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
CollCtorFn g_coll_ctor = nullptr;
std::mutex g_cobj_mutex;
std::vector<uintptr_t> g_cobjs;            // registered objects (may since be freed: checked at use)
// Per rollback-window slot: the objects live at that save and their copies (kCollObjSize each, same order).
struct CobjSlot {
  std::vector<uintptr_t> objs;
  std::vector<uint8_t> bytes;
};
CobjSlot g_cobj_saved[ring::kSlots];
bool g_cobj_enumerated = false;
std::atomic<uint64_t> g_cobj_restored{0}, g_cobj_gone{0};
std::map<size_t, uint64_t> g_cobj_diff_off;  // 8-byte offset -> times put back
bool g_cobj_on = true;

uintptr_t __fastcall hook_coll_ctor(uintptr_t obj, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6,
                                    uintptr_t a7, uintptr_t a8, uintptr_t a9, uintptr_t a10, uintptr_t a11, uintptr_t a12,
                                    uintptr_t a13, uintptr_t a14) {
  const uintptr_t r = g_coll_ctor(obj, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14);
  if (obj) {
    std::lock_guard lock(g_cobj_mutex);
    if (g_cobj_enumerated) g_cobjs.push_back(obj);
  }
  return r;
}

// find(), not try_find(): a busy tracker lock must not count as "freed" (the save would drop the object for
// good). The tracker holds its lock only around its own map updates, never across game code.
bool cobj_live(uintptr_t obj) {
  alloc_track::Block b;
  return alloc_track::find(obj, b) && b.base == obj && b.size == kCollObjSize;
}

void cobj_enumerate() {
  const uintptr_t mgr = *reinterpret_cast<const uintptr_t*>(mem::rva(0x5d5ba18));
  const uintptr_t heap = mgr ? *reinterpret_cast<const uintptr_t*>(mgr + 0x1470) : 0;
  if (!heap) return;
  struct Ctx {
    std::vector<uintptr_t>* out;
  } ctx{&g_cobjs};
  alloc_track::for_each_block(
      heap,
      [](void* c, uintptr_t ptr, size_t size, uint32_t c0, uint32_t) {
        if (size == kCollObjSize && c0 >= kRvaLoaderBegin && c0 < kRvaLoaderEnd) static_cast<Ctx*>(c)->out->push_back(ptr);
      },
      &ctx);
  g_cobj_enumerated = true;
  RB_LOG("[coll] %zu collision objects (0x400, loader +0x9a0770) found in heap +0x1470; whole objects rolled back",
         g_cobjs.size());
}

// `live_known`: every object in g_cobjs was just checked live (the save), no need to look again.
void cobj_check(const char* when, bool live_known = false);

void cobj_save() {
  if (!g_cobj_on) return;
  std::lock_guard lock(g_cobj_mutex);
  if (!g_cobj_enumerated) cobj_enumerate();
  // Drop freed objects (and duplicates from a reused address). One tracker lock for all of them (2026-12-23: ~1000
  // objects, a find() each at every save and load was most of coll_world's 0.46 / 0.66 ms).
  std::sort(g_cobjs.begin(), g_cobjs.end());
  g_cobjs.erase(std::unique(g_cobjs.begin(), g_cobjs.end()), g_cobjs.end());
  static std::vector<uint8_t> live;
  live.resize(g_cobjs.size());
  alloc_track::live_exact(g_cobjs.data(), g_cobjs.size(), kCollObjSize, reinterpret_cast<bool*>(live.data()));
  size_t keep = 0;
  for (size_t i = 0; i < g_cobjs.size(); ++i)
    if (live[i]) g_cobjs[keep++] = g_cobjs[i];
  g_cobjs.resize(keep);
  CobjSlot& sl = g_cobj_saved[ring::save_slot()];
  sl.objs = g_cobjs;
  sl.bytes.resize(g_cobjs.size() * kCollObjSize);
  for (size_t i = 0; i < g_cobjs.size(); ++i)
    std::memcpy(sl.bytes.data() + i * kCollObjSize, reinterpret_cast<const void*>(g_cobjs[i]), kCollObjSize);
  cobj_check("save", true);
}

void cobj_load() {
  if (!g_cobj_on) return;
  std::lock_guard lock(g_cobj_mutex);
  const CobjSlot& sl = g_cobj_saved[ring::load_slot()];
  // Compare first; only the objects that changed (~10%) are checked live (one lock) and put back.
  static std::vector<size_t> changed;
  static std::vector<uintptr_t> addrs;
  static std::vector<uint8_t> live;
  changed.clear();
  addrs.clear();
  for (size_t i = 0; i < sl.objs.size(); ++i)
    if (std::memcmp(sl.bytes.data() + i * kCollObjSize, reinterpret_cast<const void*>(sl.objs[i]), kCollObjSize) != 0) {
      changed.push_back(i);
      addrs.push_back(sl.objs[i]);
    }
  live.resize(addrs.size());
  alloc_track::live_exact(addrs.data(), addrs.size(), kCollObjSize, reinterpret_cast<bool*>(live.data()));
  for (size_t j = 0; j < changed.size(); ++j) {
    const size_t i = changed[j];
    const uint8_t* s = sl.bytes.data() + i * kCollObjSize;
    auto* d = reinterpret_cast<uint8_t*>(sl.objs[i]);
    if (!live[j]) {
      ++g_cobj_gone;
      continue;
    }
    if (!g_net)  // per-offset counts: sync test diagnostics only
      for (size_t off = 0; off < kCollObjSize; off += 8)
        if (std::memcmp(s + off, d + off, 8) != 0) ++g_cobj_diff_off[off];
    std::memcpy(d, s, kCollObjSize);
    ++g_cobj_restored;
  }
  if (!g_net) cobj_check("load");  // online: checked at saves only (it looked every object up again)
}

// Diagnostic: obj+0x200 is a physics-heap object (built by +0x30492c0, removed by +0x301e7b0 from the command
// list and +0x301d860 from the asset unload +0x99d920). The crash read [[obj+0x200]+0x100] with +0xc0 == 0: the
// target slot was empty. Scanned at every save and load; each object is logged when its target goes empty.
std::vector<uintptr_t> g_cobj_empty;  // objects already reported
std::atomic<int> g_p200_logged{0};

void cobj_check(const char* when, bool live_known) {
  int n = 0;
  for (uintptr_t o : g_cobjs) {
    if (!live_known && !cobj_live(o)) continue;
    const uintptr_t t = *reinterpret_cast<const uintptr_t*>(o + 0x200);
    if (!t || !page_cow::contains(t)) continue;  // only read targets inside the watched heaps
    const bool empty = *reinterpret_cast<const int*>(t + 0xc0) == 0 && *reinterpret_cast<const uintptr_t*>(t + 0x100) == 0;
    if (!empty || std::find(g_cobj_empty.begin(), g_cobj_empty.end(), o) != g_cobj_empty.end()) continue;
    g_cobj_empty.push_back(o);
    if (++n > 12) continue;
    char ts[160];
    where(t, ts, sizeof(ts));
    RB_LOG("[coll] %s: collision object %llx has an EMPTY +0x200 target %s (+0x2a8 %llx, +0x290 %llx)", when,
           (unsigned long long)o, ts, (unsigned long long)*reinterpret_cast<const uintptr_t*>(o + 0x2a8),
           (unsigned long long)*reinterpret_cast<const uintptr_t*>(o + 0x290));
  }
}

using P200Fn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
P200Fn g_p200_fn[3] = {};
template <int I>
void __fastcall hook_p200(uintptr_t obj, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  static const char* const kName[3] = {"build", "remove (command)", "remove (asset unload)"};
  const uintptr_t before = obj ? *reinterpret_cast<const uintptr_t*>(obj + 0x200) : 0;
  g_p200_fn[I](obj, a2, a3, a4, a5, a6);
  const uintptr_t after = obj ? *reinterpret_cast<const uintptr_t*>(obj + 0x200) : 0;
  // Plain-play builds (stage load: ~130) are left out; unloads are always logged.
  if (before != after && (g_phase.load() != '-' || I == 2) && g_p200_logged.fetch_add(1) < 200)
    RB_LOG("[coll] +0x200 %s phase %c, %s, thread %lu: obj %llx +0x200 %llx -> %llx |%s", kName[I], g_phase.load(),
           sync_test::in_step() ? "in the step" : "outside the step", GetCurrentThreadId(), (unsigned long long)obj,
           (unsigned long long)before, (unsigned long long)after, short_stack().c_str());
}

void cobj_forget() {
  std::lock_guard lock(g_cobj_mutex);
  for (CobjSlot& sl : g_cobj_saved) sl = CobjSlot{};
}

// Slab alloc/realloc entry (vtable slot of the same class): registers every slab allocator a test step uses.
constexpr uintptr_t kRvaSlabAlloc = 0xd53410;  // ptr (slab, old, size, tag)
constexpr uint8_t kSlabAllocPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                                          0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x20};
using SlabAllocFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
SlabAllocFn g_slab_alloc = nullptr;
thread_local uintptr_t t_last_slab = 0;

uintptr_t __fastcall hook_slab_alloc(uintptr_t a, uintptr_t old, uintptr_t size, uintptr_t tag) {
  if (a != t_last_slab && g_phase.load() != '-' && sync_test::in_step()) {
    t_last_slab = a;
    slab_register(a);
  }
  return g_slab_alloc(a, old, size, tag);
}

void __fastcall hook_island_reset(uintptr_t obj) {
  const auto* q = reinterpret_cast<const uintptr_t*>(obj);
  const uintptr_t n = q[0x11], arr = q[0x13];
  slab_register(q[0]);
  // Log the first calls, then whenever the object or element count is new (the break adds bodies).
  static uintptr_t s_last_n = ~uintptr_t(0);
  if (g_phase.load() != '-' && (obj != g_last_reset_obj || n != s_last_n) && g_reset_logged.fetch_add(1) < 40) {
    g_last_reset_obj = obj;
    s_last_n = n;
    char o[160], a[160], al[160];
    where(obj, o, sizeof(o));
    where(arr, a, sizeof(a));
    where(q[0], al, sizeof(al));
    const uintptr_t gl = *reinterpret_cast<const uintptr_t*>(mem::rva(0x5d503d8));
    RB_LOG("[coll] island reset phase %c, %s, thread %lu: obj %s, allocator %s (inline %llx, fallback %llx heap +0x%x), "
           "array %s, %llu elements, global allocator heap +0x%x |%s",
           g_phase.load(), sync_test::in_step() ? "in the step" : "outside the step", GetCurrentThreadId(), o, al,
           q[0] ? (unsigned long long)*reinterpret_cast<const uintptr_t*>(q[0] + 0x20) : 0ull,
           q[0] ? (unsigned long long)*reinterpret_cast<const uintptr_t*>(q[0] + 0x18) : 0ull,
           q[0] ? alloc_track::heap_offset(*reinterpret_cast<const uintptr_t*>(q[0] + 0x18)) : -1, a,
           (unsigned long long)n, gl ? alloc_track::heap_offset(gl) : -1, short_stack().c_str());
    for (uintptr_t i = 0; i < n && i < 12 && arr; ++i) {
      const uintptr_t e = reinterpret_cast<const uintptr_t*>(arr)[i];
      char es[160], e18[160];
      where(e, es, sizeof(es));
      where(e ? *reinterpret_cast<const uintptr_t*>(e + 0x18) : 0, e18, sizeof(e18));
      RB_LOG("[coll]   element %llu: %s, +0x18 %s", (unsigned long long)i, es, e18);
    }
  }
  g_island_reset(obj);
}

bool hook(uintptr_t rva, const uint8_t* pro, size_t n, const char* name, void* fn, void** orig) {
  if (!build::prologue_matches(rva, pro, n, name)) return false;
  void* t = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(t, fn, orig) == MH_OK && rb::hooking::enable(t) == MH_OK;
}
}  // namespace

bool install() {
  if (g_add) return true;
  if (!build::supported()) return false;
  const bool ok = hook(kRvaAdd, kAddPrologue, sizeof(kAddPrologue), "collision add", reinterpret_cast<void*>(&hook_add),
                       reinterpret_cast<void**>(&g_add)) &&
                  hook(kRvaRemove, kRemovePrologue, sizeof(kRemovePrologue), "collision remove",
                       reinterpret_cast<void*>(&hook_remove), reinterpret_cast<void**>(&g_remove)) &&
                  hook(kRvaAreaObjOff, kOffPrologue, sizeof(kOffPrologue), "area object off",
                       reinterpret_cast<void*>(&hook_off), reinterpret_cast<void**>(&g_off)) &&
                  hook(kRvaPhysRemove, kPhysRemovePrologue, sizeof(kPhysRemovePrologue), "physics object remove",
                       reinterpret_cast<void*>(&hook_phys_remove), reinterpret_cast<void**>(&g_phys_remove)) &&
                  hook(kRvaAttach, kAttachPrologue, sizeof(kAttachPrologue), "body attach",
                       reinterpret_cast<void*>(&hook_attach), reinterpret_cast<void**>(&g_attach)) &&
                  hook(kRvaDetach, kDetachPrologue, sizeof(kDetachPrologue), "body detach",
                       reinterpret_cast<void*>(&hook_detach), reinterpret_cast<void**>(&g_detach)) &&
                  hook(kRvaIslandReset, kIslandResetPrologue, sizeof(kIslandResetPrologue), "island reset",
                       reinterpret_cast<void*>(&hook_island_reset), reinterpret_cast<void**>(&g_island_reset)) &&
                  hook(kRvaSlabAlloc, kSlabAllocPrologue, sizeof(kSlabAllocPrologue), "slab alloc",
                       reinterpret_cast<void*>(&hook_slab_alloc), reinterpret_cast<void**>(&g_slab_alloc)) &&
                  hook(kRvaCollObjCtor, kCollObjCtorPrologue, sizeof(kCollObjCtorPrologue), "collision object ctor",
                       reinterpret_cast<void*>(&hook_coll_ctor), reinterpret_cast<void**>(&g_coll_ctor)) &&
                  hook(kRvaPoolCtor, kPoolCtorPro, sizeof(kPoolCtorPro), "page pool ctor",
                       reinterpret_cast<void*>(&hook_pool_ctor), reinterpret_cast<void**>(&g_pool_ctor)) &&
                  hook(kRvaPoolDtor, kPoolDtorPro, sizeof(kPoolDtorPro), "page pool dtor",
                       reinterpret_cast<void*>(&hook_pool_dtor), reinterpret_cast<void**>(&g_pool_dtor));
  g_cobj_on = config::get_int(L"debug", L"coll_objs", 1) != 0;
  static const uint8_t kBuildPro[] = {0x40, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0xD0};
  static const uint8_t kRemCmdPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x81, 0xA1, 0xB8, 0x02};
  static const uint8_t kRemUnloadPro[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x91, 0x00, 0x02, 0x00, 0x00};
  const bool d = hook(0x30492c0, kBuildPro, sizeof(kBuildPro), "+0x200 build", reinterpret_cast<void*>(&hook_p200<0>),
                      reinterpret_cast<void**>(&g_p200_fn[0])) &&
                 hook(0x301e7b0, kRemCmdPro, sizeof(kRemCmdPro), "+0x200 remove", reinterpret_cast<void*>(&hook_p200<1>),
                      reinterpret_cast<void**>(&g_p200_fn[1])) &&
                 hook(0x301d860, kRemUnloadPro, sizeof(kRemUnloadPro), "+0x200 unload remove",
                      reinterpret_cast<void*>(&hook_p200<2>), reinterpret_cast<void**>(&g_p200_fn[2]));
  RB_LOG("[coll] +0x200 diagnostic hooks %s", d ? "ok" : "FAILED");
  const bool pf = hook(kRvaPoolDtor2, kPoolDtor2Pro, sizeof(kPoolDtor2Pro), "page pool dtor 2",
                       reinterpret_cast<void*>(&hook_pool_dtor2), reinterpret_cast<void**>(&g_pool_dtor2)) &&
                  hook(kRvaPoolFree, kPoolFreePro, sizeof(kPoolFreePro), "page pool slot free",
                       reinterpret_cast<void*>(&hook_pool_free), reinterpret_cast<void**>(&g_pool_free));
  RB_LOG("[coll] page pool slot free guard %s (frees into an emptied page skipped and logged)", pf ? "ok" : "FAILED");
  RB_LOG("[coll] collision world hooks %s", ok ? "ok" : "FAILED");
  return ok;
}

void reset_plain_log() {
  g_plain_logged = 0;
  RB_LOG("[coll] plain-play remove log reset (sequence start)");
}

char phase() { return g_phase.load(); }

void set_phase(char phase) {
  if (phase == 'A' && g_phase.load() != 'A') compare_cycle();  // a new cycle (a deep cycle saves A several times)
  if (phase == 'B') {  // called right after the load
    body_restore();
    slab_load();
    pool_load();
    cobj_load();
  }
  if (phase == 'A') {  // called right after the save
    slab_save();
    pool_save();
    cobj_save();
  }
  if (phase == '-') {
    slab_forget();
    pool_forget();
    cobj_forget();
  }
  if (phase == 'A' || phase == '-') {  // a save (its frame's journal starts empty) or the end: pass B's state stays
    std::lock_guard lock(g_body_mutex);
    if (phase == 'A') {
      g_body_saved[ring::save_slot()].clear();
      g_body_frame[ring::save_slot()] = ring::latest();
    }
    else
      for (auto& j : g_body_saved) j.clear();
  }
  if (phase == '-') {
    std::lock_guard lock(g_ev_mutex);
    g_ev[0].clear();
    g_ev[1].clear();
  }
  g_phase = phase;
}

// The loopback rollback (no A/B phases): the same save / load / close work as set_phase('A' / 'B' / '-').
void net_prepare() {
  if (!g_cobj_on) return;
  std::lock_guard lock(g_cobj_mutex);
  if (!g_cobj_enumerated) cobj_enumerate();
}

// Timed in parts (2026-12-23: net_saved 0.31 -> 0.75 ms and net_loaded 0.39 -> 0.96 ms late in a long session).
void net_saved() {
  g_net = true;
  double t = perf::now_ms();
  slab_save();
  sync_test::mod_time("s coll: slabs", perf::now_ms() - t);
  t = perf::now_ms();
  pool_save();
  sync_test::mod_time("s coll: page pools", perf::now_ms() - t);
  t = perf::now_ms();
  cobj_save();
  sync_test::mod_time("s coll: collision objects", perf::now_ms() - t);
  std::lock_guard lock(g_body_mutex);
  g_body_saved[ring::save_slot()].clear();
  g_body_frame[ring::save_slot()] = ring::latest();
}
void net_loaded_objects() {
  body_restore();
  cobj_load();
}
void net_loaded_rest() {
  const double t = perf::now_ms();
  slab_load();
  pool_load();
  sync_test::mod_time("l coll: slabs + page pools", perf::now_ms() - t);
}
void net_loaded() {
  double t = perf::now_ms();
  body_restore();
  sync_test::mod_time("l coll: bodies", perf::now_ms() - t);
  t = perf::now_ms();
  slab_load();
  pool_load();
  sync_test::mod_time("l coll: slabs + page pools", perf::now_ms() - t);
  t = perf::now_ms();
  cobj_load();
  sync_test::mod_time("l coll: collision objects", perf::now_ms() - t);
}
void net_close() {
  g_net = false;
  {
    std::scoped_lock lock(g_slab_mutex, g_pool_mutex, g_cobj_mutex);
    RB_LOG("[coll] match end: saving %zu collision objects (%zu registered, %llu put back so far), %zu slab allocators, "
           "%zu of %zu page pools",
           g_cobj_saved[ring::save_slot()].objs.size(), g_cobjs.size(), (unsigned long long)g_cobj_restored.load(),
           g_slabs.size(), g_pools.size(), g_pool_objs.size());
  }
  slab_forget();
  pool_forget();
  cobj_forget();
  std::lock_guard lock(g_body_mutex);
  for (auto& j : g_body_saved) j.clear();
}

void log_stats() {
  RB_LOG("[coll] body attach A/B/other %llu/%llu/%llu, detach %llu/%llu/%llu; pass A's journaled %llu, restored %llu, "
         "freed before the load %llu",
         (unsigned long long)g_body_calls[0][0].load(), (unsigned long long)g_body_calls[0][1].load(),
         (unsigned long long)g_body_calls[0][2].load(), (unsigned long long)g_body_calls[1][0].load(),
         (unsigned long long)g_body_calls[1][1].load(), (unsigned long long)g_body_calls[1][2].load(),
         (unsigned long long)g_body_journaled.load(), (unsigned long long)g_body_restored.load(),
         (unsigned long long)g_body_gone.load());
  {
    std::lock_guard lock(g_slab_mutex);
    RB_LOG("[coll] slab allocators: %zu registered, %llu loads changed one back", g_slabs.size(),
           (unsigned long long)g_slab_restores.load());
  }
  {
    std::lock_guard lock(g_pool_mutex);
    RB_LOG("[coll] page pools: %zu known, %zu saved with the rollback, %llu loads changed one back, %llu destroyed in a test step",
           g_pool_objs.size(), g_pools.size(), (unsigned long long)g_pool_restores.load(),
           (unsigned long long)g_pool_dtor_in_step.load());
  }
  {
    std::lock_guard lock(g_cobj_mutex);
    RB_LOG("[coll] collision objects: %zu registered (%zu saved), %llu put back at loads, %llu freed before the load",
           g_cobjs.size(), g_cobj_saved[ring::save_slot()].objs.size(), (unsigned long long)g_cobj_restored.load(), (unsigned long long)g_cobj_gone.load());
    std::vector<std::pair<size_t, uint64_t>> v(g_cobj_diff_off.begin(), g_cobj_diff_off.end());
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
    char buf[600];
    int len = 0;
    buf[0] = 0;
    for (size_t i = 0; i < v.size() && i < 24 && len < 560; ++i)
      len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx:%llu", v[i].first, (unsigned long long)v[i].second);
    RB_LOG("[coll]   offsets put back (8-byte words):%s", buf);
  }
  RB_LOG("[coll] adds A/B/other %llu/%llu/%llu, removes %llu/%llu/%llu, %llu removes with a null world skipped",
         (unsigned long long)g_adds[0].load(), (unsigned long long)g_adds[1].load(), (unsigned long long)g_adds[2].load(),
         (unsigned long long)g_removes[0].load(), (unsigned long long)g_removes[1].load(),
         (unsigned long long)g_removes[2].load(), (unsigned long long)g_null_world.load());
}
}  // namespace rb::coll_world
