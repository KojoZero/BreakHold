#include "core/res_refs.h"

#include <MinHook.h>

#include "core/hooking.h"
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <unordered_map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/battle_heap.h"
#include "core/page_cow.h"
#include "core/sync_test.h"
#include "core/orphans.h"
#include "core/area_task.h"
#include "core/data_watch.h"
#include "hooks/alloc_track.h"
#include "hooks/world_update.h"
#include "hooks/present.h"

namespace rb::res_refs {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
// Resource object R: uint32 at +0 = bit 31 lock | bits 16..30 pending-load count | bits 0..14 refs.
// dec_low(R, ctx, mgr): refs - 1; at 0 (both counts) destroys R (+0xf9d480) and frees it.
// dec_high(R, ctx, mgr): pending - 1, then dec_low (or +0xf9d270 at 0).
// acquire_id(mgr, ctx, id, ?, char) -> slot S (R at S+8), reference taken; 0 if none.
// acquire_h(mgr, ctx, id, desc*) -> slot S, reference taken; 0 if none.
// release(S, ctx, mgr): drops the reference taken by an acquire.
// ctx is an optional job context (used to yield while spinning); 0 is allowed.
constexpr uintptr_t kRvaDecLow = 0x89f940;
constexpr uintptr_t kRvaDecHigh = 0x89f820;
constexpr uintptr_t kRvaAcquireId = 0xfb0cf0;
constexpr uintptr_t kRvaAcquireH = 0xfb0f10;
constexpr uintptr_t kRvaRelease = 0xfa4c10;
// addref(S, ctx, mgr, desc*) -> bool: one more reference on a slot the caller already has.
constexpr uintptr_t kRvaAddRefA = 0xfa4b20;
constexpr uintptr_t kRvaAddRefB = 0xfa4a70;
constexpr uint8_t kAddRefAPrologue[16] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41,
                                          0x57, 0x48, 0x83, 0xEC, 0x68, 0x48, 0xC7, 0x44};
constexpr uint8_t kAddRefBPrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
                                          0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48};
constexpr uint8_t kDecLowPrologue[16] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
                                         0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24};
constexpr uint8_t kDecHighPrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
                                          0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
constexpr uint8_t kAcquireIdPrologue[16] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x56, 0x57,
                                            0x41, 0x55, 0x48, 0x83, 0xEC, 0x78, 0x48, 0x8B};
constexpr uint8_t kAcquireHPrologue[16] = {0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x57, 0x41, 0x54,
                                           0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81};
constexpr uint8_t kReleasePrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
                                          0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48};

using Dec_t = int(__fastcall*)(uintptr_t r, uintptr_t ctx, uintptr_t mgr);
using Fn6_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Release_t = void(__fastcall*)(uintptr_t s, uintptr_t ctx, uintptr_t mgr);
Dec_t g_dec_low = nullptr, g_dec_high = nullptr;
Fn6_t g_acq_id = nullptr, g_acq_h = nullptr, g_addref_a = nullptr, g_addref_b = nullptr;
Release_t g_release = nullptr;
Release_t g_release_orig = nullptr;  // trampoline of the logging hook on release

// Rollback window (08-rollback-window.md): every entry carries the frame of the step it was made in
// (ring::latest(), the frame the step started from). A save commits the entries older than ring::oldest();
// a load of frame j drops / undoes those of frames >= j and keeps the older ones.
struct Deferred {
  bool high;
  uintptr_t r, mgr, ret = 0;  // ret: the caller (diagnostic)
  uint64_t frame = 0;
};
struct Acquired {
  uintptr_t s, mgr, r;  // r: the resource (S+8) when it was taken
  uintptr_t ret = 0;     // the caller (diagnostic)
  uint64_t frame = 0;
};
// Moves the entries of frames older than `before` from `from` to `out` (order kept).
template <class T>
void take_older(std::vector<T>& from, std::vector<T>& out, uint64_t before) {
  auto keep = from.begin();
  for (auto it = from.begin(); it != from.end(); ++it) {
    if (it->frame < before)
      out.push_back(std::move(*it));
    else
      *keep++ = std::move(*it);
  }
  from.erase(keep, from.end());
}

// shared_ptr release (_Ref_count_base::_Decref, +0x85d830): uses (int at +8) - 1; at 0 _Destroy
// (vtbl[0]), then weaks (+0xc) - 1 and at 0 _Delete_this (vtbl[1]). Inline increments aren't seen.
// Control blocks outside the rolled-back heaps keep their counts across a load: pass A's release
// stayed, pass B's dropped it again (Miyabi: the area finalize +0x39c6ab0 erases a map whose
// entries hold the area object's control block; plain play takes it 2 -> 1, the sync test to 0
// and the area object was destroyed with the floor's collision). In a step, releases on such blocks
// are deferred like resource releases (committed at the next save, dropped by a load), except on
// blocks allocated since the save (made and dropped within the pass).
constexpr uintptr_t kRvaSpDecref = 0x85d830;
constexpr uint8_t kSpDecrefPrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
                                           0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x0D};
using SpDecref_t = void(__fastcall*)(uintptr_t c);
SpDecref_t g_sp_decref = nullptr;
bool g_sp_defer = true;  // ini debug sp_defer, default 1
struct SpDeferred {
  uintptr_t c, ret;
  uint64_t frame = 0;
};
std::vector<SpDeferred> g_sp_deferred;
// weak_ptr::lock (+0x2abc040, `out = w.lock()`: uses + 1 unless 0). 2026-12-16, Miyabi transition: the stage
// sequence's control block (outside the rolled-back heaps) took 17 locks per frame, each released in the
// same frame. Pass A's releases were deferred and the load dropped them, but its locks stayed: +102 uses per
// 6-frame deep cycle (data_watch), the sequence never died and its stage mesh drew in the next stage.
// Locks in a step on such blocks are journaled; a load undoes those of the dropped frames, per block at
// most as many as it dropped deferred releases on it (a reference pass A took and gave back), at the next
// save like g_undo.
constexpr uintptr_t kRvaSpLock = 0x2abc040;
constexpr uint8_t kSpLockPrologue[19] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30,
                                         0x48, 0xC7, 0x44, 0x24, 0x28, 0xFE, 0xFF, 0xFF, 0xFF};
using SpLock_t = uintptr_t*(__fastcall*)(uintptr_t* w, uintptr_t* out);
SpLock_t g_sp_lock = nullptr;
std::vector<SpDeferred> g_sp_acquired;  // locks in the window (frame = ring::latest() then)
std::vector<SpDeferred> g_sp_undo;      // released at the next save / close
std::atomic<uint64_t> g_n_sp_locks{0}, g_n_sp_lock_undone{0}, g_n_sp_lock_unpaired{0};
std::atomic<uint64_t> g_n_sp_deferred{0}, g_n_sp_committed{0}, g_n_sp_dropped{0}, g_n_sp_born{0}, g_n_sp_destroyed{0};
std::atomic<int> g_sp_logged{0};

std::mutex g_m;
bool g_window = false;
std::vector<Deferred> g_deferred;
std::vector<Acquired> g_acquired;
// Acquires undone by a load, released at the next save/close: by then the replayed steps have
// taken the same references again, so the count never touches 0 and the asset stays loaded
// (releasing at load time unloaded stage-hazard assets on Road Rage; the replay then found them
// not ready and diverged).
std::vector<Acquired> g_undo;
// Releases (dec_low) the load dropped, per resource: a dismantled slot's reference was dropped for real
// unless one of these accounts for it (its release went through a path we don't hook).
std::unordered_map<uintptr_t, int> g_dropped;
bool g_active = false;
std::atomic<uint64_t> g_n_outside_world{0}, g_n_dead_slots{0}, g_n_dead_skipped{0};  // deferred only by the job-thread / test-step rules
std::atomic<uint64_t> g_n_deferred{0}, g_n_acquired{0}, g_n_undone{0}, g_n_committed{0};

uint32_t count_word(uintptr_t r) { return *reinterpret_cast<volatile uint32_t*>(r); }

// Also job threads while a world update runs (ini debug res_off_thread, default on): the step hands
// work to job workers, and a release there wasn't deferred, so a rolled-back pass dropped a reference
// the replay dropped again (Miyabi area change: the old area's entity reached 0 in pass B only and its
// 8 collision bodies were removed; the falling character went through the floor). Releases from other
// threads in that window are deferred too: at worst a load drops one and the reference leaks.
bool g_off_defer = true;
// And anywhere inside a sync-test step (the frame between before() and after()): the Miyabi release
// ran in the step but outside the world update.
// Never the render thread (the one that presents): it doesn't re-run frames, so it never takes an undone
// acquire back. Journaling its acquires made a load release references it still held (online crash 2026-12-22:
// a resource record it made during a rollback was freed a frame later under the animation job, +0x3039eb2).
std::atomic<uint64_t> g_n_render{0};
bool deferring() {
  if (world_update::in_world()) return true;
  if (!g_off_defer || !(world_update::any_in_world() || sync_test::in_step())) return false;
  if (GetCurrentThreadId() == present::thread_id()) {
    ++g_n_render;
    return false;
  }
  return true;
}

// Diagnostic (2026-12-23, "Illegal State of Object Pointer" fatal errors, 09-netcode.md): unload (+0xf9d270,
// R ctx mgr; dec_high calls it at pending 0) releases R's dependencies and object and empties R+0x20, but leaves
// the state word R+0x10 at "loaded" (0xff80000). The fatal records had count 0x00010001, state loaded, no object:
// unloaded, then given a pending reference again without a reload. Every unload goes in a ring (stack, thread,
// test step / re-run, and which of the mod's own releases did it, if one did); the fatal log looks the record up.
constexpr uintptr_t kRvaUnload = 0xf9d270;
constexpr uint8_t kUnloadPrologue[16] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
                                         0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30};
Dec_t g_unload = nullptr;
// Set while the mod itself performs a release (a commit or an undo): what it is and the caller it was journaled from.
thread_local const char* t_mod_op = nullptr;
thread_local uint32_t t_mod_ret = 0;
struct ModOp {
  ModOp(const char* what, uintptr_t ret) { t_mod_op = what, t_mod_ret = static_cast<uint32_t>(ret); }
  ~ModOp() { t_mod_op = nullptr, t_mod_ret = 0; }
};
enum : uint8_t { kUnStep = 1, kUnRerun = 2, kUnWorld = 4, kUnDeferring = 8 };
struct UnloadEv {
  uintptr_t r;
  uint64_t frame;
  uint32_t ms, tid, count;
  uint8_t flags;
  const char* op;
  uint32_t op_ret;
  uint32_t stack[10];
};
constexpr size_t kUnloadRing = 1u << 15;
UnloadEv g_unloads[kUnloadRing];
std::atomic<uint64_t> g_n_unloads{0};

uint32_t exe_rva(const void* p) {
  const uintptr_t img = mem::image_base(), x = reinterpret_cast<uintptr_t>(p);
  return x > img && x < img + 0x9000000 ? static_cast<uint32_t>(x - img) : 0;
}

// The fatal error's cause (2026-12-24, 09-netcode.md): the unload ends in dec_low, which frees R when both counts reach 0.
// The fatal records were unloaded at count 0x00000001 (pending 0, the last reference) and yet never freed, and had
// 0x00010001 afterwards: another thread took R again (+0x10001) while the unload ran. That thread saw the state word
// still at "loaded" (unload never clears it; only the destroy +0xf9d480 does), so it didn't load R, and the unload then
// emptied the object pointer. The next pending check (+0x89fcc0) believes the state and the scene database push stops
// on the empty object. When R is still alive after its unload (type unchanged: a destroy clears it) with no object but
// marked loaded, its loaded bits are cleared, so the next check loads it again as for a new record. Its memory is a pool
// slot, readable after a free. ini [debug] res_unload_repair=0: off.
bool g_unload_repair = true;
std::atomic<uint64_t> g_n_repaired{0};
bool read_record(uintptr_t r, uintptr_t& type, uintptr_t& object, uint32_t& count, uint32_t& state) {
  __try {
    type = *reinterpret_cast<volatile const uintptr_t*>(r + 0x18);
    object = *reinterpret_cast<volatile const uintptr_t*>(r + 0x20);
    count = *reinterpret_cast<volatile const uint32_t*>(r);
    state = *reinterpret_cast<volatile const uint32_t*>(r + 0x10);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
void repair_after_unload(uintptr_t r, uintptr_t type_before, uint32_t count_before) {
  uintptr_t type = 0, object = 0;
  uint32_t count = 0, state = 0;
  if (!read_record(r, type, object, count, state)) return;
  if (type != type_before || object || !count || (state & 0xff80000) != 0xff80000) return;
  auto* word = reinterpret_cast<volatile LONG*>(r + 0x10);
  LONG old = static_cast<LONG>(state);
  for (;;) {
    if ((old & 0xff80000) != 0xff80000 || (old & 0x20000000)) return;  // reloaded meanwhile, or a load is running
    const LONG seen = InterlockedCompareExchange(word, old & ~0xff80000, old);
    if (seen == old) break;
    old = seen;
  }
  const uint64_t n = ++g_n_repaired;
  if (n <= 200)
    RB_LOG("[res] record %llx taken again while it unloaded (count %08x before, %08x after; type +0x%x): marked not "
           "loaded, so it loads again (%llu so far)",
           (unsigned long long)r, count_before, count, exe_rva(reinterpret_cast<const void*>(type)), (unsigned long long)n);
}

int __fastcall hook_unload(uintptr_t r, uintptr_t ctx, uintptr_t mgr) {
  UnloadEv& e = g_unloads[g_n_unloads.fetch_add(1) & (kUnloadRing - 1)];
  e.r = r;
  e.frame = ring::latest();
  e.ms = GetTickCount();
  e.tid = GetCurrentThreadId();
  e.count = r ? count_word(r) : 0;
  e.flags = static_cast<uint8_t>((sync_test::in_step() ? kUnStep : 0) | (sync_test::in_rerun() ? kUnRerun : 0) |
                                 (world_update::any_in_world() ? kUnWorld : 0) | (deferring() ? kUnDeferring : 0));
  e.op = t_mod_op;
  e.op_ret = t_mod_ret;
  void* frames[11] = {};
  const USHORT n = RtlCaptureStackBackTrace(1, 11, frames, nullptr);
  for (int k = 0; k < 10; ++k) e.stack[k] = k < n ? exe_rva(frames[k]) : 0;
  const uintptr_t type = r ? *reinterpret_cast<volatile const uintptr_t*>(r + 0x18) : 0;
  const int ret = g_unload(r, ctx, mgr);
  if (r && type && g_unload_repair) repair_after_unload(r, type, e.count);
  return ret;
}

// The load check (2026-12-28, 09-netcode.md "Which stage was loading"): every use of a record goes through +0x89fcc0
// (R, a2, a3, a4 -> bool), which returns at once when R's state has all of 0xff80000 ("loaded"); otherwise it sets the
// loading bit 0x20000000 and loads R through its type's vtable +0xd0. The fatal records (type +0x7f108a0 every time)
// reach it marked loaded with no object: a dependency unloaded at the previous match's end, taken again later. The
// unload repair above runs too early for them (they looked dead at their unload). So the check itself is guarded:
// for that type, loaded bits with no object and no load running are cleared first, and the game's own load runs.
// Off by default since 2026-12-29: that type's load can't make an object (only its create does, from the resource's
// data), so the first real run crashed in load stage 0 (+0xd4ba10). Off, such a record hits the game's own fatal error.
// ini [debug] res_load_guard=1: on.
constexpr uintptr_t kRvaLoadCheck = 0x89fcc0;
constexpr uint8_t kLoadCheckPrologue[16] = {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
                                            0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60};
constexpr uintptr_t kRvaFatalType = 0x7f108a0;  // R+0x18 of every fatal record so far
using LoadCheck_t = char(__fastcall*)(uintptr_t r, uintptr_t a2, uintptr_t a3, uintptr_t a4);
LoadCheck_t g_load_check = nullptr;
bool g_load_guard = true;
std::atomic<uint64_t> g_n_load_guarded{0};
std::string stack_str(int skip);
char __fastcall hook_load_check(uintptr_t r, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  uintptr_t type = 0, object = 0;
  uint32_t count = 0, state = 0;
  if (r && read_record(r, type, object, count, state) && !object && type == mem::rva(kRvaFatalType) &&
      (state & 0xff80000) == 0xff80000 && !(state & 0x20000000)) {
    auto* word = reinterpret_cast<volatile LONG*>(r + 0x10);
    LONG old = static_cast<LONG>(state);
    bool cleared = false;
    for (;;) {
      if ((old & 0xff80000) != 0xff80000 || (old & 0x20000000)) break;  // reloaded meanwhile, or a load started
      const LONG seen = InterlockedCompareExchange(word, old & ~0xff80000, old);
      if (seen == old) {
        cleared = true;
        break;
      }
      old = seen;
    }
    if (cleared) {
      const uint64_t n = ++g_n_load_guarded;
      if (n <= 50)
        RB_LOG("[res] record %llx at the load check marked loaded with no object (count %08x, state %08x, type +0x%x, "
               "thread %lu, %s): marked not loaded, so it loads now (%llu so far) |%s",
               (unsigned long long)r, count, state, static_cast<unsigned>(kRvaFatalType), GetCurrentThreadId(),
               sync_test::in_rerun() ? "re-run frame" : (sync_test::in_step() ? "in a step" : "outside steps"),
               (unsigned long long)n, stack_str(1).c_str());
    }
  }
  return g_load_check(r, a2, a3, a4);
}

// Diagnostic, logging only (2026-12-29, 09-netcode.md "How a record is found again"): the lookup by id +0xfb0f10
// (mgr, a2, id, desc -> handle H; H+8 = record) takes a reference on H's record without looking at its state. A
// record stays in its handles until it is freed, so an unloaded one still held by a plain reference can be found and
// taken again without a reload: the fatal records' state. Logs each lookup that returns a typed record whose
// pending count was 0 before the lookup (on the locked branch, top bit of *(H+0x20), the lookup itself adds
// +0x10001, so pending 1 there) and that is marked loaded or has no object (a fresh record from +0xfa1a00 has an
// object and stages to load). Names the branch, so a long session shows whether the fatal records come through here
// and which branch they take. Changes nothing. ini [debug] res_lookup_log=1: on (default off).
// The lookup is acquire_h (kRvaAcquireH), already hooked by hook_acq_h, which calls this after the original.
bool g_lookup_log = false;
std::atomic<uint64_t> g_n_lookup_dead{0}, g_n_lookup_dead_fatal_type{0};
bool read_handle(uintptr_t h, uintptr_t& r, uint32_t& word) {
  __try {
    r = *reinterpret_cast<volatile const uintptr_t*>(h + 8);
    const uintptr_t w = *reinterpret_cast<volatile const uintptr_t*>(h + 0x20);
    word = w ? *reinterpret_cast<volatile const uint32_t*>(w) : 0;
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
void log_lookup(uintptr_t h, uint32_t id) {
  uintptr_t r = 0, type = 0, object = 0;
  uint32_t count = 0, state = 0, word = 0;
  if (!h || !read_handle(h, r, word) || !r || !read_record(r, type, object, count, state) || !type) return;
  const bool locked = (word & 0x80000000u) != 0;
  const uint32_t pending = count >> 16;
  if (pending != (locked ? 1u : 0u)) return;
  if (object && (state & 0xff80000) != 0xff80000) return;
  const uint64_t n = ++g_n_lookup_dead;
  const uint32_t type_rva = exe_rva(reinterpret_cast<const void*>(type));
  const uint64_t nf = type_rva == kRvaFatalType ? ++g_n_lookup_dead_fatal_type : g_n_lookup_dead_fatal_type.load();
  if (n <= 100 || (type_rva == kRvaFatalType && nf <= 50))
    RB_LOG("[res] lookup of id %08x found unloaded record %llx (handle %llx, %s branch, word %08x; count %08x, state "
           "%08x, type +0x%x, object %llx; thread %lu, %s) (%llu so far, %llu of type +0x%x) |%s",
           id, (unsigned long long)r, (unsigned long long)h,
           locked ? "locked" : ((word & 0x10000000u) ? "0x10000000" : "plain"), word, count, state, type_rva,
           (unsigned long long)object, GetCurrentThreadId(),
           sync_test::in_rerun() ? "re-run frame" : (sync_test::in_step() ? "in a step" : "outside steps"),
           (unsigned long long)n, (unsigned long long)nf, static_cast<unsigned>(kRvaFatalType), stack_str(1).c_str());
}

// R+0x10 state at "loaded" with no object at R+0x20: what the fatal check at +0xfa251b stops on.
bool loaded_without_object(uintptr_t r) {
  if (!r) return false;
  const uint32_t st = *reinterpret_cast<volatile const uint32_t*>(r + 0x10);
  return (st & 0xff80000) == 0xff80000 && !*reinterpret_cast<volatile const uintptr_t*>(r + 0x20);
}
std::atomic<int> g_noobj_logged{0};
void check_handed_out(uintptr_t r, const char* how, void* ret) {
  if (!loaded_without_object(r) || g_noobj_logged.fetch_add(1) >= 50) return;
  RB_LOG("[res] handed out by %s from +0x%x: %llx marked loaded but no object (count %08x, thread %lu, %s%s) |%s", how,
         exe_rva(ret), (unsigned long long)r, count_word(r), GetCurrentThreadId(),
         sync_test::in_rerun() ? "re-run frame" : (sync_test::in_step() ? "in a step" : "outside steps"),
         deferring() ? ", deferring" : "", stack_str(2).c_str());
}

// Diagnostic: refcount calls during the save window from threads outside the world update while it
// runs on another thread (jobs the step hands out). Those aren't deferred/undone, so a rollback
// replays them: a release there would drop a reference twice. Keyed by (kind, caller RVA).
enum Kind : uint8_t { kDecLow, kDecHigh, kAcqId, kAcqH, kAddA, kAddB, kKinds };
const char* const kKindName[kKinds] = {"dec", "dec-high", "acquire-id", "acquire", "addref", "addref2"};
std::mutex g_off_m;
std::map<std::pair<uint8_t, uint32_t>, uint64_t> g_off;

void note_off_thread(Kind k, void* ret) {
  if (world_update::in_world() || !world_update::any_in_world()) return;
  {
    std::lock_guard lock(g_m);
    if (!g_window) return;
  }
  std::lock_guard lock(g_off_m);
  if (g_off.size() < 4096) ++g_off[{k, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ret) - mem::rva(0))}];
}

// Diagnostic: resources acquired from +0x31fc970 (Miyabi: its undo dropped the last reference of the
// old area's entity 12 s early). Every event on them is logged.
constexpr uintptr_t kWatchSite = 0x31fc970;
std::mutex g_watch_m;
std::vector<uintptr_t> g_watch;
std::atomic<int> g_watch_logged{0};
bool watched(uintptr_t r) {
  if (!r) return false;
  std::lock_guard lock(g_watch_m);
  return std::find(g_watch.begin(), g_watch.end(), r) != g_watch.end();
}
std::string stack_str(int skip) {
  void* frames[20] = {};
  const USHORT n = RtlCaptureStackBackTrace(skip, 20, frames, nullptr);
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
std::atomic<int> g_routine_logged{0}, g_dechigh_logged{0}, g_zero_logged{0};
void watch_log(const char* what, uintptr_t r, void* ret, const char* note = "") {
  // The per-frame take/return pair (+0x31fc970 / +0x31fc992) at the steady count 0x0001000x is logged
  // only now and then (every 64th); everything else in full, with a stack.
  const uint32_t c = count_word(r);
  const bool routine = (c == 0x00010001 || c == 0x00010002) &&
                       (!strcmp(what, "acquire") || !strcmp(what, "release(slot)") || !strcmp(what, "dec"));
  if (routine && (g_routine_logged.fetch_add(1) % 64) != 0) return;
  if (g_watch_logged.fetch_add(1) >= 20000) return;
  RB_LOG("[res] watch %llx: %s%s from +0x%llx, count %08x, thread %lu, %s%s%s |%s", (unsigned long long)r,
         routine ? "(routine, 1 in 64) " : "", what,
         (unsigned long long)(reinterpret_cast<uintptr_t>(ret) - mem::rva(0)), c, GetCurrentThreadId(),
         sync_test::in_step() ? "in a test step" : (world_update::any_in_world() ? "in a world update" : "between steps"),
         *note ? ", " : "", note, routine ? "" : stack_str(2).c_str());
}

int __fastcall hook_dec_low(uintptr_t r, uintptr_t ctx, uintptr_t mgr) {
  note_off_thread(kDecLow, _ReturnAddress());
  if (watched(r)) watch_log("dec", r, _ReturnAddress(), deferring() ? "deferred" : "real");
  if (r && deferring()) {
    std::lock_guard lock(g_m);
    if (g_window) {
      g_deferred.push_back({false, r, mgr, reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0), ring::latest()});
      ++g_n_deferred;
      if (!world_update::in_world()) ++g_n_outside_world;
      return static_cast<int>(count_word(r) & 0x7fff) - 1;  // what the caller would have seen
    }
  }
  return g_dec_low(r, ctx, mgr);
}

int __fastcall hook_dec_high(uintptr_t r, uintptr_t ctx, uintptr_t mgr) {
  note_off_thread(kDecHigh, _ReturnAddress());
  if (watched(r)) {
    watch_log("dec-high", r, _ReturnAddress(), deferring() ? "deferred" : "real");
  } else if (r) {
    // Every pending-count drop during a sync test (any resource), with a stack.
    bool win;
    {
      std::lock_guard lock(g_m);
      win = g_window;
    }
    // Drops to pending 0 always (own budget); the rest only inside a step (loader threads between steps
    // used up the whole budget before).
    const bool to_zero = ((count_word(r) >> 16) & 0x7fff) == 1;
    const bool in = sync_test::in_step() || world_update::any_in_world();
    if (win && to_zero && g_zero_logged.fetch_add(1) < 20000)
      RB_LOG("[res] dec-high TO PENDING 0 %llx from +0x%llx, count %08x, thread %lu, %s, %s |%s", (unsigned long long)r,
             (unsigned long long)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0)), count_word(r),
             GetCurrentThreadId(),
             sync_test::in_step() ? "in a test step" : (world_update::any_in_world() ? "in a world update" : "between steps"),
             deferring() ? "deferred" : "real", stack_str(1).c_str());
    else if (win && in && g_dechigh_logged.fetch_add(1) < 20000)
      RB_LOG("[res] dec-high %llx from +0x%llx, count %08x, thread %lu, %s, %s |%s", (unsigned long long)r,
             (unsigned long long)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0)), count_word(r),
             GetCurrentThreadId(),
             sync_test::in_step() ? "in a test step" : (world_update::any_in_world() ? "in a world update" : "between steps"),
             deferring() ? "deferred" : "real", stack_str(1).c_str());
  }
  if (r && deferring()) {
    std::lock_guard lock(g_m);
    if (g_window) {
      g_deferred.push_back({true, r, mgr, reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0), ring::latest()});
      ++g_n_deferred;
      if (!world_update::in_world()) ++g_n_outside_world;
      return static_cast<int>((count_word(r) >> 16) & 0x7fff) - 1;
    }
  }
  return g_dec_high(r, ctx, mgr);
}

bool rolled_back(uintptr_t p) {
  uintptr_t base = 0, end = 0, wrapper = 0;
  if (battle_heap::region(base, end, wrapper) && p >= base && p < end) return true;
  return page_cow::restores(p);
}

void __fastcall hook_sp_decref(uintptr_t c) {
  if (c && g_sp_defer && deferring() && !rolled_back(c)) {
    if (sync_test::born_in_cycle(c)) {
      ++g_n_sp_born;
    } else {
      std::lock_guard lock(g_m);
      if (g_window) {
        g_sp_deferred.push_back({c, reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0), ring::latest()});
        ++g_n_sp_deferred;
        const int uses = *reinterpret_cast<const int*>(c + 8);
        if (uses <= 1 && g_sp_logged.fetch_add(1) < 2000)
          RB_LOG("[res] shared release deferred on %llx: uses %d (last), vtbl +0x%llx, from +0x%llx, thread %lu, %s",
                 (unsigned long long)c, uses,
                 (unsigned long long)(*reinterpret_cast<const uintptr_t*>(c) - mem::rva(0)),
                 (unsigned long long)(reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0)), GetCurrentThreadId(),
                 sync_test::in_step() ? "in a test step" : "in a world update");
        return;
      }
    }
  }
  g_sp_decref(c);
}

uintptr_t* __fastcall hook_sp_lock(uintptr_t* w, uintptr_t* out) {
  uintptr_t* r = g_sp_lock(w, out);
  const uintptr_t c = out ? out[1] : 0;
  if (c && g_sp_defer && deferring() && !rolled_back(c) && !sync_test::born_in_cycle(c)) {
    std::lock_guard lock(g_m);
    if (g_window) {
      g_sp_acquired.push_back({c, reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0), ring::latest()});
      ++g_n_sp_locks;
    }
  }
  return r;
}

void undo_sp_locks(std::vector<SpDeferred>& v) {
  for (const auto& e : v) {
    if (*reinterpret_cast<const int*>(e.c + 8) <= 1 && g_sp_logged.fetch_add(1) < 2000)
      RB_LOG("[res] undoing a lock takes the last use of shared %llx (lock from +0x%llx)", (unsigned long long)e.c,
             (unsigned long long)e.ret);
    g_sp_decref(e.c);
  }
  g_n_sp_lock_undone += v.size();
}

void commit_sp(std::vector<SpDeferred>& v) {
  for (const auto& e : v) {
    const int uses = *reinterpret_cast<const int*>(e.c + 8);
    if (uses == 1) {
      ++g_n_sp_destroyed;
      if (g_sp_logged.fetch_add(1) < 2000)
        RB_LOG("[res] commit drops the last use of shared %llx (vtbl +0x%llx; release from +0x%llx)",
               (unsigned long long)e.c, (unsigned long long)(*reinterpret_cast<const uintptr_t*>(e.c) - mem::rva(0)),
               (unsigned long long)e.ret);
    }
    g_sp_decref(e.c);
    area_task::on_commit(e.c, e.frame);
  }
  g_n_sp_committed += v.size();
}

// Resource get-or-create (+0xfb2660, mgr, ctx, loader, desc, flag, existing, key) -> R with a reference
// taken; the game drops it with +0x89f750 (R, ctx, mgr) -> dec_high. 2026-12-16, Miyabi transition: the
// camera sequence script makes stage resources through it (+0x2cf1100 <- +0x2cee6a0 <- +0x3739de0 <-
// +0x30133f4 <- sequence VM +0x3985836). It wasn't hooked: pass A's reference stayed after the load (its
// holder was rolled back), 36 such 0x3f8 resources in heap +0x1470 outlived the test and the stage
// (orphans), and the transition's mesh drew on the next stage. Results in a step are journaled; a load
// releases those of the dropped frames at the next save (like g_undo). Acquires the call makes inside
// (the new resource's dependencies, released by its destructor) aren't journaled, and a call nested in a
// hooked acquire is left to that acquire's journal.
constexpr uintptr_t kRvaResGet = 0xfb2660;
constexpr uint8_t kResGetPrologue[21] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
                                         0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x28, 0xFF, 0xFF, 0xFF};
// Second get-or-create (+0xfb23f0, same arguments), from pools via +0xfb3320; the asset request path
// (+0x380cf37 -> +0x8a1d90 -> here) and 16 other callers. Same run: 23 more orphaned 0x3f8 resources.
constexpr uintptr_t kRvaResGet2 = 0xfb23f0;
constexpr uint8_t kResGet2Prologue[20] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41,
                                          0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xF8, 0x01, 0x00, 0x00};
constexpr uintptr_t kRvaResDrop = 0x89f750;
constexpr uint8_t kResDropPrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
                                          0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
using ResGet_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using ResDrop_t = uint64_t(__fastcall*)(uintptr_t r, uintptr_t ctx, uintptr_t mgr);
ResGet_t g_res_get = nullptr;
ResGet_t g_res_get2 = nullptr;
ResDrop_t g_res_drop = nullptr;
struct GetRef {
  uintptr_t r, mgr, ret;
  uint64_t frame = 0;
};
std::vector<GetRef> g_got;       // in the window
std::vector<GetRef> g_got_undo;  // dropped by a load, released at the next save / close
std::atomic<uint64_t> g_n_got{0}, g_n_got_undone{0}, g_n_got_destroyed{0};
thread_local int t_in_get = 0, t_in_acq = 0;

// Plain resource reference increments (2026-12-17, data_watch on a resource the transition's asset requests
// get): FUN_143733890(R) (+0x10001: pending + refs; e.g. from +0x39217e1 every frame) and FUN_140faa830(arr,
// items, n) (appends n resources, refs + 1 each; from +0xfaa7cc). Pass A's increments stayed after the
// load while its deferred releases were dropped: the count only grew, the request resources never died.
// Journaled in steps like gets; a load undoes them (and the gets) per resource only as far as it dropped
// deferred releases of the same kind on it (dec_high for +0x10001 and gets, dec_low for +1), after the
// slot acquires it undoes took their share: a reference pass A took and gave back. The unpaired get undo
// before this destroyed a resource pass B's sequence list still held (crash +0x303f483, R+0x18 null).
constexpr uintptr_t kRvaResIncHigh = 0x3733890;
constexpr uint8_t kResIncHighPrologue[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9};
constexpr uintptr_t kRvaResAppend = 0xfaa830;
constexpr uint8_t kResAppendPrologue[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
                                            0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
using ResIncHigh_t = void(__fastcall*)(uintptr_t r);
using ResAppend_t = uint64_t(__fastcall*)(uintptr_t arr, uintptr_t* items, uint32_t n);
ResIncHigh_t g_res_inc_high = nullptr;
ResAppend_t g_res_append = nullptr;
struct IncRef {
  uintptr_t r;
  bool high;
  uintptr_t ret;
  uint64_t frame = 0;
  uintptr_t holder = 0;  // the array of an append (+0xfaa830); 0 = unknown
};
struct IncUndo {
  uintptr_t r, mgr;
  bool high;
  uint8_t why = 0;   // 0 paired with a dropped release, 1 get on a resource made in a dropped frame,
                     // 2 append to a rolled-back array, 3 increment on a resource made in a dropped frame
  uint32_t ret = 0;  // caller RVA of the increment / get
};
std::vector<IncRef> g_incs;        // in the window
std::vector<IncUndo> g_inc_undo;   // paired at a load, undone at the next save / close
std::atomic<uint64_t> g_n_incs{0}, g_n_inc_undone{0}, g_n_inc_unpaired{0}, g_n_got_unpaired{0};

// Resources a step's get created (count 0x00010001 right after it), by frame (2026-12-17, Miyabi mesh: 80
// of the transition's 0x3f8 asset objects that pass A created were still alive at A.P.O.). A resource made
// in frames a load drops is in none of the restored state, so what pass A's still-held references on it
// were taken for (request blocks in the battle heap ...) is gone: the load undoes those too, not only
// the ones it can pair with dropped releases. The sequence list's gets (+0x301cd77) are left out (an
// unpaired undo of those destroyed a resource pass B's list held: crash +0x303f483). Ini res_born_undo.
struct Born {
  uint64_t frame;
  uintptr_t mgr, ret;
};
std::unordered_map<uintptr_t, Born> g_born;  // under g_m
bool g_born_undo = true;
std::atomic<uint64_t> g_n_born{0}, g_n_born_got{0}, g_n_born_inc{0}, g_n_born_lowered{0};
// Unpaired entries by (kind, caller, made in the dropped frames), for the stats.
std::map<std::tuple<int, uint32_t, bool>, uint64_t> g_unpaired_by;  // under g_m
bool g_holder_undo = true;  // ini res_holder_undo
std::atomic<uint64_t> g_n_holder_inc{0};
// Diagnostic: per resource, the references a load left in place (no release to pair, holder unknown):
// logged at stop and again later (after a stage change) with the count word, to see which ones outlive
// the stage.
struct Left {
  uint32_t n[3] = {};
  uint32_t ret[3] = {};
};
std::unordered_map<uintptr_t, Left> g_left;  // under g_m
void note_unpaired(uintptr_t r, int kind, uint32_t ret) {
  if (g_left.size() >= 4096 && !g_left.count(r)) return;
  Left& l = g_left[r];
  ++l.n[kind];
  l.ret[kind] = ret;
}
bool read_u32(uintptr_t p, uint32_t& v) {
  __try {
    v = *reinterpret_cast<volatile uint32_t*>(p);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
void log_left(const char* when) {
  std::vector<std::pair<uintptr_t, Left>> v;
  {
    std::lock_guard lock(g_m);
    v.assign(g_left.begin(), g_left.end());
  }
  RB_LOG("[res] %s: %zu resources had references a load left in place (no release to pair)", when, v.size());
  int shown = 0;
  for (const auto& [r, l] : v) {
    if (shown >= 80) break;
    uint32_t c = 0;
    const bool ok = read_u32(r, c);
    ++shown;
    RB_LOG("[res]   %llx count %s%08x: gets %u (+0x%x), incs %u (+0x%x), appends %u (+0x%x)", (unsigned long long)r,
           ok ? "" : "unreadable ", c, l.n[0], l.ret[0], l.n[1], l.ret[1], l.n[2], l.ret[2]);
  }
}
DWORD WINAPI left_later(void*) {
  Sleep(20000);
  log_left("20 s after the test stopped");
  Sleep(25000);
  log_left("45 s after the test stopped");
  return 0;
}

void journal(uintptr_t s, uintptr_t mgr, void* ret) {
  if (s) check_handed_out(*reinterpret_cast<const uintptr_t*>(s + 8), "acquire", ret);
  if (t_in_get > 0) return;  // a dependency of a resource +0xfb2660 is making
  if (s) {
    const uintptr_t r = *reinterpret_cast<const uintptr_t*>(s + 8);
    if (reinterpret_cast<uintptr_t>(ret) - mem::rva(0) == kWatchSite) {
      std::lock_guard lock(g_watch_m);
      if (std::find(g_watch.begin(), g_watch.end(), r) == g_watch.end() && g_watch.size() < 64) g_watch.push_back(r);
    }
    if (watched(r)) {
      char note[64];
      sprintf_s(note, "slot %llx, %s", (unsigned long long)s, deferring() ? "journaled" : "not journaled");
      watch_log("acquire", r, ret, note);
    }
  }
  if (!s || !deferring()) return;
  std::lock_guard lock(g_m);
  if (!g_window) return;
  g_acquired.push_back({s, mgr, *reinterpret_cast<const uintptr_t*>(s + 8), reinterpret_cast<uintptr_t>(ret) - mem::rva(0),
                        ring::latest()});
  ++g_n_acquired;
}

uintptr_t __fastcall hook_acq_id(uintptr_t mgr, uintptr_t ctx, uintptr_t id, uintptr_t a4, uintptr_t a5,
                                 uintptr_t a6) {
  note_off_thread(kAcqId, _ReturnAddress());
  ++t_in_acq;
  const uintptr_t s = g_acq_id(mgr, ctx, id, a4, a5, a6);
  --t_in_acq;
  journal(s, mgr, _ReturnAddress());
  return s;
}

uintptr_t __fastcall hook_acq_h(uintptr_t mgr, uintptr_t ctx, uintptr_t id, uintptr_t a4, uintptr_t a5,
                                uintptr_t a6) {
  note_off_thread(kAcqH, _ReturnAddress());
  ++t_in_acq;
  const uintptr_t s = g_acq_h(mgr, ctx, id, a4, a5, a6);
  --t_in_acq;
  journal(s, mgr, _ReturnAddress());
  if (g_lookup_log) log_lookup(s, static_cast<uint32_t>(id));
  return s;
}

// Diagnostic: why gets in a test step weren't journaled, per caller (first few logged with R's heap).
std::atomic<int> g_get_why_logged{0};
void note_get(uintptr_t r, void* ret, const char* why) {
  if (!r || !sync_test::in_step() || g_get_why_logged.fetch_add(1) >= 120) return;
  alloc_track::Block b;
  const bool f = alloc_track::find(r, b);
  char where[160] = "untracked";
  if (f) sprintf_s(where, "heap +0x%x block %llx +0x%llx size 0x%zx", alloc_track::heap_offset(b.heap),
                   (unsigned long long)b.base, (unsigned long long)(r - b.base), b.size);
  RB_LOG("[res] get from +0x%llx -> %llx (%s): %s, count %08x",
         (unsigned long long)(reinterpret_cast<uintptr_t>(ret) - mem::rva(0)), (unsigned long long)r, where, why,
         count_word(r));
}

void journal_get(uintptr_t r, uintptr_t mgr, void* ret) {
  // Diagnostic (2026-12-17): watch the count word of the first two resources the asset request path
  // (+0x8a1d90 -> +0x8a1e21) gets in a test step, to see what else takes references on them in pass A.
  static std::atomic<int> s_armed{0};
  if (false && r && sync_test::in_step() && reinterpret_cast<uintptr_t>(ret) - mem::rva(0) == 0x8a1e21 && data_watch::enabled() &&
      s_armed.load() < 2 && s_armed.fetch_add(1) < 2) {
    char label[48];
    sprintf_s(label, "count of resource %llx", (unsigned long long)r);
    data_watch::arm(r, label);
  }
  if (r && sync_test::in_step()) {
    if (t_in_acq) note_get(r, ret, "nested in an acquire, not journaled");
    else if (t_in_get) note_get(r, ret, "nested in a get, not journaled");
    else if (!deferring()) note_get(r, ret, "not deferring, not journaled");
    else if (rolled_back(r)) note_get(r, ret, "in a rolled-back heap, not journaled");
    else note_get(r, ret, "journaled");
  }
  if (r && t_in_acq == 0 && t_in_get == 0 && deferring() && !rolled_back(r)) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(ret) - mem::rva(0);
    const bool fresh = count_word(r) == 0x00010001;
    std::lock_guard lock(g_m);
    if (g_window) {
      g_got.push_back({r, mgr, at, ring::latest()});
      ++g_n_got;
      if (fresh && at != 0x301cd77 && g_born.find(r) == g_born.end()) {
        g_born[r] = {ring::latest(), mgr, at};
        ++g_n_born;
      }
    }
  }
}

uintptr_t __fastcall hook_res_get(uintptr_t mgr, uintptr_t ctx, uintptr_t loader, uintptr_t desc, uintptr_t flag,
                                  uintptr_t existing, uintptr_t key) {
  ++t_in_get;
  const uintptr_t r = g_res_get(mgr, ctx, loader, desc, flag, existing, key);
  --t_in_get;
  journal_get(r, mgr, _ReturnAddress());
  return r;
}

uintptr_t __fastcall hook_res_get2(uintptr_t mgr, uintptr_t ctx, uintptr_t a3, uintptr_t a4, uintptr_t a5,
                                   uintptr_t a6, uintptr_t a7) {
  ++t_in_get;
  const uintptr_t r = g_res_get2(mgr, ctx, a3, a4, a5, a6, a7);
  --t_in_get;
  journal_get(r, mgr, _ReturnAddress());
  return r;
}

void journal_inc(uintptr_t r, bool high, void* ret, uintptr_t holder = 0) {
  if (!r || t_in_acq || t_in_get || !deferring() || rolled_back(r)) return;
  std::lock_guard lock(g_m);
  if (!g_window) return;
  g_incs.push_back({r, high, reinterpret_cast<uintptr_t>(ret) - mem::rva(0), ring::latest(), holder});
  ++g_n_incs;
}

void __fastcall hook_res_inc_high(uintptr_t r) {
  g_res_inc_high(r);
  journal_inc(r, true, _ReturnAddress());
}

uint64_t __fastcall hook_res_append(uintptr_t arr, uintptr_t* items, uint32_t n) {
  uintptr_t copy[64];
  const uint32_t k = n < 64 ? n : 64;
  for (uint32_t i = 0; i < k; ++i) copy[i] = items ? items[i] : 0;
  const uint64_t ok = g_res_append(arr, items, n);
  if (ok & 0xff)
    for (uint32_t i = 0; i < k; ++i) journal_inc(copy[i], false, _ReturnAddress(), arr);
  return ok;
}

// The resource manager the game passes to releases (FUN_1439b9bc0: FUN_14089f750(r, 0, *(+0x5dad680) + 0x208)),
// for undos that have none from a paired release.
uintptr_t default_mgr() {
  const uintptr_t app = *reinterpret_cast<const uintptr_t*>(mem::rva(0x5dad680));
  return app ? *reinterpret_cast<const uintptr_t*>(app + 0x208) : 0;
}
uint64_t g_n_inc_kept = 0, g_n_inc_kept_logged = 0;
// dec_high on count c would drop pending to 0 while other references remain (refs > 1). The last reference
// (refs 1) is a full destroy, which is what an undo on a resource pass A made is for.
bool unloads_in_use(uint32_t c) { return ((c >> 16) & 0x7fff) == 1 && (c & 0x7fff) > 1; }
void undo_incs(std::vector<IncUndo>& v) {
  const uintptr_t dm = default_mgr();
  static const char* const kWhy[4] = {"paired", "get, made in a dropped frame", "append, rolled-back array",
                                      "increment, made in a dropped frame"};
  for (auto e : v) {
    if (!e.mgr) e.mgr = dm;
    // Never take a resource that others still reference to pending 0 from here: that unloads its
    // dependencies (+0xf9d270) while it's in use, and a dead dependency slot crashed it (+0xfa4d24, 2026-12-17 arcade run, during
    // the save after a deep cycle). Leave the reference instead (a leak at worst).
    if (e.high && unloads_in_use(count_word(e.r))) {
      ++g_n_inc_kept;
      if (g_n_inc_kept_logged++ < 100)
        RB_LOG("[res] undo of a pending reference on %llx would unload it (count %08x; %s, from +0x%x): kept",
               (unsigned long long)e.r, count_word(e.r), kWhy[e.why & 3], e.ret);
      continue;
    }
    // A loader thread may have taken the pending count down for real since (it isn't deferred): then
    // only the reference is left to give back.
    const bool high = e.high && ((count_word(e.r) >> 16) & 0x7fff) > 0;
    if (e.high && !high) ++g_n_born_lowered;
    ModOp op("undo of an increment", e.ret);
    (high ? g_dec_high : g_dec_low)(e.r, 0, e.mgr);
  }
  g_n_inc_undone += v.size();
}

void undo_gets(std::vector<GetRef>& v) {
  static int logged = 0, logged_new = 0;
  for (const auto& e : v) {
    const uint32_t c = count_word(e.r);
    const bool last = (c & 0x7fff) <= 1;
    if (last) ++g_n_got_destroyed;
    const bool born = orphans::is_orphan(e.r) || e.ret != 0x301cd77;
    // the shared ones (+0x301cd77, counts ~0xb) filled the log; the others get their own budget
    if (born ? logged_new < 200 : logged < 20) {
      ++(born ? logged_new : logged);
      RB_LOG("[res] load undoes a resource get on %llx (count %08x%s%s; get from +0x%llx)", (unsigned long long)e.r, c,
             orphans::is_orphan(e.r) ? ", made in the pass" : "", last ? ", last reference: destroys it" : "", (unsigned long long)e.ret);
    }
    if (unloads_in_use(c)) {
      ++g_n_inc_kept;
      if (g_n_inc_kept_logged++ < 100)
        RB_LOG("[res] undo of a resource get on %llx would unload it in use (count %08x; get from +0x%llx): kept",
               (unsigned long long)e.r, c, (unsigned long long)e.ret);
      continue;
    }
    ModOp op("undo of a get", e.ret);
    g_res_drop(e.r, 0, e.mgr);
  }
  g_n_got_undone += v.size();
}

uintptr_t __fastcall hook_addref_a(uintptr_t s, uintptr_t ctx, uintptr_t mgr, uintptr_t a4, uintptr_t a5,
                                   uintptr_t a6) {
  note_off_thread(kAddA, _ReturnAddress());
  const uintptr_t ok = g_addref_a(s, ctx, mgr, a4, a5, a6);
  if (ok & 0xff) journal(s, mgr, _ReturnAddress());
  return ok;
}

uintptr_t __fastcall hook_addref_b(uintptr_t s, uintptr_t ctx, uintptr_t mgr, uintptr_t a4, uintptr_t a5,
                                   uintptr_t a6) {
  note_off_thread(kAddB, _ReturnAddress());
  const uintptr_t ok = g_addref_b(s, ctx, mgr, a4, a5, a6);
  if (ok & 0xff) journal(s, mgr, _ReturnAddress());
  return ok;
}

template <class F>
bool hook(uintptr_t rva, const uint8_t* pro, size_t n, const char* what, void* detour, F* orig) {
  if (!build::prologue_matches(rva, pro, n, what)) return false;
  void* target = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(target, detour, reinterpret_cast<void**>(orig)) == MH_OK && rb::hooking::enable(target) == MH_OK;
}

void __fastcall hook_release(uintptr_t sl, uintptr_t ctx, uintptr_t mgr) {
  if (sl) {
    const uintptr_t r = *reinterpret_cast<const uintptr_t*>(sl + 8);
    if (watched(r)) {
      char note[64];
      sprintf_s(note, "slot %llx (+0x20 %llx)", (unsigned long long)sl,
                (unsigned long long)*reinterpret_cast<const uintptr_t*>(sl + 0x20));
      watch_log("release(slot)", r, _ReturnAddress(), note);
    }
  }
  g_release_orig(sl, ctx, mgr);
}

// Performs deferred releases and undone acquires (outside the lock: they can destroy resources,
// which may release more).
// Diagnostic: a committed release that drops a resource's last reference (both counts 0 after it).
int g_last_ref_logged = 0;
void note_last(uintptr_t r, bool high, const char* what, uintptr_t ret) {
  if (!r || g_last_ref_logged >= 5000) return;
  const uint32_t c = count_word(r);
  const uint32_t lo = c & 0x7fff, hi = (c >> 16) & 0x7fff;
  const bool last = high ? (hi == 1 && lo == 0) : (lo == 1 && hi == 0);
  if (!last) return;
  ++g_last_ref_logged;
  RB_LOG("[res] commit drops the last reference of %llx (%s from +0x%llx; count %08x)", (unsigned long long)r, what,
         (unsigned long long)ret, c);
}
void commit(std::vector<Deferred>& d, std::vector<Acquired>& undo) {
  for (const auto& e : d) {
    if (watched(e.r)) watch_log(e.high ? "commit deferred dec-high" : "commit deferred dec", e.r, reinterpret_cast<void*>(mem::rva(e.ret)));
    note_last(e.r, e.high, e.high ? "deferred dec-high" : "deferred release", e.ret);
    if (e.high && ((count_word(e.r) >> 16) & 0x7fff) == 1 && g_zero_logged.fetch_add(1) < 20000)
      RB_LOG("[res] commit takes %llx to pending 0 (deferred dec-high from +0x%llx; count %08x)", (unsigned long long)e.r,
             (unsigned long long)e.ret, count_word(e.r));
    ModOp op(e.high ? "commit of a deferred dec-high" : "commit of a deferred dec", e.ret);
    (e.high ? g_dec_high : g_dec_low)(e.r, 0, e.mgr);
  }
  g_n_committed += d.size();
  // A slot the rolled-back pass took and released again in the same step has been dismantled (only the
  // count drop was deferred, then dropped by the load): S+0x20 null or S reused for another resource.
  // Drop that reference on the resource itself (Miyabi crash at +0xfa4c38 reading S+0x20).
  for (const auto& e : undo) {
    if (watched(e.r)) {
      char note[96];
      sprintf_s(note, "slot %llx: +0x20 %llx, +8 %llx", (unsigned long long)e.s,
                (unsigned long long)*reinterpret_cast<const uintptr_t*>(e.s + 0x20),
                (unsigned long long)*reinterpret_cast<const uintptr_t*>(e.s + 8));
      watch_log("undo acquire", e.r, reinterpret_cast<void*>(mem::rva(e.ret)), note);
    }
    const uintptr_t st = *reinterpret_cast<const uintptr_t*>(e.s + 0x20);
    const uintptr_t r = *reinterpret_cast<const uintptr_t*>(e.s + 8);
    if (st && r == e.r) {
      note_last(e.r, false, "undo of an acquire", e.ret);
      ModOp op("undo of an acquire", e.ret);
      g_release(e.s, 0, e.mgr);
    } else if (e.r) {
      auto it = g_dropped.find(e.r);
      if (it != g_dropped.end() && it->second > 0) {
        --it->second;
        note_last(e.r, false, "undo of an acquire (dead slot)", e.ret);
        ModOp op("undo of an acquire (dead slot)", e.ret);
        g_dec_low(e.r, 0, e.mgr);
        ++g_n_dead_slots;
      } else {
        // Its release in the rolled-back pass was real (not deferred): the reference is gone already
        // (Miyabi: decrementing here destroyed the old area's entity 12 s early).
        ++g_n_dead_skipped;
      }
    }
  }
  g_n_undone += undo.size();
}
}  // namespace

bool install() {
  if (!build::supported() || !world_update::install()) return false;
  g_off_defer = config::get_int(L"debug", L"res_off_thread", 1) != 0;
  if (!build::prologue_matches(kRvaRelease, kReleasePrologue, sizeof(kReleasePrologue), "resource release"))
    return false;
  g_release = reinterpret_cast<Release_t>(mem::rva(kRvaRelease));
  {  // logging-only hook (watched resources); calls through g_release reach it too
    void* t = reinterpret_cast<void*>(mem::rva(kRvaRelease));
    if (MH_CreateHook(t, reinterpret_cast<void*>(&hook_release), reinterpret_cast<void**>(&g_release_orig)) != MH_OK ||
        rb::hooking::enable(t) != MH_OK)
      return false;
  }
  const bool ok =
      hook(kRvaDecLow, kDecLowPrologue, sizeof(kDecLowPrologue), "resource dec", &hook_dec_low, &g_dec_low) &&
      hook(kRvaDecHigh, kDecHighPrologue, sizeof(kDecHighPrologue), "resource dec pending", &hook_dec_high,
           &g_dec_high) &&
      hook(kRvaAcquireId, kAcquireIdPrologue, sizeof(kAcquireIdPrologue), "resource acquire by id", &hook_acq_id,
           &g_acq_id) &&
      hook(kRvaAcquireH, kAcquireHPrologue, sizeof(kAcquireHPrologue), "resource acquire", &hook_acq_h, &g_acq_h) &&
      hook(kRvaAddRefA, kAddRefAPrologue, sizeof(kAddRefAPrologue), "resource addref", &hook_addref_a,
           &g_addref_a) &&
      hook(kRvaAddRefB, kAddRefBPrologue, sizeof(kAddRefBPrologue), "resource addref 2", &hook_addref_b,
           &g_addref_b);
  g_sp_defer = config::get_int(L"debug", L"sp_defer", 1) != 0;
  if (ok && g_sp_defer)
    g_sp_defer = hook(kRvaSpDecref, kSpDecrefPrologue, sizeof(kSpDecrefPrologue), "shared_ptr release", &hook_sp_decref,
                      &g_sp_decref);
  RB_LOG("[res] shared_ptr releases outside the rolled-back heaps: %s", g_sp_defer ? "deferred in steps" : "not deferred");
  g_born_undo = config::get_int(L"debug", L"res_born_undo", 1) != 0;
  g_unload_repair = config::get_int(L"debug", L"res_unload_repair", 1) != 0;
  g_load_guard = config::get_int(L"debug", L"res_load_guard", 0) != 0;
  g_holder_undo = config::get_int(L"debug", L"res_holder_undo", 1) != 0;
  if (ok && config::get_int(L"debug", L"res_get_undo", 0)) {
    const bool gd = build::prologue_matches(kRvaResDrop, kResDropPrologue, sizeof(kResDropPrologue), "resource drop");
    if (gd) g_res_drop = reinterpret_cast<ResDrop_t>(mem::rva(kRvaResDrop));
    const bool gg = gd && hook(kRvaResGet, kResGetPrologue, sizeof(kResGetPrologue), "resource get-or-create",
                               &hook_res_get, &g_res_get);
    const bool gg2 = gd && hook(kRvaResGet2, kResGet2Prologue, sizeof(kResGet2Prologue), "resource get-or-create 2",
                                &hook_res_get2, &g_res_get2);
    const bool gi = hook(kRvaResIncHigh, kResIncHighPrologue, sizeof(kResIncHighPrologue), "resource addref (pending)",
                         &hook_res_inc_high, &g_res_inc_high);
    const bool ga = hook(kRvaResAppend, kResAppendPrologue, sizeof(kResAppendPrologue), "resource array append",
                         &hook_res_append, &g_res_append);
    RB_LOG("[res] resource increments in steps: +0x3733890 %s, +0xfaa830 %s", gi ? "journaled" : "NOT hooked",
           ga ? "journaled" : "NOT hooked");
    RB_LOG("[res] resource gets in steps: %s (+0xfb2660 %s, +0xfb23f0 %s)",
           gg || gg2 ? "journaled, released after loads" : "NOT hooked", gg ? "ok" : "FAILED", gg2 ? "ok" : "FAILED");
  }
  if (g_sp_defer && config::get_int(L"debug", L"sp_lock_undo", 1)) {
    const bool lk = hook(kRvaSpLock, kSpLockPrologue, sizeof(kSpLockPrologue), "weak_ptr lock", &hook_sp_lock, &g_sp_lock);
    RB_LOG("[res] weak_ptr locks in steps: %s", lk ? "journaled, undone with the releases a load drops" : "NOT hooked");
  }
  if (ok) {
    const bool un = hook(kRvaUnload, kUnloadPrologue, sizeof(kUnloadPrologue), "resource unload", &hook_unload, &g_unload);
    RB_LOG("[res] resource unload history %s; records taken again during their unload %s", un ? "kept (logged with the game's object-pointer fatal error)" : "NOT hooked",
           un && g_unload_repair ? "reloaded" : "left alone");
    if (g_load_guard) {
      const bool lc = hook(kRvaLoadCheck, kLoadCheckPrologue, sizeof(kLoadCheckPrologue), "resource load check",
                           &hook_load_check, &g_load_check);
      RB_LOG("[res] load check guard (type +0x%x, loaded with no object: loaded again) %s",
             static_cast<unsigned>(kRvaFatalType), lc ? "ok" : "FAILED");
    }
    g_lookup_log = config::get_int(L"debug", L"res_lookup_log", 0) != 0;
    if (g_lookup_log) RB_LOG("[res] lookup log (records found again after their unload) on, in the acquire hook");
  }
  g_active = ok;
  RB_LOG("[res] resource refcount hooks %s (job threads during the world update %s)", ok ? "ok" : "FAILED",
         g_off_defer ? "deferred too" : "not deferred");
  return ok;
}

bool active() { return g_active; }

void log_record(uintptr_t r, uintptr_t entry) {
  if (!r) return;
  const auto* w = reinterpret_cast<const uintptr_t*>(r);
  const uintptr_t type = w[3];
  RB_LOG("[res] fatal record %llx: count %08x, state %08x, type %llx (+0x%x), object %llx; %s; list entry %llx %s",
         (unsigned long long)r, count_word(r), *reinterpret_cast<const uint32_t*>(r + 0x10), (unsigned long long)type,
         exe_rva(reinterpret_cast<const void*>(type)),
         (unsigned long long)w[4], rolled_back(r) ? "in rolled-back memory" : "not rolled back",
         (unsigned long long)entry, entry ? (rolled_back(entry) ? "in rolled-back memory" : "not rolled back") : "");
  const uint64_t n = g_n_unloads.load();
  const uint64_t from = n > kUnloadRing ? n - kUnloadRing : 0;
  int found = 0;
  const uint32_t now = GetTickCount();
  for (uint64_t i = n; i-- > from && found < 8;) {
    const UnloadEv& e = g_unloads[i & (kUnloadRing - 1)];
    if (e.r != r) continue;
    ++found;
    char st[160] = "";
    int len = 0;
    for (int k = 0; k < 10; ++k)  // 0 = a frame outside the exe (the mod's hooks), left out
      if (e.stack[k]) len += sprintf_s(st + len, sizeof st - len, " +0x%x", e.stack[k]);
    RB_LOG("[res] fatal:   unloaded %u ms ago (count %08x before), thread %lu, frame %llu, %s%s%s%s%s |%s", now - e.ms, e.count,
           e.tid, (unsigned long long)e.frame,
           e.flags & kUnRerun ? "re-run frame" : (e.flags & kUnStep ? "in a step" : "outside steps"),
           e.flags & kUnWorld ? ", in a world update" : "", e.flags & kUnDeferring ? ", deferring" : "",
           e.op ? ", by the mod: " : ", by the game", e.op ? e.op : "", st);
    if (e.op) RB_LOG("[res] fatal:     (journaled from +0x%x)", e.op_ret);
  }
  if (!found)
    RB_LOG("[res] fatal:   no unload of it among the last %llu (%llu in all)", (unsigned long long)(n - from), (unsigned long long)n);
  RB_LOG("[res] fatal: records taken again during their unload and marked not loaded so far: %llu; at the load check: %llu",
         (unsigned long long)g_n_repaired.load(), (unsigned long long)g_n_load_guarded.load());
  if (g_lookup_log)
    RB_LOG("[res] fatal: lookups that found an unloaded record: %llu (type +0x%x: %llu)",
           (unsigned long long)g_n_lookup_dead.load(), static_cast<unsigned>(kRvaFatalType),
           (unsigned long long)g_n_lookup_dead_fatal_type.load());
}

void save(bool quiet) {
  if (!g_active) return;
  std::vector<Deferred> d;
  std::vector<Acquired> undo;
  std::vector<SpDeferred> sp, sp_undo;
  std::vector<GetRef> got_undo;
  std::vector<IncUndo> inc_undo;
  size_t acquired;
  {
    std::lock_guard lock(g_m);
    // Frames no load can return to any more (depth 1: every earlier step) are committed.
    const uint64_t before = ring::oldest();
    take_older(g_deferred, d, before);
    take_older(g_sp_deferred, sp, before);
    {
      std::vector<SpDeferred> settled;
      take_older(g_sp_acquired, settled, before);  // part of the kept timeline now
    }
    sp_undo.swap(g_sp_undo);
    {
      std::vector<GetRef> settled;
      take_older(g_got, settled, before);
    }
    got_undo.swap(g_got_undo);
    {
      std::vector<IncRef> settled;
      take_older(g_incs, settled, before);
    }
    inc_undo.swap(g_inc_undo);
    for (auto b = g_born.begin(); b != g_born.end();)  // part of the kept timeline now
      b = b->second.frame < before ? g_born.erase(b) : std::next(b);
    undo.swap(g_undo);
    std::vector<Acquired> kept;
    take_older(g_acquired, kept, before);  // part of the kept timeline now
    acquired = kept.size();
    g_window = true;
  }
  commit(d, undo);
  commit_sp(sp);
  undo_sp_locks(sp_undo);
  undo_gets(got_undo);
  undo_incs(inc_undo);
  g_dropped.clear();  // update thread only (save/load)
  if (!quiet)
    RB_LOG("[res] save: %zu deferred releases done, %zu undone acquires released, %zu acquires kept", d.size(),
           undo.size(), acquired);
}

void load(bool quiet) {
  if (!g_active) return;
  size_t undone, dropped;
  {
    std::lock_guard lock(g_m);
    // Entries of the loaded frame and later belong to the dropped steps; older ones stay (a later load may
    // go back further, a later save commits them).
    const uint64_t from = ring::loading();
    std::vector<Acquired> acq, keep_acq;
    take_older(g_acquired, keep_acq, from);
    acq.swap(g_acquired);
    g_acquired.swap(keep_acq);
    std::vector<Deferred> def, keep_def;
    take_older(g_deferred, keep_def, from);
    def.swap(g_deferred);
    g_deferred.swap(keep_def);
    std::vector<SpDeferred> keep_sp;
    take_older(g_sp_deferred, keep_sp, from);
    {  // gets and plain increments of the dropped frames, paired with the releases this load drops
      struct Avail {
        int high = 0, low = 0;
        uintptr_t mgr = 0;
      };
      std::unordered_map<uintptr_t, Avail> avail;
      for (const auto& e : def) {
        Avail& a = avail[e.r];
        ++(e.high ? a.high : a.low);
        a.mgr = e.mgr;
      }
      for (const auto& e : acq) {  // the slot acquires undone below take theirs first
        auto it = avail.find(e.r);
        if (it == avail.end()) continue;
        if (it->second.high > 0) --it->second.high;
        else if (it->second.low > 0) --it->second.low;
      }
      std::vector<GetRef> keep_got;
      take_older(g_got, keep_got, from);
      auto born_here = [&](uintptr_t r) -> const Born* {
        auto b = g_born.find(r);
        return g_born_undo && b != g_born.end() && b->second.frame >= from ? &b->second : nullptr;
      };
      for (const auto& e : g_got) {
        auto it = avail.find(e.r);
        if (it != avail.end() && it->second.high > 0) {
          --it->second.high;
          g_got_undo.push_back(e);
        } else if (born_here(e.r)) {
          g_inc_undo.push_back({e.r, e.mgr, true, 1, static_cast<uint32_t>(e.ret)});  // as an increment: dec_high, or dec_low if pending is 0
          ++g_n_born_got;
        } else {
          ++g_n_got_unpaired;
          if (g_unpaired_by.size() < 512) ++g_unpaired_by[{0, static_cast<uint32_t>(e.ret), g_born.count(e.r) != 0}];
          note_unpaired(e.r, 0, static_cast<uint32_t>(e.ret));
        }
      }
      g_got.swap(keep_got);
      std::vector<IncRef> keep_inc;
      take_older(g_incs, keep_inc, from);
      for (const auto& e : g_incs) {
        auto it = avail.find(e.r);
        int* n = it == avail.end() ? nullptr : (e.high ? &it->second.high : &it->second.low);
        // An append to an array the load rolls back, or that a dropped frame made: the restored state
        // never holds that element, whether or not pass A released it again.
        if (e.holder && g_holder_undo && (rolled_back(e.holder) || orphans::made_since(e.holder, from))) {
          if (n && *n > 0) --*n;  // its release, if pass A made one, is among the dropped ones
          g_inc_undo.push_back({e.r, it != avail.end() ? it->second.mgr : 0, e.high, 2, static_cast<uint32_t>(e.ret)});
          ++g_n_holder_inc;
          continue;
        }
        if (n && *n > 0) {
          --*n;
          g_inc_undo.push_back({e.r, it->second.mgr, e.high, 0, static_cast<uint32_t>(e.ret)});
        } else if (const Born* b = born_here(e.r)) {
          g_inc_undo.push_back({e.r, b->mgr, e.high, 3, static_cast<uint32_t>(e.ret)});
          ++g_n_born_inc;
        } else {
          ++g_n_inc_unpaired;
          if (g_unpaired_by.size() < 512)
            ++g_unpaired_by[{e.high ? 1 : 2, static_cast<uint32_t>(e.ret), g_born.count(e.r) != 0}];
          note_unpaired(e.r, e.high ? 1 : 2, static_cast<uint32_t>(e.ret));
        }
      }
      g_incs.swap(keep_inc);
      for (auto b = g_born.begin(); b != g_born.end();)  // gone with the dropped frames
        b = b->second.frame >= from ? g_born.erase(b) : std::next(b);
    }
    {  // locks of the dropped frames, paired with the releases on the same block the load drops
      std::unordered_map<uintptr_t, int> rel;
      for (const auto& e : g_sp_deferred) ++rel[e.c];
      std::vector<SpDeferred> keep_lock;
      take_older(g_sp_acquired, keep_lock, from);
      for (const auto& e : g_sp_acquired) {
        if (area_task::restores(e.c)) continue;  // its use count is put back absolutely
        auto it = rel.find(e.c);
        if (it != rel.end() && it->second > 0) {
          --it->second;
          g_sp_undo.push_back(e);
        } else {
          ++g_n_sp_lock_unpaired;  // still held by something the load didn't take back, or released for real
        }
      }
      g_sp_acquired.swap(keep_lock);
    }
    g_n_sp_dropped += g_sp_deferred.size();
    g_sp_deferred.swap(keep_sp);
    undone = acq.size();
    // The restored state never took these; release them at the next save (see g_undo).
    for (const auto& e : acq)
      if (watched(e.r)) watch_log("load: acquire to undo", e.r, reinterpret_cast<void*>(mem::rva(e.ret)));
    g_undo.insert(g_undo.end(), acq.begin(), acq.end());
    dropped = def.size();
    for (const auto& e : def) {
      if (!e.high) ++g_dropped[e.r];
      if (watched(e.r)) watch_log(e.high ? "load drops deferred dec-high" : "load drops deferred dec", e.r, reinterpret_cast<void*>(mem::rva(e.ret)));
      if (e.high && ((count_word(e.r) >> 16) & 0x7fff) == 1 && g_zero_logged.fetch_add(1) < 20000)
        RB_LOG("[res] load drops a deferred dec-high to pending 0 on %llx (from +0x%llx; count %08x)",
               (unsigned long long)e.r, (unsigned long long)e.ret, count_word(e.r));
    }
    // `def`: the restored state holds those references again
  }
  if (!quiet) RB_LOG("[res] load: %zu acquires to undo at the next save, %zu deferred releases dropped", undone, dropped);
}

void close() {
  if (!g_active) return;
  std::vector<Deferred> d;
  std::vector<Acquired> undo;
  std::vector<SpDeferred> sp, sp_undo;
  std::vector<GetRef> got_undo;
  std::vector<IncUndo> inc_undo;
  {
    std::lock_guard lock(g_m);
    d.swap(g_deferred);
    sp.swap(g_sp_deferred);
    sp_undo.swap(g_sp_undo);
    g_sp_acquired.clear();
    got_undo.swap(g_got_undo);
    g_got.clear();
    inc_undo.swap(g_inc_undo);
    g_incs.clear();
    g_born.clear();
    undo.swap(g_undo);
    g_acquired.clear();
    g_window = false;
  }
  commit(d, undo);
  commit_sp(sp);
  undo_sp_locks(sp_undo);
  undo_gets(got_undo);
  undo_incs(inc_undo);
  g_dropped.clear();
  log_left("test stops");
  if (HANDLE t = CreateThread(nullptr, 0, &left_later, nullptr, 0, nullptr)) CloseHandle(t);
}

void log_stats() {
  RB_LOG("[res] shared releases: %llu deferred (%llu done at saves, %llu dropped by loads, %llu took the last use), "
         "%llu on blocks made since the save not deferred",
         (unsigned long long)g_n_sp_deferred.load(), (unsigned long long)g_n_sp_committed.load(),
         (unsigned long long)g_n_sp_dropped.load(), (unsigned long long)g_n_sp_destroyed.load(),
         (unsigned long long)g_n_sp_born.load());
  RB_LOG("[res] resource gets (+0xfb2660/+0xfb23f0): %llu journaled, %llu released after loads (%llu were the last "
         "reference), %llu unpaired left",
         (unsigned long long)g_n_got.load(), (unsigned long long)g_n_got_undone.load(),
         (unsigned long long)g_n_got_destroyed.load(), (unsigned long long)g_n_got_unpaired.load());
  RB_LOG("[res] resource increments (+0x3733890/+0xfaa830): %llu journaled, %llu undone after loads, %llu unpaired left",
         (unsigned long long)g_n_incs.load(), (unsigned long long)g_n_inc_undone.load(),
         (unsigned long long)g_n_inc_unpaired.load());
  RB_LOG("[res] undos that would have unloaded a resource (pending 1 -> 0), kept: %llu",
         (unsigned long long)g_n_inc_kept);
  RB_LOG("[res] appends to arrays the load rolls back or a dropped frame made: %llu undone",
         (unsigned long long)g_n_holder_inc.load());
  RB_LOG("[res] resources made in steps: %llu; undone on ones made in dropped frames (no release to pair): %llu "
         "gets, %llu increments; %llu pending decrements given back as plain releases",
         (unsigned long long)g_n_born.load(), (unsigned long long)g_n_born_got.load(),
         (unsigned long long)g_n_born_inc.load(), (unsigned long long)g_n_born_lowered.load());
  {
    std::vector<std::pair<std::tuple<int, uint32_t, bool>, uint64_t>> u;
    {
      std::lock_guard lock(g_m);
      u.assign(g_unpaired_by.begin(), g_unpaired_by.end());
    }
    std::sort(u.begin(), u.end(), [](auto& x, auto& y) { return x.second > y.second; });
    static const char* const kU[3] = {"get", "inc +0x10001", "append +1"};
    for (size_t i = 0; i < u.size() && i < 30; ++i)
      RB_LOG("[res]   unpaired %-13s from +0x%x%s: %llu", kU[std::get<0>(u[i].first)], std::get<1>(u[i].first),
             std::get<2>(u[i].first) ? " (resource made in a step)" : "", (unsigned long long)u[i].second);
  }
  RB_LOG("[res] weak_ptr locks: %llu journaled, %llu undone after loads (paired with dropped releases), %llu unpaired left",
         (unsigned long long)g_n_sp_locks.load(), (unsigned long long)g_n_sp_lock_undone.load(),
         (unsigned long long)g_n_sp_lock_unpaired.load());
  RB_LOG("[res] dead slots at undo: %llu resource references dropped directly, %llu skipped (released for real)",
         static_cast<unsigned long long>(g_n_dead_slots.load()), static_cast<unsigned long long>(g_n_dead_skipped.load()));
  RB_LOG("[res] deferred %llu releases (%llu outside the world-update thread; %llu done), journaled %llu acquires "
         "(%llu undone after loads); render thread left alone %llu times",
         static_cast<unsigned long long>(g_n_deferred.load()), static_cast<unsigned long long>(g_n_outside_world.load()), static_cast<unsigned long long>(g_n_committed.load()),
         static_cast<unsigned long long>(g_n_acquired.load()), static_cast<unsigned long long>(g_n_undone.load()),
         static_cast<unsigned long long>(g_n_render.load()));
  std::lock_guard lock(g_off_m);
  std::vector<std::pair<std::pair<uint8_t, uint32_t>, uint64_t>> v(g_off.begin(), g_off.end());
  std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
  uint64_t total = 0;
  for (auto& e : v) total += e.second;
  RB_LOG("[res] off-thread during world update (not covered): %llu calls from %zu sites",
         static_cast<unsigned long long>(total), v.size());
  for (size_t i = 0; i < v.size() && i < 20; ++i)
    RB_LOG("[res]   %-10s from +0x%x : %llu", kKindName[v[i].first.first], v[i].first.second,
           static_cast<unsigned long long>(v[i].second));
}
}  // namespace rb::res_refs
