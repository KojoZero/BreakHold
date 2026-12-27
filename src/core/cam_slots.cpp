#include "core/cam_slots.h"

#include <windows.h>

#include <algorithm>

#include <cstdint>
#include <cstring>

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <MinHook.h>

#include "core/hooking.h"

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/coll_world.h"
#include "core/config.h"
#include "core/data_watch.h"
#include "core/databp.h"
#include "hooks/alloc_track.h"
#include "hooks/frame_step.h"
#include "hooks/world_update.h"
#include "core/log.h"
#include "core/write_watch.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"

namespace rb::cam_slots {
namespace {
constexpr uintptr_t kRvaManager = 0x5e79b20;  // global: sequence manager (static at +0x5e79ac0)
constexpr uintptr_t kOffSlots = 0x30;         // {cur obj, cur ctrl, prev obj, prev ctrl, fn, flags}
constexpr int kWords = 6;
constexpr int kCtrl[2] = {1, 3};  // word index of each control block

constexpr uintptr_t kRvaStart = 0x39aa8c0;  // start a sequence (script obj, ...)
constexpr uint8_t kStartPrologue[] = {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x60,
                                      0x48, 0xC7, 0x40, 0xB8, 0xFE, 0xFF, 0xFF, 0xFF};
using StartFn = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
StartFn g_start = nullptr;
std::atomic<char> g_phase{'-'};
std::atomic<int> g_start_logged{0};

// Diagnostic: stage gimmick update (per object of the map at *+0x5eae768). It runs the object's
// animation only if no sequence is active (+0x39aab80) or the object's +0x19/+0x24 is set.
constexpr uintptr_t kRvaGimmickUpdate = 0x3a5bc90;
constexpr uint8_t kGimmickPrologue[] = {0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54,
                                        0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D};
constexpr uintptr_t kRvaSeqActive = 0x39aab80;
using GimmickFn = void(__fastcall*)(uintptr_t, uintptr_t);
using ActiveFn = bool(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
GimmickFn g_gimmick = nullptr;

// Diagnostic: +0x3a16500(placeable, float* out) reads a KIDS camera placeable's position (vtbl+0x88)
// and rotation (vtbl+0xc0) into a camera pose; the stage gimmick update calls it with camsys+0xc60.
constexpr uintptr_t kRvaReadPlaceable = 0x3a16500;
constexpr uint8_t kReadPlaceablePrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C,
                                              0x24, 0x18, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70};
using ReadPlaceableFn = void(__fastcall*)(uintptr_t, float*);
ReadPlaceableFn g_read_placeable = nullptr;
std::atomic<int> g_rp_logged{0};

// Diagnostic: the KIDS script natives kids::placeable::camera::SetEyeAt (+0x336c430) and CommitChanges
// (+0x33361e0). Who calls them, on which thread, inside a sim step or not?
constexpr uintptr_t kRvaSetEyeAt = 0x336c430;
constexpr uint8_t kSetEyeAtPrologue[] = {0x40, 0x55, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xB0};
constexpr uintptr_t kRvaCommit = 0x33361e0;
constexpr uint8_t kCommitPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x55, 0x41, 0x56};
using NativeFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
NativeFn g_set_eye_at = nullptr, g_commit = nullptr;
std::atomic<int> g_native_logged[2] = {};
std::atomic<uint64_t> g_native_calls[2][2] = {};  // [fn][in step]
std::atomic<int> g_gimmick_logged{0}, g_gimmick_logged_plain{0};

int g_ucount_logged = 0, g_vm_logged = 0;
uint64_t g_live[kWords] = {};
bool g_live_valid = false;
struct Stats {
  uint64_t saves = 0, loads = 0, changed = 0, logged = 0, objs = 0, obj_restored = 0, obj_untracked = 0, obj_logged = 0, uses_logged = 0, destroyed = 0;
} g_st;

// Sequence objects outside the battle heap (make_shared blocks: ctrl {vtbl, uses, weaks} then the
// object): their bytes as of the save (or, for one pass A starts, as of the start), put back on
// load except the reference counts. We hold a weak ref so the block stays valid until next save.
// Their use counts are put back too: the owners (script objects held from the battle heap) are rolled
// back, so a release in pass A must not count again in pass B (that destroyed the script, and with it
// the sequence, in pass B: A.P.O. fall). Weak counts are left alone (our pins keep the memory).
// Script objects passed to a start are make_shared blocks too (ctrl 0x10 before the object); kept
// from their first start until close.
// Rollback window (08-rollback-window.md): everything a save takes lives in that frame's slot, and the holds
// and pins it takes last until the slot is overwritten (the frame left the window), not just until the next
// save. g_holds counts our use holds per control block over all slots, so a load can put the count back as
// "the game's uses at that save + our holds now".
struct ObjSave {
  uintptr_t ctrl = 0, base = 0;
  int uses = 0;      // the game's uses at the copy (our holds not counted)
  bool held = false;  // this slot holds one use until it's overwritten, so a step can't destroy it
  std::vector<uint8_t> bytes;
};
struct AnimVec {
  bool valid = false;
  uintptr_t cs = 0, begin = 0, end = 0, cap = 0;
  std::vector<uint64_t> elems;  // obj, ctrl, obj, ctrl...
};
struct CamSlot {
  bool valid = false;
  uint64_t frame = 0;
  uintptr_t mgr = 0;
  uint64_t saved[kWords] = {};
  uintptr_t pins[2] = {};  // control blocks this slot holds a weak ref on (outside the battle heap)
  std::vector<ObjSave> objs;
  AnimVec anim;
};
CamSlot g_cs[ring::kSlots];
std::unordered_map<uintptr_t, int> g_holds;  // under g_obj_mutex
std::vector<uintptr_t> g_scripts;  // control blocks of script objects seen at a start
uintptr_t g_script_pins[16] = {};
std::mutex g_obj_mutex;

uintptr_t manager() {
  const uintptr_t m = *reinterpret_cast<const uintptr_t*>(mem::image_base() + kRvaManager);
  return m;
}

bool in_bheap(uintptr_t p) {
  uintptr_t base = 0, end = 0, wrapper = 0;
  return p && battle_heap::region(base, end, wrapper) && p >= base && p < end;
}

// MSVC _Ref_count_base: +8 uses, +0xc weaks, vtbl+8 _Delete_this.
void weak_inc(uintptr_t ctrl) { InterlockedIncrement(reinterpret_cast<volatile LONG*>(ctrl + 0xc)); }
void weak_dec(uintptr_t ctrl) {
  if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(ctrl + 0xc)) == 0) {
    using DeleteThis = void(__fastcall*)(uintptr_t);
    const auto vtbl = *reinterpret_cast<const uintptr_t*>(ctrl);
    reinterpret_cast<DeleteThis>(*reinterpret_cast<const uintptr_t*>(vtbl + 8))(ctrl);
  }
}

void unpin(CamSlot& sl) {
  for (auto& p : sl.pins)
    if (p) {
      weak_dec(p);
      p = 0;
    }
}

int uses(uintptr_t ctrl) { return ctrl ? *reinterpret_cast<const int*>(ctrl + 8) : 0; }
// The game's own uses: the count minus our holds (other slots'). Deciding on the raw count kept an object the
// game had let go alive for as long as the test ran (each save saw our remaining holds and held it again).
int game_uses_locked(uintptr_t ctrl) {
  const auto h = g_holds.find(ctrl);
  return uses(ctrl) - (h != g_holds.end() ? h->second : 0);
}
int game_uses(uintptr_t ctrl) {
  std::lock_guard lock(g_obj_mutex);
  return game_uses_locked(ctrl);
}

// Into the latest save's slot (a sequence started in pass A: the frame the step started from).
void capture(uintptr_t ctrl, const char* why) {
  if (!ctrl || in_bheap(ctrl)) return;
  std::lock_guard lock(g_obj_mutex);
  std::vector<ObjSave>& objs = g_cs[ring::save_slot()].objs;
  for (const auto& o : objs)
    if (o.ctrl == ctrl) return;
  alloc_track::Block b;
  if (!alloc_track::find(ctrl, b) || b.size > 0x10000) {
    if (g_st.obj_untracked++ < 8) RB_LOG("[cam] sequence object %llx (%s) isn't a tracked block", (unsigned long long)ctrl, why);
    return;
  }
  ObjSave o;
  o.ctrl = ctrl;
  o.base = b.base;
  o.uses = game_uses_locked(ctrl);
  o.bytes.assign(reinterpret_cast<const uint8_t*>(b.base), reinterpret_cast<const uint8_t*>(b.base) + b.size);
  weak_inc(ctrl);
  if (o.uses > 0) {
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(ctrl + 8));
    ++g_holds[ctrl];
    o.held = true;
  }
  if (g_st.objs++ < 8)
    RB_LOG("[cam] keeping sequence object block %llx size 0x%zx (ctrl +0x%llx, heap +0x%x, caller +0x%x) %s",
           (unsigned long long)b.base, b.size, (unsigned long long)(ctrl - b.base), alloc_track::heap_offset(b.heap), b.caller[0],
           why);
  objs.push_back(std::move(o));
}

// Drop our use holds, like a shared_ptr release: the last one destroys the object (vtbl+0
// _Destroy) and drops the weak ref the uses hold together. Between steps, before the battle heap
// save, so what the destructor frees is gone from the saved state too.
void release_holds_locked(CamSlot& sl) {
  using DestroyFn = void(__fastcall*)(uintptr_t);
  for (auto& o : sl.objs) {
    if (!o.held) continue;
    o.held = false;
    if (const auto h = g_holds.find(o.ctrl); h != g_holds.end() && --h->second <= 0) g_holds.erase(h);
    if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(o.ctrl + 8)) == 0) {
      if (g_st.destroyed++ < 8) RB_LOG("[cam] last use of %llx was ours; destroying it now", (unsigned long long)o.ctrl);
      const auto vtbl = *reinterpret_cast<const uintptr_t*>(o.ctrl);
      reinterpret_cast<DestroyFn>(*reinterpret_cast<const uintptr_t*>(vtbl))(o.ctrl);
      weak_dec(o.ctrl);
    }
  }
}

// The slot leaves the window (about to be overwritten, or close): holds, weak refs and pins go.
void release_slot(CamSlot& sl) {
  {
    std::lock_guard lock(g_obj_mutex);
    release_holds_locked(sl);
    for (const auto& o : sl.objs) weak_dec(o.ctrl);
    sl.objs.clear();
  }
  unpin(sl);
  sl.anim = AnimVec{};
  sl.valid = false;
}

void restore_objs(const CamSlot& sl) {
  std::lock_guard lock(g_obj_mutex);
  for (const auto& o : sl.objs) {
    auto* cur = reinterpret_cast<uint8_t*>(o.base);
    const size_t n = o.bytes.size();
    const size_t skip_lo = o.ctrl - o.base + 8, skip_hi = skip_lo + 8;  // uses, weaks
    bool diff = false;
    char buf[700];
    int len = 0;
    buf[0] = 0;
    for (size_t off = 0; off + 8 <= n; off += 8) {
      if (off >= skip_lo && off < skip_hi) continue;
      uint64_t a, b;
      std::memcpy(&a, &cur[off], 8);
      std::memcpy(&b, &o.bytes[off], 8);
      if (a == b) continue;
      diff = true;
      if (len < 620) len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx %llx->%llx", off, (unsigned long long)a, (unsigned long long)b);
    }
    const int u = *reinterpret_cast<const int*>(o.ctrl + 8);
    const auto h = g_holds.find(o.ctrl);
    const int want = o.uses + (h != g_holds.end() ? h->second : 0);
    // Off by default (2026-12-16, Miyabi transition): with it the transition sequence's count went 18 -> 618
    // over the test (a load set 531 -> 618) and the sequence was never destroyed (its stage objects drew in
    // the next stage). Without it the count still grows ~100 per 6-frame cycle while each load finds it near
    // the saved value; data_watch logs every write to find where. ini [debug] cam_restore_uses=1 brings it back.
    static const bool s_set_uses = config::get_int(L"debug", L"cam_restore_uses", 0) != 0;
    if (o.held && u != want && !s_set_uses) {
      if (g_st.uses_logged++ < 400)
        RB_LOG("[cam] load would put the use count of %llx back: %d -> %d (left at %d)", (unsigned long long)o.ctrl, u, want, u);
    } else if (o.held && u != want) {
      if (g_st.uses_logged++ < 16)
        RB_LOG("[cam] load puts the use count of %llx back: %d -> %d", (unsigned long long)o.ctrl, u, want);
      if (u > 0) *reinterpret_cast<volatile LONG*>(o.ctrl + 8) = want;  // 0 can't happen while we hold one
    }
    if (!diff) continue;
    ++g_st.obj_restored;
    if (g_st.obj_logged++ < 12) RB_LOG("[cam] load puts sequence object %llx back:%s", (unsigned long long)o.base, buf);
    std::memcpy(cur, o.bytes.data(), skip_lo);
    std::memcpy(cur + skip_hi, o.bytes.data() + skip_hi, n - skip_hi);
  }
}
// Battle camera animators: camsys (*+0x5e6c030) +0xc30 is a std::vector<shared_ptr<animator>>
// ({obj, ctrl} pairs) that +0x3a1fa90 runs each step (vtbl+0x10(dt)), erasing finished ones. They
// drive the pose in cutscenes (A.P.O. fall: pose = camsys+0xc60) and live outside the battle heap,
// so without this both sync passes advance them (camera 2x speed). The animators are captured like
// sequence objects (bytes back except counts, one use held); the vector's elements and end pointer
// are put back while its buffer is the same one.
constexpr uintptr_t kRvaCamSys = 0x5e6c030;
constexpr uintptr_t kOffAnims = 0xc30;
struct AnimStats {
  uint64_t saves_with = 0, vec_restored = 0, realloc = 0, dropped = 0, readded = 0, dead = 0, logged = 0, sep_logged = 0;
} g_ast;
uintptr_t camsys() { return *reinterpret_cast<const uintptr_t*>(mem::image_base() + kRvaCamSys); }

void save_anims(AnimVec& av) {
  av.valid = false;
  const uintptr_t cs = camsys();
  if (!cs) return;
  const auto* v = reinterpret_cast<const uintptr_t*>(cs + kOffAnims);
  const uintptr_t b = v[0], e = v[1], c = v[2];
  if (!b || e < b || c < e || (e - b) % 16 || (e - b) / 16 > 256) return;
  av.cs = cs;
  av.begin = b;
  av.end = e;
  av.cap = c;
  av.elems.assign(reinterpret_cast<const uint64_t*>(b), reinterpret_cast<const uint64_t*>(e));
  av.valid = true;
  if (b == e) return;
  ++g_ast.saves_with;
  for (size_t i = 0; i + 1 < av.elems.size(); i += 2) {
    const uintptr_t obj = av.elems[i], ctrl = av.elems[i + 1];
    alloc_track::Block blk;
    const bool tracked = ctrl && alloc_track::find(ctrl, blk);
    const bool inside = tracked && obj >= blk.base && obj < blk.base + blk.size;
    if (g_ast.logged < 24) {
      ++g_ast.logged;
      const uintptr_t vt = obj ? *reinterpret_cast<const uintptr_t*>(obj) : 0;
      RB_LOG("[cam] camera animator %zu/%zu: obj %llx vtbl +0x%llx ctrl %llx uses %d (%s, %s heap +0x%x size 0x%zx caller +0x%x)%s",
             i / 2, av.elems.size() / 2, (unsigned long long)obj, (unsigned long long)(vt ? vt - mem::image_base() : 0),
             (unsigned long long)ctrl, uses(ctrl), in_bheap(ctrl) ? "bheap" : "outside", tracked ? "tracked" : "untracked",
             tracked ? alloc_track::heap_offset(blk.heap) : -1, tracked ? blk.size : 0, tracked ? blk.caller[0] : 0,
             inside ? "" : " OBJECT NOT IN ITS CONTROL BLOCK (not restored)");
    }
    capture(ctrl, "camera animator");
  }
}

// After restore_objs (which puts the counts of the saved animators back).
void load_anims(const AnimVec& av) {
  if (!av.valid) return;
  const uintptr_t cs = camsys();
  if (cs != av.cs) return;
  auto* v = reinterpret_cast<uintptr_t*>(cs + kOffAnims);
  const uintptr_t b = v[0], e = v[1], c = v[2];
  if (b != av.begin || c != av.cap) {
    if (g_ast.realloc++ < 8)
      RB_LOG("[cam] camera animator vector moved (%llx..%llx -> %llx..%llx); not restored", (unsigned long long)av.begin,
             (unsigned long long)av.cap, (unsigned long long)b, (unsigned long long)c);
    return;
  }
  if (e == av.end && std::memcmp(reinterpret_cast<const void*>(b), av.elems.data(), e - b) == 0) return;
  // Animators in the live vector but not the saved one were added after the save: the restored
  // vector no longer holds them, so drop the vector's use like an erase would.
  std::vector<uint64_t> live(reinterpret_cast<const uint64_t*>(b), reinterpret_cast<const uint64_t*>(e));
  // A saved animator that's already destroyed can't go back (see below): leave the vector as it is.
  for (size_t j = 1; j < av.elems.size(); j += 2) {
    const uintptr_t ctrl = av.elems[j];
    if (!ctrl) continue;
    bool live_has = false;
    for (size_t i = 1; i < live.size() && !live_has; i += 2) live_has = live[i] == ctrl;
    if (live_has) continue;
    if (uses(ctrl) <= 0) {
      if (g_ast.dead++ < 8)
        RB_LOG("[cam] load: saved camera animator %llx is already destroyed; vector not restored", (unsigned long long)ctrl);
      return;
    }
  }
  for (size_t i = 0; i + 1 < live.size(); i += 2) {
    const uintptr_t ctrl = live[i + 1];
    if (!ctrl) continue;
    bool kept = false;
    for (size_t j = 1; j < av.elems.size() && !kept; j += 2) kept = av.elems[j] == ctrl;
    if (kept) continue;
    ++g_ast.dropped;
    if (g_ast.logged < 40) {
      ++g_ast.logged;
      RB_LOG("[cam] load drops camera animator %llx (added after the save), uses %d", (unsigned long long)ctrl, uses(ctrl));
    }
    using DestroyFn = void(__fastcall*)(uintptr_t);
    if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(ctrl + 8)) == 0) {
      const auto vtbl = *reinterpret_cast<const uintptr_t*>(ctrl);
      reinterpret_cast<DestroyFn>(*reinterpret_cast<const uintptr_t*>(vtbl))(ctrl);
      weak_dec(ctrl);
    }
  }
  // Animators in the saved vector but not the live one were erased after the save (the erase dropped the vector's
  // use): the restored vector owns them again, so take that use back. Without it the next erase took one of our
  // holds instead, the last hold then destroyed an animator a frame still in the window had, and a load to that
  // frame put the destroyed object back in the vector (crash in the loopback rollback, 2026-12-17). The saved
  // slot's hold keeps them alive until it leaves the window; a count of 0 here means that went wrong.
  for (size_t j = 1; j < av.elems.size(); j += 2) {
    const uintptr_t ctrl = av.elems[j];
    if (!ctrl) continue;
    bool live_has = false;
    for (size_t i = 1; i < live.size() && !live_has; i += 2) live_has = live[i] == ctrl;
    if (live_has) continue;
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(ctrl + 8));
    ++g_ast.readded;
  }
  std::memcpy(reinterpret_cast<void*>(b), av.elems.data(), av.elems.size() * 8);
  v[1] = av.end;
  ++g_ast.vec_restored;
  if (g_ast.logged < 40) {
    ++g_ast.logged;
    RB_LOG("[cam] load puts the camera animator vector back: %zu -> %zu animators", live.size() / 2, av.elems.size() / 2);
  }
}

// Diagnostic: hardware breakpoint (3 s) on the camera controller (camsys+0xc28) from a sequence start,
// to find what switches it to the cutscene controller (camsys+0x160; Miyabi: pass B never switches).
void reset_diag_budgets();  // each sequence started in pass A gets fresh diagnostic logs
std::atomic<bool> g_bp_armed{false};
std::atomic<int> g_bp_runs{0};
DWORD WINAPI bp_thread(LPVOID p) {
  databp::trace(reinterpret_cast<uintptr_t>(p), "camera controller (camsys+0xc28)", 3000);
  g_bp_armed = false;
  return 0;
}
void arm_trace(uintptr_t addr) {
  // Off unless ini [debug] cam_bp=1: it takes the debug registers other watches need (Miyabi is fixed).
  static const bool on = config::get_int(L"debug", L"cam_bp", 0) != 0;
  if (!on || !addr || g_bp_runs.load() >= 8 || g_bp_armed.exchange(true)) return;
  ++g_bp_runs;
  if (HANDLE h = CreateThread(nullptr, 0, bp_thread, reinterpret_cast<LPVOID>(addr), 0, nullptr)) CloseHandle(h);
  else g_bp_armed = false;
}
bool read_u64(uintptr_t a, uint64_t& out) {
  __try {
    out = *reinterpret_cast<const volatile uint64_t*>(a);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void __fastcall hook_start(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
  if (g_start_logged.fetch_add(1) < 40) {
    void* frames[24] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    char st[400];
    int len = 0;
    st[0] = 0;
    const uintptr_t base = mem::image_base();
    for (USHORT k = 0; k < n && len < 360; ++k) {
      const uintptr_t x = reinterpret_cast<uintptr_t>(frames[k]);
      if (x > base && x < base + 0x9000000) len += sprintf_s(st + len, sizeof(st) - len, " +0x%llx", (unsigned long long)(x - base));
    }
    const uintptr_t m = manager();
    RB_LOG("[cam] sequence start, phase %c, thread %lu, %s: script %p obj %llx, slot cur %llx | stack%s", g_phase.load(),
           GetCurrentThreadId(), world_update::in_world() ? "in world" : "outside world", reinterpret_cast<void*>(a),
           a ? (unsigned long long)*reinterpret_cast<const uint64_t*>(a + 0x10) : 0ull,
           m ? (unsigned long long)*reinterpret_cast<const uint64_t*>(m + kOffSlots) : 0ull, st);
  }
  const uintptr_t sc = a ? *reinterpret_cast<const uintptr_t*>(a + 0x18) : 0;
  if (a && !in_bheap(a)) {
    alloc_track::Block blk;
    const uintptr_t sctrl = a - 0x10;
    if (alloc_track::find(a, blk) && blk.base == sctrl) {
      std::lock_guard lock(g_obj_mutex);
      bool seen = false;
      for (uintptr_t x : g_scripts) seen = seen || x == sctrl;
      if (!seen && g_scripts.size() < std::size(g_script_pins)) {
        weak_inc(sctrl);  // keep the memory until close
        g_script_pins[g_scripts.size()] = sctrl;
        g_scripts.push_back(sctrl);
        RB_LOG("[cam] keeping script block %llx (uses %d) from now on", (unsigned long long)sctrl, uses(sctrl));
      }
    }
  }
  if (g_phase.load() == '-' && a) coll_world::reset_plain_log();
  if (g_phase.load() == 'A' && a) {
    reset_diag_budgets();
    capture(sc, "started in pass A");
    capture(a - 0x10, "script started in pass A");
    sync_test::relog_events(6);
  }
  if (const uintptr_t cs = *reinterpret_cast<const uintptr_t*>(mem::image_base() + 0x5e6c030)) arm_trace(cs + 0xc28);
  const int u0 = uses(sc), w0 = sc ? *reinterpret_cast<const int*>(sc + 0xc) : 0;
  g_start(a, b, c, d);
  // Diagnostic: the script VM the sequence update calls "update" on (+0x3a04bc0: obj+0x18 -> +0x48 ->
  // vm; *(vm)+8 -> state with the argument stack at +0x18/+0x20). Which heaps do they live in?
  if (sc && g_vm_logged < 6) {
    ++g_vm_logged;
    auto rd = [](uintptr_t p) -> uintptr_t {
      MEMORY_BASIC_INFORMATION mbi{};
      if (!p || !VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return 0;
      return *reinterpret_cast<const uintptr_t*>(p);
    };
    auto where = [](uintptr_t p, char* out, size_t n) {
      alloc_track::Block blk;
      if (!p) {
        sprintf_s(out, n, "null");
      } else if (in_bheap(p)) {
        sprintf_s(out, n, "%llx bheap", (unsigned long long)p);
      } else if (alloc_track::find(p, blk)) {
        sprintf_s(out, n, "%llx heap +0x%x block %llx size 0x%zx caller +0x%x", (unsigned long long)p,
                  alloc_track::heap_offset(blk.heap), (unsigned long long)blk.base, blk.size, blk.caller[0]);
      } else {
        sprintf_s(out, n, "%llx untracked", (unsigned long long)p);
      }
    };
    const uintptr_t obj = sc + 0x10, q = rd(obj + 0x18), vm = rd(q + 0x48), v0 = rd(vm), st = rd(v0 + 8),
                    stk = rd(st + 0x18);
    char w1[160], w2[160], w3[160], w4[160], w5[160];
    where(q, w1, sizeof(w1));
    where(vm, w2, sizeof(w2));
    where(v0, w3, sizeof(w3));
    where(st, w4, sizeof(w4));
    where(stk, w5, sizeof(w5));
    RB_LOG("[cam] sequence VM chain, phase %c: obj+0x18 %s | +0x48 %s | *vm %s | state %s | arg stack %s", g_phase.load(),
           w1, w2, w3, w4, w5);
  }
  RB_LOG("[cam] start, phase %c: ctrl %llx uses %d->%d weaks %d->%d; script block uses %d", g_phase.load(),
         (unsigned long long)sc, u0, uses(sc), w0, sc ? *reinterpret_cast<const int*>(sc + 0xc) : 0, uses(a - 0x10));
}
// Stage gimmick motions: a gimmick (battle heap) plays its model's animation at time m+0x24/m+0x28,
// m = *(*(obj+0x78)+0x130): a block in heap +0x1470 (caller +0x18eaba3) that a job worker advances
// during the step (+0x2d5f195). On A.P.O. it is the fall cutscene's camera: without this both sync
// passes advanced it (camera 2x). Recorded as the gimmick update sees them; the block is copied at
// save and put back at load while the chain still leads to it.
struct Motion {
  int kind = 0;  // 0: *(*(obj+0x78)+0x130); 1: +0x39190d0 (the camera's motion on A.P.O.)
  uintptr_t obj = 0, p78 = 0, m = 0, base = 0;
  size_t size = 0;
  bool valid[ring::kSlots] = {};  // per rollback-window slot
  std::vector<uint8_t> saved[ring::kSlots];
};
std::vector<Motion> g_motions;
std::mutex g_mot_mutex;
struct MotStats {
  uint64_t recorded = 0, restored = 0, gone = 0, logged = 0;
} g_mst;

// kind 0: m = *(*(obj+0x78)+0x130) (p78 = obj+0x78's target).
// kind 1: +0x39190d0: c = *(obj+8); m = (obj+0x1b && c+0x48) ? c+0x48 : (obj+0x1c && c+0x78) ? c+0x78 : c+0x10
//         (p78 = c). Its time m+0x24 / m+0x28 drives +0x3013300 at +0x3a5c097 (the A.P.O. fall camera).
bool motion_chain(int kind, uintptr_t obj, uintptr_t& p78, uintptr_t& m) {
  uint64_t a = 0, b = 0;
  if (kind == 0) {
    if (!read_u64(obj + 0x78, a) || !a || !read_u64(a + 0x130, b) || !b) return false;
  } else {
    if (!read_u64(obj + 8, a) || !a) return false;
    const uint8_t f1b = *reinterpret_cast<const uint8_t*>(obj + 0x1b), f1c = *reinterpret_cast<const uint8_t*>(obj + 0x1c);
    if (f1b && read_u64(a + 0x48, b) && b) {
    } else if (f1c && read_u64(a + 0x78, b) && b) {
    } else if (!read_u64(a + 0x10, b) || !b) {
      return false;
    }
  }
  p78 = a;
  m = b;
  return true;
}

void note_motion_kind(int kind, uintptr_t obj) {
  uintptr_t p78 = 0, m = 0;
  if (!motion_chain(kind, obj, p78, m) || in_bheap(m)) return;
  std::lock_guard lock(g_mot_mutex);
  for (const auto& x : g_motions)
    if (x.kind == kind && x.obj == obj && x.m == m) return;
  alloc_track::Block b;
  if (!alloc_track::find(m, b) || b.size > 0x4000) return;
  Motion n;
  n.kind = kind;
  n.obj = obj;
  n.p78 = p78;
  n.m = m;
  n.base = b.base;
  n.size = b.size;
  bool replaced = false;
  for (auto& x : g_motions)
    if (x.kind == kind && x.obj == obj) {  // same gimmick with a new motion
      x = std::move(n);
      replaced = true;
      break;
    }
  if (!replaced) {
    if (g_motions.size() >= 256) return;
    g_motions.push_back(std::move(n));
  }
  if (g_mst.recorded++ < 16)
    RB_LOG("[cam] stage gimmick %llx: motion %d %llx (heap +0x%x block %llx size 0x%zx caller +0x%x) will be rolled back",
           (unsigned long long)obj, kind, (unsigned long long)m, alloc_track::heap_offset(b.heap), (unsigned long long)b.base, b.size,
           b.caller[0]);
}

void note_motion(uintptr_t obj) {
  note_motion_kind(0, obj);
  note_motion_kind(1, obj);
}

// Model motion lookup +0x39190d0 (kind 1 chain). The fighter update FUN_143ae2c90 reads its motion player's
// time through it and copies time / length into fighter+0x644 (2026-12-17: P2's copy was A + depth in pass B,
// 505 of 591 steps: the player sits in heap +0x1470, not rolled back). During a sync test every model whose
// motion is looked up here gets its motion block rolled back like the stage gimmicks'.
// ini [debug] model_motions (default 1).
constexpr uintptr_t kRvaMotionOf = 0x39190d0;
constexpr uint8_t kMotionOfPrologue[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9};
using MotionOf_t = uintptr_t(__fastcall*)(uintptr_t);
MotionOf_t g_motion_of = nullptr;
bool g_model_motions = false;

uintptr_t __fastcall hook_motion_of(uintptr_t obj) {
  const uintptr_t m = g_motion_of(obj);
  if (m && g_model_motions && sync_test::active()) note_motion_kind(1, obj);
  return m;
}

bool motion_still(const Motion& x) {
  uintptr_t p78 = 0, m = 0;
  if (!motion_chain(x.kind, x.obj, p78, m) || p78 != x.p78 || m != x.m) return false;
  alloc_track::Block b;
  return alloc_track::find(m, b) && b.base == x.base && b.size == x.size;
}

void save_motions() {
  std::lock_guard lock(g_mot_mutex);
  // A gimmick whose object or motion is gone (freed, or from an earlier match: they're noted while the test is
  // off too) is dropped, so its dead pointers aren't probed again at every save (2026-12-16: the faults of these
  // probes filled the exception log before a real crash).
  g_motions.erase(std::remove_if(g_motions.begin(), g_motions.end(), [](const Motion& x) { return !motion_still(x); }),
                  g_motions.end());
  const size_t s = ring::save_slot();
  for (auto& x : g_motions) {
    x.valid[s] = true;
    x.saved[s].assign(reinterpret_cast<const uint8_t*>(x.base), reinterpret_cast<const uint8_t*>(x.base) + x.size);
  }
}

void load_motions() {
  std::lock_guard lock(g_mot_mutex);
  const size_t s = ring::load_slot();
  for (auto& x : g_motions) {
    if (!x.valid[s]) continue;
    if (!motion_still(x)) {
      ++g_mst.gone;
      continue;
    }
    if (std::memcmp(reinterpret_cast<const void*>(x.base), x.saved[s].data(), x.size) == 0) continue;
    if (g_mst.logged < 30) {
      ++g_mst.logged;
      float now, was;
      std::memcpy(&now, reinterpret_cast<const void*>(x.m + 0x24), 4);
      std::memcpy(&was, x.saved[s].data() + (x.m - x.base) + 0x24, 4);
      RB_LOG("[cam] load puts stage gimmick %llx motion %d %llx back: time %.3f -> %.3f", (unsigned long long)x.obj, x.kind,
             (unsigned long long)x.m, now, was);
    }
    std::memcpy(reinterpret_cast<void*>(x.base), x.saved[s].data(), x.size);
    ++g_mst.restored;
  }
}

// Camera placeables (KIDS scene objects, heap +0x1470) a stage gimmick reads into the battle camera
// (+0x3a16500 -> camsys+0xc60). Their transform is updated after the read, so each update advances
// what the next read returns; without this pass B read pass A's update (A.P.O. fall: camera 2x).
// Block copied at save, put back at load except words that hold heap pointers (kept live).
struct PlSave {
  uintptr_t pl = 0, base = 0;
  size_t size = 0;
  bool valid[ring::kSlots] = {};  // per rollback-window slot
  std::vector<uint8_t> saved[ring::kSlots];
};
std::vector<PlSave> g_pls;
std::mutex g_pl_mutex;
struct PlStats {
  uint64_t recorded = 0, restored = 0, words = 0, kept_ptrs = 0, gone = 0, logged = 0;
} g_pst;

bool heap_ptr_word(uint64_t v) {
  if ((v >> 32) < 1 || (v >> 32) > 0x7fff || (v & 7) != 0 || (v & 0xffffffffull) == 0) return false;
  const uintptr_t base = mem::image_base();
  if (v >= base && v < base + 0x9000000) return false;
  if (write_watch::covers(v, 8)) return true;  // the arena is committed whole; VirtualQuery on it is slow
  MEMORY_BASIC_INFORMATION mbi{};
  return VirtualQuery(reinterpret_cast<const void*>(v), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT;
}

void note_placeable(uintptr_t pl) {
  if (in_bheap(pl)) return;
  std::lock_guard lock(g_pl_mutex);
  for (const auto& x : g_pls)
    if (x.pl == pl) return;
  alloc_track::Block b;
  if (g_pls.size() >= 16 || !alloc_track::find(pl, b) || b.size > 0x40000) return;
  PlSave x;
  x.pl = pl;
  x.base = b.base;
  x.size = b.size;
  g_pls.push_back(std::move(x));
  if (g_pst.recorded++ < 8)
    RB_LOG("[cam] camera placeable %llx (heap +0x%x block %llx size 0x%zx caller +0x%x) will be rolled back", (unsigned long long)pl,
           alloc_track::heap_offset(b.heap), (unsigned long long)b.base, b.size, b.caller[0]);
}

bool placeable_still(const PlSave& x) {
  alloc_track::Block b;
  return alloc_track::find(x.pl, b) && b.base == x.base && b.size == x.size;
}

void save_placeables() {
  std::lock_guard lock(g_pl_mutex);
  const size_t s = ring::save_slot();
  for (auto& x : g_pls) {
    x.valid[s] = placeable_still(x);
    if (x.valid[s]) x.saved[s].assign(reinterpret_cast<const uint8_t*>(x.base), reinterpret_cast<const uint8_t*>(x.base) + x.size);
  }
}

void load_placeables() {
  std::lock_guard lock(g_pl_mutex);
  const size_t s = ring::load_slot();
  for (auto& x : g_pls) {
    if (!x.valid[s]) continue;
    if (!placeable_still(x)) {
      ++g_pst.gone;
      continue;
    }
    auto* cur = reinterpret_cast<uint64_t*>(x.base);
    const auto* old = reinterpret_cast<const uint64_t*>(x.saved[s].data());
    size_t words = 0, kept = 0;
    char buf[400];
    int len = 0;
    buf[0] = 0;
    for (size_t i = 0; i < x.size / 8; ++i) {
      if (cur[i] == old[i]) continue;
      if (heap_ptr_word(cur[i]) || heap_ptr_word(old[i])) {
        ++kept;
        if (len < 340) len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx", i * 8);
        continue;
      }
      cur[i] = old[i];
      ++words;
    }
    if (!words && !kept) continue;
    ++g_pst.restored;
    g_pst.words += words;
    g_pst.kept_ptrs += kept;
    if (g_pst.logged < 30) {
      ++g_pst.logged;
      RB_LOG("[cam] load puts camera placeable %llx back: %zu words%s%s | +0x2ea4 now %.3f", (unsigned long long)x.pl, words,
             kept ? "; kept pointers at" : "", buf, *reinterpret_cast<const float*>(x.pl + 0x2ea4));
    }
  }
}

uint32_t crc_block(uintptr_t p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) h = (h ^ reinterpret_cast<const uint8_t*>(p)[i]) * 16777619u;
  return h;
}
void __fastcall hook_read_placeable(uintptr_t pl, float* out) {
  const uintptr_t cs = camsys();
  if (cs && reinterpret_cast<uintptr_t>(out) == cs + 0xc60) note_placeable(pl);
  if (!cs || reinterpret_cast<uintptr_t>(out) != cs + 0xc60 || g_rp_logged.load() >= 40) {
    g_read_placeable(pl, out);
    return;
  }
  g_rp_logged.fetch_add(1);
  alloc_track::Block b;
  const bool f = alloc_track::find(pl, b);
  const uint32_t h = f && b.size < 0x20000 ? crc_block(b.base, b.size) : 0;
  const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(pl);
  const uintptr_t base = mem::image_base();
  g_read_placeable(pl, out);
  RB_LOG("[cam] placeable read, phase %c: pl %llx vtbl +0x%llx (+0x88 -> +0x%llx, +0xc0 -> +0x%llx) %s heap +0x%x block %llx size 0x%zx "
         "+0x%llx caller +0x%x +0x%x hash %08x | out y %.3f | pl+0x2ea4 %.3f parent %llx (+8 %d) y %.3f",
         g_phase.load(), (unsigned long long)pl, (unsigned long long)(vt - base),
         (unsigned long long)(*reinterpret_cast<const uintptr_t*>(vt + 0x88) - base),
         (unsigned long long)(*reinterpret_cast<const uintptr_t*>(vt + 0xc0) - base), in_bheap(pl) ? "bheap" : "outside",
         f ? alloc_track::heap_offset(b.heap) : -1, (unsigned long long)(f ? b.base : 0), f ? b.size : 0,
         (unsigned long long)(f ? pl - b.base : 0), f ? b.caller[0] : 0, f ? b.caller[1] : 0, h, out[1],
         *reinterpret_cast<const float*>(pl + 0x2ea4), (unsigned long long)*reinterpret_cast<const uintptr_t*>(pl + 0x69e0),
         *reinterpret_cast<const uintptr_t*>(pl + 0x69e0) ? *reinterpret_cast<const int*>(*reinterpret_cast<const uintptr_t*>(pl + 0x69e0) + 8) : 0,
         *reinterpret_cast<const uintptr_t*>(pl + 0x69e0) ? *reinterpret_cast<const float*>(*reinterpret_cast<const uintptr_t*>(pl + 0x69e0) + 0x14) : 0.f);
}

void __fastcall hook_gimmick(uintptr_t obj, uintptr_t ctx) {
  note_motion(obj);
  const char ph = g_phase.load();
  const uintptr_t m = manager();
  // Also outside the sync test (own budget), to see what plain play does.
  std::atomic<int>& budget = ph == '-' ? g_gimmick_logged_plain : g_gimmick_logged;
  if (m && budget.load() < (ph == '-' ? 150 : 120)) {
    const uint64_t cur = *reinterpret_cast<const uint64_t*>(m + kOffSlots);
    const uint64_t ctrl = *reinterpret_cast<const uint64_t*>(m + kOffSlots + 8);
    const uint8_t f59 = *reinterpret_cast<const uint8_t*>(m + 0x59);
    if (cur || f59) {
      budget.fetch_add(1);
      const bool active = reinterpret_cast<ActiveFn>(mem::rva(kRvaSeqActive))(0, 0, 0, 0);
      RB_LOG("[cam] gimmick update, phase %c: obj %llx (%s) +0x19 %u +0x24 %u | seq active %d: cur %llx (+0x28 %x +0x2c %x) "
             "ctrl %llx uses %d, mgr +0x59 %u",
             ph, (unsigned long long)obj, in_bheap(obj) ? "bheap" : "outside", *reinterpret_cast<const uint8_t*>(obj + 0x19),
             *reinterpret_cast<const uint8_t*>(obj + 0x24), active ? 1 : 0, (unsigned long long)cur,
             cur ? *reinterpret_cast<const uint32_t*>(cur + 0x28) : 0u, cur ? *reinterpret_cast<const uint32_t*>(cur + 0x2c) : 0u,
             (unsigned long long)ctrl, uses(ctrl), f59);
      // Stage camera animation (+0x3a5bc90): time = m+0x24 / m+0x28, m = *(*(obj+0x78)+0x130).
      uint64_t p78 = 0, mm = 0, tt = 0;
      if (read_u64(obj + 0x78, p78) && p78 && read_u64(p78 + 0x130, mm) && mm && read_u64(mm + 0x24, tt)) {
        alloc_track::Block b1, b2;
        const bool f1 = alloc_track::find(p78, b1), f2 = alloc_track::find(mm, b2);
        float t24, t28;
        std::memcpy(&t24, &tt, 4);
        const uint32_t hi = static_cast<uint32_t>(tt >> 32);
        std::memcpy(&t28, &hi, 4);
        RB_LOG("[cam]   gimmick %llx motion: +0x78 %llx (%s heap +0x%x size 0x%zx caller +0x%x) m %llx (%s heap +0x%x size 0x%zx caller "
               "+0x%x +0x%llx) t %.3f / %.3f, obj+0x30c %.3f | camsys c60 %.3f %.3f %.3f",
               (unsigned long long)obj, (unsigned long long)p78, in_bheap(p78) ? "bheap" : "outside", f1 ? alloc_track::heap_offset(b1.heap) : -1,
               f1 ? b1.size : 0, f1 ? b1.caller[0] : 0, (unsigned long long)mm, in_bheap(mm) ? "bheap" : "outside",
               f2 ? alloc_track::heap_offset(b2.heap) : -1, f2 ? b2.size : 0, f2 ? b2.caller[0] : 0,
               (unsigned long long)(f2 ? mm - b2.base : 0), t24, t28, *reinterpret_cast<const float*>(obj + 0x30c),
               camsys() ? *reinterpret_cast<const float*>(camsys() + 0xc60) : 0.f, camsys() ? *reinterpret_cast<const float*>(camsys() + 0xc64) : 0.f,
               camsys() ? *reinterpret_cast<const float*>(camsys() + 0xc68) : 0.f);
        static uintptr_t last_obj[4] = {};
        static uint64_t last_t[4] = {};
        for (int k = 0; k < 4; ++k) {
          if (last_obj[k] == obj) {
            last_t[k] = tt;
            break;
          }
          if (!last_obj[k]) {
            last_obj[k] = obj;
            last_t[k] = tt;
            break;
          }
        }
      }
    }
  }
  g_gimmick(obj, ctx);
}
void log_native(int which, const char* name) {
  const bool step = sync_test::in_step() || frame_step::on_sim_thread();
  ++g_native_calls[which][step ? 1 : 0];
  if (g_native_logged[which].fetch_add(1) >= 12) return;
  void* frames[16] = {};
  const USHORT n = RtlCaptureStackBackTrace(2, 16, frames, nullptr);
  char st[300];
  int len = 0;
  st[0] = 0;
  const uintptr_t base = mem::image_base();
  for (USHORT k = 0; k < n && len < 260; ++k) {
    const uintptr_t x = reinterpret_cast<uintptr_t>(frames[k]);
    if (x > base && x < base + 0x9000000) len += sprintf_s(st + len, sizeof(st) - len, " +0x%llx", (unsigned long long)(x - base));
  }
  RB_LOG("[cam] native %s: thread %lu, %s, phase %c | stack%s", name, GetCurrentThreadId(),
         step ? "sim thread/step" : "outside the sim", g_phase.load(), st);
}
uint64_t __fastcall hook_set_eye_at(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
  log_native(0, "SetEyeAt");
  return g_set_eye_at(a, b, c, d);
}
uint64_t __fastcall hook_commit(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
  log_native(1, "CommitChanges");
  return g_commit(a, b, c, d);
}

// Diagnostic: the battle camera system *(+0x5e6c030) (watch camera at +0xc20, free-camera flag
// +0xc10). Its per-frame update (+0x3978870, also inside the battle update +0x3985670) has the
// watch camera write the pose into +0x30..+0x6c (copy at +0x70..+0xac). Where do they live, and
// does a load put the pose back?
std::atomic<int> g_probe_logged{0}, g_probe_logged_seq{0};
void reset_diag_budgets() {
  g_probe_logged_seq = 0;
  g_gimmick_logged = 0;
  g_rp_logged = 0;
  g_mst.logged = 0;
  g_pst.logged = 0;
  RB_LOG("[cam] diagnostic log budgets reset for this sequence");
}
void describe(uintptr_t p, char* out, size_t cap) {
  alloc_track::Block b;
  if (!p) {
    sprintf_s(out, cap, "null");
  } else if (alloc_track::find(p, b)) {
    const size_t n = b.size < 0x20000 ? b.size : 0x20000;
    sprintf_s(out, cap, "%llx (%s, heap +0x%x, block %llx size %zx +0x%llx, caller +0x%x +0x%x, hash %08x)",
              (unsigned long long)p, in_bheap(p) ? "bheap" : "outside", alloc_track::heap_offset(b.heap),
              (unsigned long long)b.base, b.size, (unsigned long long)(p - b.base), b.caller[0], b.caller[1],
              crc_block(b.base, n));
  } else {
    sprintf_s(out, cap, "%llx (%s, untracked)", (unsigned long long)p, in_bheap(p) ? "bheap" : "outside");
  }
}
}  // namespace

void probe(const char* tag) {
  const uintptr_t m = manager();
  const bool seq = m && *reinterpret_cast<const uint64_t*>(m + kOffSlots) != 0;
  std::atomic<int>& budget = seq ? g_probe_logged_seq : g_probe_logged;
  if (budget.load() >= (seq ? 150 : 40)) return;
  const uintptr_t cs = *reinterpret_cast<const uintptr_t*>(mem::image_base() + kRvaCamSys);
  if (!cs) return;
  budget.fetch_add(1);
  const uintptr_t w = *reinterpret_cast<const uintptr_t*>(cs + 0xc20);
  char a[256], b[256];
  describe(cs, a, sizeof(a));
  describe(w, b, sizeof(b));
  // Animator tree at +0xc48 (std::map: head node ptr, size): node +0x28 = animator.
  char tree[200];
  int tl = 0;
  tree[0] = 0;
  {
    const uintptr_t head = *reinterpret_cast<const uintptr_t*>(cs + 0xc48);
    const uint64_t size = *reinterpret_cast<const uint64_t*>(cs + 0xc50);
    tl += sprintf_s(tree, sizeof(tree), "tree %llu", (unsigned long long)size);
    if (head && size && size < 16) {
      // in-order walk is overkill: list the head's left/parent/right children's values
      const uintptr_t root = *reinterpret_cast<const uintptr_t*>(head + 8);
      if (root && root != head) {
        const uintptr_t an = *reinterpret_cast<const uintptr_t*>(root + 0x28);
        const uintptr_t vt = an ? *reinterpret_cast<const uintptr_t*>(an) : 0;
        tl += sprintf_s(tree + tl, sizeof(tree) - tl, " root animator %llx vtbl +0x%llx", (unsigned long long)an,
                        (unsigned long long)(vt ? vt - mem::image_base() : 0));
      }
    }
  }
  const uintptr_t vb = *reinterpret_cast<const uintptr_t*>(cs + kOffAnims), ve = *reinterpret_cast<const uintptr_t*>(cs + kOffAnims + 8);
  const float* f = reinterpret_cast<const float*>(cs + 0x30);
  const float* g = reinterpret_cast<const float*>(cs + 0xc60);
  RB_LOG("[cam] probe %s: mode +0x10c %d +0xd88 %u +0xc28 %llx | vector %llu | %s | c60 %.3f %.3f %.3f | c70 %.3f %.3f %.3f", tag,
         *reinterpret_cast<const int*>(cs + 0x10c), *reinterpret_cast<const uint8_t*>(cs + 0xd88),
         (unsigned long long)*reinterpret_cast<const uintptr_t*>(cs + 0xc28), (unsigned long long)(ve > vb ? (ve - vb) / 16 : 0), tree,
         g[0], g[1], g[2], g[4], g[5], g[6]);
  RB_LOG("[cam] probe %s, phase %c%s: camsys %s | watch %s | hash %08x | free %u | pose %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | "
         "%.3f %.3f %.3f %.3f | copy %.3f %.3f %.3f",
         tag, g_phase.load(), seq ? " (sequence)" : "", a, b, crc_block(cs, 0xda0), *reinterpret_cast<const uint8_t*>(cs + 0xc10), f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
         f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18]);
}

void log_native_stats() {
  RB_LOG("[cam] natives: SetEyeAt %llu outside / %llu sim, CommitChanges %llu outside / %llu sim",
         (unsigned long long)g_native_calls[0][0].load(), (unsigned long long)g_native_calls[0][1].load(),
         (unsigned long long)g_native_calls[1][0].load(), (unsigned long long)g_native_calls[1][1].load());
}

bool install() {
  if (g_start) return true;
  if (!build::supported() || !build::prologue_matches(kRvaStart, kStartPrologue, sizeof(kStartPrologue), "sequence start"))
    return false;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaStart));
  const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_start), reinterpret_cast<void**>(&g_start)) == MH_OK &&
                  rb::hooking::enable(t) == MH_OK;
  RB_LOG("[cam] sequence start hook %s", ok ? "ok" : "FAILED");
  if (ok && build::prologue_matches(kRvaGimmickUpdate, kGimmickPrologue, sizeof(kGimmickPrologue), "gimmick update")) {
    void* g = reinterpret_cast<void*>(mem::rva(kRvaGimmickUpdate));
    const bool gok = MH_CreateHook(g, reinterpret_cast<void*>(&hook_gimmick), reinterpret_cast<void**>(&g_gimmick)) == MH_OK &&
                     rb::hooking::enable(g) == MH_OK;
    RB_LOG("[cam] gimmick update hook %s", gok ? "ok" : "FAILED");
  }
  g_model_motions = config::get_int(L"debug", L"model_motions", 1) != 0;
  if (g_model_motions && build::prologue_matches(kRvaMotionOf, kMotionOfPrologue, sizeof(kMotionOfPrologue), "model motion lookup")) {
    void* mo = reinterpret_cast<void*>(mem::rva(kRvaMotionOf));
    g_model_motions = MH_CreateHook(mo, reinterpret_cast<void*>(&hook_motion_of), reinterpret_cast<void**>(&g_motion_of)) == MH_OK &&
                      rb::hooking::enable(mo) == MH_OK;
    RB_LOG("[cam] model motion lookup hook %s", g_model_motions ? "ok" : "FAILED");
  } else {
    g_model_motions = false;
  }
  if (build::prologue_matches(kRvaReadPlaceable, kReadPlaceablePrologue, sizeof(kReadPlaceablePrologue), "read camera placeable")) {
    void* r = reinterpret_cast<void*>(mem::rva(kRvaReadPlaceable));
    const bool rok = MH_CreateHook(r, reinterpret_cast<void*>(&hook_read_placeable), reinterpret_cast<void**>(&g_read_placeable)) == MH_OK &&
                     rb::hooking::enable(r) == MH_OK;
    RB_LOG("[cam] read placeable hook %s", rok ? "ok" : "FAILED");
  }
  if (build::prologue_matches(kRvaSetEyeAt, kSetEyeAtPrologue, sizeof(kSetEyeAtPrologue), "SetEyeAt") &&
      build::prologue_matches(kRvaCommit, kCommitPrologue, sizeof(kCommitPrologue), "camera CommitChanges")) {
    void* t1 = reinterpret_cast<void*>(mem::rva(kRvaSetEyeAt));
    void* t2 = reinterpret_cast<void*>(mem::rva(kRvaCommit));
    const bool nok = MH_CreateHook(t1, reinterpret_cast<void*>(&hook_set_eye_at), reinterpret_cast<void**>(&g_set_eye_at)) == MH_OK &&
                     rb::hooking::enable(t1) == MH_OK &&
                     MH_CreateHook(t2, reinterpret_cast<void*>(&hook_commit), reinterpret_cast<void**>(&g_commit)) == MH_OK &&
                     rb::hooking::enable(t2) == MH_OK;
    RB_LOG("[cam] camera native hooks %s", nok ? "ok" : "FAILED");
  }
  return ok;
}

void set_phase(char phase) { g_phase = phase; }

// Before the next save (frame latest + 1): holds of the frames no load can return to after it (older than
// latest + 2 - depth; depth 1: all of them, as before the window). Their objects' memory stays pinned until
// the slot is overwritten.
void release_holds() {
  std::lock_guard lock(g_obj_mutex);
  const uint64_t next = ring::latest() + 1;
  for (CamSlot& sl : g_cs)
    if (sl.frame + ring::depth() <= next) release_holds_locked(sl);
}

void save() {
  probe("save");
  CamSlot& sl = g_cs[ring::save_slot()];
  release_slot(sl);
  sl.frame = ring::latest();
  uint64_t* sv = sl.saved;
  sl.mgr = manager();
  const uintptr_t mgr = sl.mgr;
  if (!mgr) return;
  std::memcpy(sv, reinterpret_cast<const void*>(mgr + kOffSlots), sizeof(sl.saved));
  for (int k = 0; k < 2; ++k) {
    const uintptr_t c = sv[kCtrl[k]];
    if (c && !in_bheap(c)) {
      weak_inc(c);
      sl.pins[k] = c;
      capture(c, k ? "in the prev slot" : "in the cur slot");
    }
  }
  std::vector<uintptr_t> scripts;
  {
    std::lock_guard lock(g_obj_mutex);
    scripts = g_scripts;
  }
  for (uintptr_t c : scripts)
    if (game_uses(c) > 0) capture(c, "script");
  save_anims(sl.anim);
  save_motions();
  save_placeables();
  sl.valid = true;
  ++g_st.saves;
  if (sv[kCtrl[0]] && g_ucount_logged < 40) {
    ++g_ucount_logged;
    RB_LOG("[cam] save: seq ctrl %llx uses %d", (unsigned long long)sv[kCtrl[0]], uses(sv[kCtrl[0]]));
  }
}

void pre_load() {
  g_live_valid = false;
  const CamSlot& sl = g_cs[ring::load_slot()];
  if (!sl.valid || manager() != sl.mgr) return;
  std::memcpy(g_live, reinterpret_cast<const void*>(sl.mgr + kOffSlots), sizeof(g_live));
  g_live_valid = true;
}

void load() {
  probe("load");
  const CamSlot& sl = g_cs[ring::load_slot()];
  if (!sl.valid || !g_live_valid || manager() != sl.mgr) return;
  const uint64_t* sv = sl.saved;
  const uintptr_t mgr = sl.mgr;
  constexpr size_t kSavedBytes = sizeof(sl.saved);
  g_live_valid = false;
  ++g_st.loads;
  restore_objs(sl);
  load_anims(sl.anim);
  load_motions();
  load_placeables();
  if (g_ucount_logged < 40) {
    const uintptr_t c = sv[kCtrl[0]] ? sv[kCtrl[0]] : g_live[kCtrl[0]];
    if (c) {
      ++g_ucount_logged;
      RB_LOG("[cam] load: seq ctrl %llx uses %d (saved slot %llx, live slot %llx)", (unsigned long long)c, uses(c),
             (unsigned long long)sv[kCtrl[0]], (unsigned long long)g_live[kCtrl[0]]);
    }
  }
  if (std::memcmp(g_live, sv, kSavedBytes) == 0) {
    std::memcpy(reinterpret_cast<void*>(mgr + kOffSlots), sv, kSavedBytes);  // undo a chunk restore's no-op
    return;
  }
  ++g_st.changed;
  if (g_st.logged++ < 16) {
    RB_LOG("[cam] load puts the sequence slots back: cur %llx/%llx (%s, uses %d) -> %llx/%llx (%s, uses %d); prev %llx/%llx "
           "-> %llx/%llx; flags %llx -> %llx",
           (unsigned long long)g_live[0], (unsigned long long)g_live[1], in_bheap(g_live[1]) ? "bheap" : "outside",
           uses(g_live[1]), (unsigned long long)sv[0], (unsigned long long)sv[1],
           in_bheap(sv[1]) ? "bheap" : "outside", uses(sv[1]), (unsigned long long)g_live[2],
           (unsigned long long)g_live[3], (unsigned long long)sv[2], (unsigned long long)sv[3],
           (unsigned long long)g_live[5], (unsigned long long)sv[5]);
  }
  // Weak refs: a block in the battle heap had its counts put back with the heap; one outside
  // loses the live slot's ref and gains the saved slot's (our pin keeps the saved one alive).
  for (int k = 0; k < 2; ++k) {
    const uintptr_t live = g_live[kCtrl[k]], saved = sv[kCtrl[k]];
    if (live == saved) continue;
    if (saved && !in_bheap(saved)) weak_inc(saved);
    if (live && !in_bheap(live)) weak_dec(live);
  }
  std::memcpy(reinterpret_cast<void*>(mgr + kOffSlots), sv, kSavedBytes);
}

void close() {
  {
    size_t held = 0, game_owned = 0;
    {
      std::lock_guard lock(g_obj_mutex);
      held = g_holds.size();
      int logged = 0;
      for (const auto& [c, n] : g_holds) {
        game_owned += uses(c) - n > 0;
        if (logged++ < 16)
          RB_LOG("[cam] close: object %llx: %d uses (%d of them ours), %d weak", (unsigned long long)c, uses(c), n,
                 *reinterpret_cast<const int*>(c + 12));
      }
    }
    const uint64_t destroyed0 = g_st.destroyed;
    for (CamSlot& sl : g_cs) release_slot(sl);
    if (held)
      RB_LOG("[cam] close: released our holds on %zu objects (%zu still used by the game, %llu destroyed by the release)",
             held, game_owned, (unsigned long long)(g_st.destroyed - destroyed0));
  }
  {
    std::lock_guard lock(g_mot_mutex);
    g_motions.clear();
  }
  {
    std::lock_guard lock(g_pl_mutex);
    g_pls.clear();
  }
  {
    std::lock_guard lock(g_obj_mutex);
    for (auto& p : g_script_pins)
      if (p) {
        weak_dec(p);
        p = 0;
      }
    g_scripts.clear();
  }
  g_live_valid = false;
}

void log_stats() {
  log_native_stats();
  RB_LOG("[cam] camera animators: %llu saves with some, %llu vector restores, %llu dropped on load, %llu re-added on load "
         "(use taken back), %llu loads refused (saved animator destroyed), %llu vector moves",
         (unsigned long long)g_ast.saves_with, (unsigned long long)g_ast.vec_restored, (unsigned long long)g_ast.dropped,
         (unsigned long long)g_ast.readded, (unsigned long long)g_ast.dead, (unsigned long long)g_ast.realloc);
  RB_LOG("[cam] camera placeables: %llu recorded, %llu restores (%llu words, %llu pointer words kept), %llu gone at load",
         (unsigned long long)g_pst.recorded, (unsigned long long)g_pst.restored, (unsigned long long)g_pst.words,
         (unsigned long long)g_pst.kept_ptrs, (unsigned long long)g_pst.gone);
  RB_LOG("[cam] motions (stage gimmicks and models): %zu tracked, %llu recorded, %llu restores, %llu gone at load", [] {
    std::lock_guard lock(g_mot_mutex);
    return g_motions.size();
  }(), (unsigned long long)g_mst.recorded,
         (unsigned long long)g_mst.restored, (unsigned long long)g_mst.gone);
  RB_LOG("[cam] %llu saves, %llu loads, %llu with the sequence slots changed; %llu objects kept, %llu restores of "
         "changed ones, %llu untracked",
         (unsigned long long)g_st.saves, (unsigned long long)g_st.loads, (unsigned long long)g_st.changed,
         (unsigned long long)g_st.objs, (unsigned long long)g_st.obj_restored, (unsigned long long)g_st.obj_untracked);
}
}  // namespace rb::cam_slots
