#include "core/async_req.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/sync_test.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/world_update.h"

namespace rb::async_req {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
constexpr uintptr_t kRvaManager = 0x5e21360;     // global: async request manager M
constexpr uintptr_t kRvaAppGlobal = 0x5dad680;   // global: app object (resource context at +0x208)
constexpr uintptr_t kRvaMtxLock = 0x35f6790;     // _Mtx_lock (stub: xor edx,edx; jmp)
constexpr uintptr_t kRvaMtxUnlock = 0x35f680c;   // _Mtx_unlock
constexpr uintptr_t kRvaPoll = 0x89fcc0;         // resource ready check (handle, 0, ctx, 0) -> bool
constexpr uintptr_t kRvaSubmit = 0x380ca80;      // submit(M, out shared_ptr, id, kind, flag)
constexpr uint8_t kSubmitPrologue[32] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41,
                                         0x57, 0x48, 0x8D, 0xAC, 0x24, 0x70, 0xFE, 0xFF, 0xFF, 0x48, 0x81,
                                         0xEC, 0x90, 0x02, 0x00, 0x00, 0x48, 0xC7, 0x45, 0xE8, 0xFE};
// Instance "still playing" check + advance (consumer, per request): reads the instance's track
// times (outside the battle heap), then seeks it to the request's frame counter (req+0x60).
constexpr uintptr_t kRvaPlaying = 0x380ddf0;
constexpr uint8_t kPlayingPrologue[24] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x68, 0x18, 0x56,
                                          0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x90, 0x00};
constexpr uintptr_t kRetLoaderPass = 0x24c9c20;  // loader loop: return from _Mtx_lock(M), top of a pass
constexpr uintptr_t kRetLoaderIdle = 0x24c9ddd;  // loader loop: return from _Mtx_lock(M+0x58), going to wait
constexpr uint8_t kMtxLockPrologue[7] = {0x33, 0xD2, 0xE9, 0xE9, 0xFC, 0xFF, 0xFF};
constexpr uint8_t kMtxUnlockPrologue[8] = {0x48, 0x83, 0xEC, 0x28, 0x83, 0x69, 0x4C, 0x01};
constexpr uint8_t kPollPrologue[16] = {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55,
                                       0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60};
// Loader call sites (the bytes before each return address: mov rcx,r13 / mov rcx,rbx; call _Mtx_lock).
constexpr uint8_t kPassSite[8] = {0x49, 0x8B, 0xCD, 0xE8, 0x70, 0xCB, 0x12, 0x01};
constexpr uint8_t kIdleSite[8] = {0x48, 0x8B, 0xCB, 0xE8, 0xB3, 0xC9, 0x12, 0x01};

// Manager fields.
// Vectors {begin, end, cap} of 16-byte elements: three of shared_ptr<Request>, then the pool of
// preloaded resources {u32 id, resource*}: a submit whose id is in the pool takes its resource
// out (ready at once) instead of starting a load, so the pool is sim state too.
constexpr int kVectors = 4;
constexpr uintptr_t kOffQueues[kVectors] = {0x128, 0x140, 0x158, 0x170};
// Where each vector's storage is allocated (M's destructor +0x380d5c0 frees them): the battle
// heap for all but +0x158, which uses heap +0x4b0. Battle-heap storage is rolled back with the
// heap, so a load only puts the vector's pointers back; +0x158's contents are copied.
constexpr bool kStorageInBattleHeap[kVectors] = {true, true, false, true};
constexpr int kPending = 2;                                  // +0x158: polled by the loader
constexpr uintptr_t kOffRunning = 0x1a8;                     // u8: loader keeps running
// Request fields.
constexpr uintptr_t kOffReqReady = 0x4c;   // u8
constexpr uintptr_t kOffReqHandle = 0x50;  // resource handle polled

using MtxFn = int(__cdecl*)(void*);
using PollFn = uint64_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
MtxFn g_lock = nullptr;  // trampoline after hooking
MtxFn g_unlock = nullptr;
PollFn g_poll = nullptr;
bool g_installed = false;

struct Entry {
  uintptr_t obj, ctrl;  // shared_ptr: object, MSVC _Ref_count_base (+8 uses, +0xc weaks)
};

std::atomic<bool> g_park{false};      // loader must wait at the top of its loop
std::atomic<bool> g_in_pass{false};   // loader is between the top of a pass and its next lock
std::atomic<bool> g_parked{false};

struct Saved {
  bool valid = false;
  uintptr_t m = 0;
  std::vector<Entry> q[kVectors];
  uintptr_t hdr[kVectors][3] = {};  // begin, end, cap
};
Saved g_saved_ring[ring::kSlots];  // per rollback-window slot
bool g_layout_logged = false;
// +0x158's live storage, captured by pre_load(): M is a static in the exe's .data, and the
// battle-heap load's .data chunk restore can rewind +0x158's begin/end/cap along with the pool's
// (same 0x40 chunk) to storage that has since been freed in heap +0x4b0.
uintptr_t g_live_hdr[3] = {};
bool g_live_valid = false;

// Diagnostics (sync test): log submits made while the loader is parked, tagged with the phase.
using SubmitFn = uintptr_t*(__fastcall*)(uintptr_t, uintptr_t*, uint32_t, int32_t, uint8_t);
SubmitFn g_submit = nullptr;
std::atomic<char> g_phase{'-'};
std::atomic<int> g_diag_budget{0};

struct Stats {
  uint64_t polls = 0, completed = 0, loads = 0, restore_errors = 0, park_timeouts = 0;
  size_t max_pending = 0;
} g_st;

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}

uintptr_t manager() { return at<uintptr_t>(mem::rva(kRvaManager)); }
bool running(uintptr_t m) { return m && *reinterpret_cast<volatile uint8_t*>(m + kOffRunning) != 0; }

int __cdecl hook_mtx_lock(void* mtx) {
  const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::image_base();
  if (ret == kRetLoaderPass) {
    g_in_pass = false;
    if (g_park.load()) {
      g_parked = true;
      while (g_park.load() && running(reinterpret_cast<uintptr_t>(mtx))) Sleep(1);
      g_parked = false;
    }
    g_in_pass = true;
  } else if (ret == kRetLoaderIdle) {
    g_in_pass = false;
  }
  return g_lock(mtx);
}

size_t vec_count(uintptr_t m, int i) {
  return (at<uintptr_t>(m + kOffQueues[i] + 8) - at<uintptr_t>(m + kOffQueues[i])) / sizeof(Entry);
}

bool pool_has(uintptr_t m, uint32_t id) {
  for (auto p = at<uintptr_t>(m + kOffQueues[3]); p < at<uintptr_t>(m + kOffQueues[3] + 8); p += sizeof(Entry))
    if (at<uint32_t>(p) == id) return true;
  return false;
}

uintptr_t* __fastcall hook_submit(uintptr_t m, uintptr_t* out, uint32_t id, int32_t kind, uint8_t flag) {
  const bool diag = g_park.load() && g_diag_budget.load() > 0;
  size_t before[4] = {};
  bool had = false;
  if (diag)
    for (int i = 0; i < 4; ++i) before[i] = vec_count(m, i), had = pool_has(m, id);
  uintptr_t* r = g_submit(m, out, id, kind, flag);
  // Requests that start a load (pool miss) are the interesting ones: where they come from.
  if (diag && !had && g_diag_budget.fetch_sub(1) > 0) {
    void* frames[14] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 14, frames, nullptr);
    char stack[256];
    int len = 0;
    for (USHORT i = 0; i < n && len < 90; ++i) {
      const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
      const uintptr_t base = mem::image_base();
      if (a > base && a < base + 0x9000000)
        len += sprintf_s(stack + len, sizeof(stack) - len, " +0x%llx", static_cast<unsigned long long>(a - base));
    }
    stack[len] = 0;
    const uintptr_t req = out ? out[0] : 0;
    const uintptr_t h = req ? at<uintptr_t>(req + kOffReqHandle) : 0;
    RB_LOG("[async] load-starting submit %c id 0x%x kind %d: req %p ready %u handle %p (+0x20 %p, refs %08x) | %s, %s | stack%s",
           g_phase.load(), id, kind, reinterpret_cast<void*>(req), req ? at<uint8_t>(req + kOffReqReady) : 0,
           reinterpret_cast<void*>(h), h ? reinterpret_cast<void*>(at<uintptr_t>(h + 0x20)) : nullptr,
           h ? at<uint32_t>(h) : 0, world_update::in_world() ? "in world" : "OUTSIDE world",
           sync_test::in_step() ? "in a test frame" : "BETWEEN test frames", stack);
  }
  if (false) {
    const uintptr_t req = out ? out[0] : 0;
    RB_LOG("[async] submit %c id 0x%x kind %d flag %u | pool %zu (id %s) q %zu/%zu/%zu -> pool %zu q %zu/%zu/%zu | "
           "req %p ready %u res %p",
           g_phase.load(), id, kind, flag, before[3], had ? "in" : "NOT in", before[0], before[1], before[2],
           vec_count(m, 3), vec_count(m, 0), vec_count(m, 1), vec_count(m, 2), reinterpret_cast<void*>(req),
           req ? at<uint8_t>(req + kOffReqReady) : 0, req ? reinterpret_cast<void*>(at<uintptr_t>(req + kOffReqHandle)) : nullptr);
  }
  return r;
}

// Pass A's view of each instance's track times, restored before pass B checks the same request
// (the instance isn't rolled back, so A's advance would make B see it one frame later).
using PlayingFn = uint64_t(__fastcall*)(uintptr_t req, uintptr_t ctx, uintptr_t p3, uint32_t p4);
PlayingFn g_playing = nullptr;
constexpr size_t kTrackStride = 0xf0, kTrackState = 0xec, kMaxTracks = 64;
struct TrackSnap {
  uintptr_t handle = 0, tracks = 0;
  uint32_t count = 0;
  std::vector<std::array<uint8_t, 16>> state;
  uint8_t result_a = 0xff;
  bool used_b = false;
  char view_a[160] = "";  // request flags/predicate as A's first call saw them
};

// Request flags, predicate and track 0 as the check is about to see them (for the differs log).
void req_view(uintptr_t req, uintptr_t trk, uint32_t n, char* out, size_t cap) {
  const uintptr_t pred = at<uintptr_t>(req + 0x58);
  uint32_t pred_fn = 0;
  if (pred) {
    const uintptr_t fn = at<uintptr_t>(at<uintptr_t>(pred) + 8), base = mem::image_base();
    pred_fn = fn > base && fn < base + 0x9000000 ? static_cast<uint32_t>(fn - base) : 0xffffffff;
  }
  float cur = 0, end = 0;
  uint32_t flag = 0;
  if (trk && n) {
    cur = at<float>(trk + kTrackState);
    end = at<float>(trk + kTrackState + 8);
    flag = at<uint32_t>(trk + kTrackState + 0xc) & 1;
  }
  sprintf_s(out, cap, "ready %u busy %u skip %u frame %d pred %p (fn +0x%x) trk0 cur %.2f end %.2f flag %u",
            at<uint8_t>(req + 0x4c), at<uint8_t>(req + 0x4d), at<uint8_t>(req + 0x4e), at<int>(req + 0x60),
            reinterpret_cast<void*>(pred), pred_fn, cur, end, flag);
}
// By request, every check of it in pass A this test cycle, in order (step thread only); pass B's k-th check
// of a request is matched with A's k-th (a deep cycle runs several frames per pass).
std::unordered_map<uintptr_t, std::vector<TrackSnap>> g_tracks;
std::unordered_map<uintptr_t, size_t> g_b_next;
struct PlayStats {
  uint64_t restored = 0, same = 0, differ = 0, unmatched = 0, nudged = 0;
} g_play;
int g_play_logged = 0;

uintptr_t track_block(uintptr_t req, uintptr_t& handle, uint32_t& n) {
  n = 0;
  handle = at<uintptr_t>(req + kOffReqHandle);
  if (!handle) return 0;
  const uintptr_t obj = at<uintptr_t>(handle + 0x20);
  if (!obj) return 0;
  const uintptr_t trk = at<uintptr_t>(obj + 0xa0);
  if (!trk) return 0;
  n = at<uint32_t>(trk + 200);
  return n <= kMaxTracks ? trk : 0;
}

uint64_t __fastcall hook_playing(uintptr_t req, uintptr_t ctx, uintptr_t p3, uint32_t p4) {
  const char ph = g_phase.load();
  if (!req || (ph != 'A' && ph != 'B') || !sync_test::in_step()) return g_playing(req, ctx, p3, p4);
  uintptr_t handle = 0;
  uint32_t n = 0;
  const uintptr_t trk = track_block(req, handle, n);
  if (ph == 'A') {
    std::vector<TrackSnap>& v = g_tracks[req];
    const size_t idx = v.size();
    const bool fresh = idx < 64;
    if (fresh) {
      v.emplace_back();
      TrackSnap& s = v.back();
      s.handle = handle;
      s.tracks = trk;
      s.count = n;
      req_view(req, trk, n, s.view_a, sizeof(s.view_a));
      for (uint32_t i = 0; trk && i < n; ++i) {
        std::array<uint8_t, 16> st;
        std::memcpy(st.data(), reinterpret_cast<void*>(trk + kTrackState + i * kTrackStride), 16);
        s.state.push_back(st);
      }
    }
    const uint64_t r = g_playing(req, ctx, p3, p4);
    if (fresh) g_tracks[req][idx].result_a = static_cast<uint8_t>(r);
    return r;
  }
  // Pass B: put A's starting view back (same request and instance only), then compare.
  auto it = g_tracks.find(req);
  const size_t bi = g_b_next[req]++;
  TrackSnap* s = it != g_tracks.end() && bi < it->second.size() ? &it->second[bi] : nullptr;
  if (s) {
    if (s->handle == handle && s->tracks == trk && s->count == n && trk) {
      for (uint32_t i = 0; i < n; ++i)
        std::memcpy(reinterpret_cast<void*>(trk + kTrackState + i * kTrackStride), s->state[i].data(), 16);
      ++g_play.restored;
    } else {
      ++g_play.unmatched;
    }
  }
  // Steer B to A's verdict through the game's own code (so its side effects run as in A): the check
  // passes on a flagged track with cur < end and fails when no track is flagged. Only the bytes
  // changed here are put back afterwards, unless the call rewrote them.
  struct Nudge {
    uintptr_t at;
    uint32_t before, forced;
  };
  std::vector<Nudge> nudges;
  const auto nudge32 = [&](uintptr_t a, uint32_t v) {
    const uint32_t old = at<uint32_t>(a);
    if (old == v) return;
    nudges.push_back({a, old, v});
    at<uint32_t>(a) = v;
  };
  if (s && s->result_a != 0xff && trk && n && s->handle == handle && s->tracks == trk) {
    if (s->result_a) {
      const uintptr_t t = trk + kTrackState;  // track 0: flag on, end after cur
      nudge32(t + 0xc, at<uint32_t>(t + 0xc) | 1);
      const float cur = at<float>(t);
      if (!(at<float>(t + 8) > cur)) {
        const float end = cur + 1.0f;
        uint32_t bits;
        std::memcpy(&bits, &end, 4);
        nudge32(t + 8, bits);
      }
    } else {
      for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t f = trk + kTrackState + i * kTrackStride + 0xc;
        nudge32(f, at<uint32_t>(f) & ~1u);
      }
    }
  }
  char view_b[160];
  req_view(req, trk, n, view_b, sizeof(view_b));
  const uint64_t r = g_playing(req, ctx, p3, p4);
  for (const Nudge& nd : nudges)
    if (at<uint32_t>(nd.at) == nd.forced) at<uint32_t>(nd.at) = nd.before;
  if (!nudges.empty()) ++g_play.nudged;
  if (s && s->result_a != 0xff) {
    if (static_cast<uint8_t>(r) == s->result_a) {
      ++g_play.same;
    } else {
      ++g_play.differ;
      if (g_play_logged++ < 10)
        RB_LOG("[async] instance check differs: req %p handle %p (A %p) tracks %u: A %u, B %u%s | A saw: %s | B saw: %s",
               reinterpret_cast<void*>(req), reinterpret_cast<void*>(handle), reinterpret_cast<void*>(s->handle), n,
               s->result_a, static_cast<unsigned>(static_cast<uint8_t>(r)), nudges.empty() ? "" : " (after nudging)",
               s->view_a, view_b);
    }
  }
  return r;
}

void release(uintptr_t ctrl) {
  if (!ctrl) return;
  if (_InterlockedDecrement(reinterpret_cast<volatile long*>(ctrl + 8)) != 0) return;
  using Fn = void(__fastcall*)(uintptr_t);
  const uintptr_t vt = at<uintptr_t>(ctrl);
  reinterpret_cast<Fn>(at<uintptr_t>(vt))(ctrl);  // destroy the object
  if (_InterlockedDecrement(reinterpret_cast<volatile long*>(ctrl + 0xc)) == 0)
    reinterpret_cast<Fn>(at<uintptr_t>(vt + 8))(ctrl);  // delete the control block
}

std::vector<Entry> read_queue(uintptr_t m, int i) {
  const auto* b = reinterpret_cast<const Entry*>(at<uintptr_t>(m + kOffQueues[i]));
  const auto* e = reinterpret_cast<const Entry*>(at<uintptr_t>(m + kOffQueues[i] + 8));
  return b && e > b ? std::vector<Entry>(b, e) : std::vector<Entry>{};
}

// What the loader does in a pass, done in place: poll each pending request (+0x158) and remove
// the ready ones. Requests stay in the game's queue, so match teardown still sees all of them.
// Runs on the update thread between steps, when no step can submit.
void pump() {
  const uintptr_t m = manager();
  if (!running(m)) return;
  g_lock(reinterpret_cast<void*>(m));
  const auto pending = read_queue(m, kPending);
  g_unlock(reinterpret_cast<void*>(m));
  if (pending.empty()) return;
  if (pending.size() > g_st.max_pending) g_st.max_pending = pending.size();
  const uintptr_t ctx = at<uintptr_t>(at<uintptr_t>(mem::rva(kRvaAppGlobal)) + 0x208);
  std::vector<Entry> done;
  for (const Entry& e : pending) {
    const uint8_t ready = static_cast<uint8_t>(g_poll(at<uintptr_t>(e.obj + kOffReqHandle), 0, ctx, 0));
    at<uint8_t>(e.obj + kOffReqReady) = ready;
    if (ready) done.push_back(e);
  }
  g_st.polls += pending.size();
  if (g_diag_budget.load() > 0 && g_park.load()) {
    g_diag_budget.fetch_sub(1);
    RB_LOG("[async] pump at save: %zu pending, %zu ready", pending.size(), done.size());
  }
  if (done.empty()) return;
  g_lock(reinterpret_cast<void*>(m));
  const uintptr_t q = m + kOffQueues[kPending];
  auto* b = reinterpret_cast<Entry*>(at<uintptr_t>(q));
  auto* e = reinterpret_cast<Entry*>(at<uintptr_t>(q + 8));
  auto* out = b;
  for (auto* it = b; it != e; ++it) {
    bool is_done = false;
    for (const Entry& d : done) is_done = is_done || (d.obj == it->obj && d.ctrl == it->ctrl);
    if (!is_done) *out++ = *it;
  }
  at<uintptr_t>(q + 8) = reinterpret_cast<uintptr_t>(out);
  g_unlock(reinterpret_cast<void*>(m));
  for (const Entry& d : done) release(d.ctrl);  // the queue's reference (outside the lock: may destroy)
  g_st.completed += done.size();
}

void park_loader() {
  if (g_park.exchange(true)) return;
  // Let a pass in progress finish (it touches requests outside the lock).
  const ULONGLONG t0 = GetTickCount64();
  while (g_in_pass.load() && !g_parked.load()) {
    if (GetTickCount64() - t0 > 500) {
      ++g_st.park_timeouts;
      RB_LOG("[async] loader still in a pass after 500 ms; continuing");
      break;
    }
    Sleep(1);
  }
}

bool site_matches(uintptr_t ret_rva, const uint8_t* bytes, const char* what) {
  return build::prologue_matches(ret_rva - 8, bytes, 8, what);
}
}  // namespace

bool install() {
  if (g_installed) return true;
  if (!build::supported() ||
      !build::prologue_matches(kRvaMtxLock, kMtxLockPrologue, sizeof(kMtxLockPrologue), "_Mtx_lock") ||
      !build::prologue_matches(kRvaMtxUnlock, kMtxUnlockPrologue, sizeof(kMtxUnlockPrologue), "_Mtx_unlock") ||
      !build::prologue_matches(kRvaPoll, kPollPrologue, sizeof(kPollPrologue), "resource ready check") ||
      !site_matches(kRetLoaderPass, kPassSite, "async loader lock site") ||
      !site_matches(kRetLoaderIdle, kIdleSite, "async loader idle site"))
    return false;
  if (!build::prologue_matches(kRvaSubmit, kSubmitPrologue, sizeof(kSubmitPrologue), "async submit")) return false;
  g_unlock = reinterpret_cast<MtxFn>(mem::rva(kRvaMtxUnlock));
  g_poll = reinterpret_cast<PollFn>(mem::rva(kRvaPoll));
  void* target = reinterpret_cast<void*>(mem::rva(kRvaMtxLock));
  g_installed = MH_CreateHook(target, reinterpret_cast<void*>(&hook_mtx_lock), reinterpret_cast<void**>(&g_lock)) ==
                    MH_OK &&
                rb::hooking::enable(target) == MH_OK;
  void* submit = reinterpret_cast<void*>(mem::rva(kRvaSubmit));
  g_installed = g_installed &&
                MH_CreateHook(submit, reinterpret_cast<void*>(&hook_submit), reinterpret_cast<void**>(&g_submit)) ==
                    MH_OK &&
                rb::hooking::enable(submit) == MH_OK;
  if (g_installed && build::prologue_matches(kRvaPlaying, kPlayingPrologue, sizeof(kPlayingPrologue), "instance check")) {
    void* pl = reinterpret_cast<void*>(mem::rva(kRvaPlaying));
    const bool ok = MH_CreateHook(pl, reinterpret_cast<void*>(&hook_playing), reinterpret_cast<void**>(&g_playing)) ==
                        MH_OK &&
                    rb::hooking::enable(pl) == MH_OK;
    RB_LOG("[async] instance check hook %s", ok ? "ok" : "FAILED");
  }
  RB_LOG("[async] async request manager hooks %s", g_installed ? "ok" : "FAILED");
  return g_installed;
}

void pre_save() {
  if (!g_installed) return;
  park_loader();
  pump();
}

void begin_cycle() {
  g_tracks.clear();
  g_b_next.clear();
}

void save(bool quiet) {
  if (!g_installed) return;
  park_loader();
  pump();
  Saved& sv = g_saved_ring[ring::save_slot()];
  sv = Saved{};
  const uintptr_t m = manager();
  if (!running(m)) return;
  g_lock(reinterpret_cast<void*>(m));
  for (int i = 0; i < kVectors; ++i) {
    sv.q[i] = read_queue(m, i);
    for (int k = 0; k < 3; ++k) sv.hdr[i][k] = at<uintptr_t>(m + kOffQueues[i] + 8 * k);
  }
  g_unlock(reinterpret_cast<void*>(m));
  if (!g_layout_logged) {
    g_layout_logged = true;
    uintptr_t base = 0, end = 0, wrapper = 0;
    battle_heap::region(base, end, wrapper);
    const auto where = [&](uintptr_t p) { return !p ? "null" : p >= base && p < end ? "battle heap" : "elsewhere"; };
    RB_LOG("[async] manager %p in %s; storage +0x128 %s, +0x140 %s, +0x158 %s, pool +0x170 %s",
           reinterpret_cast<void*>(m), where(m), where(sv.hdr[0][0]), where(sv.hdr[1][0]),
           where(sv.hdr[2][0]), where(sv.hdr[3][0]));
  }
  sv.m = m;
  sv.valid = true;
  if (!quiet)
    RB_LOG("[async] save: queues %zu/%zu/%zu, pool %zu", sv.q[0].size(), sv.q[1].size(),
           sv.q[2].size(), sv.q[3].size());
}

void load(bool quiet) {
  const Saved& sv = g_saved_ring[ring::load_slot()];
  if (!g_installed || !sv.valid) return;
  const uintptr_t m = manager();
  if (m != sv.m || !running(m)) return;
  size_t now[kVectors];
  for (int i = 0; i < kVectors; ++i) now[i] = vec_count(m, i);
  g_lock(reinterpret_cast<void*>(m));
  for (int i = 0; i < kVectors; ++i) {
    const uintptr_t q = m + kOffQueues[i];
    if (kStorageInBattleHeap[i]) {  // contents came back with the heap; point at them again
      for (int k = 0; k < 3; ++k) at<uintptr_t>(q + 8 * k) = sv.hdr[i][k];
      continue;
    }
    if (g_live_valid)  // undo the .data chunk restore: keep the live storage
      for (int k = 0; k < 3; ++k) at<uintptr_t>(q + 8 * k) = g_live_hdr[k];
    const uintptr_t b = at<uintptr_t>(q), cap = at<uintptr_t>(q + 0x10);
    const size_t n = sv.q[i].size();
    if (n * sizeof(Entry) > cap - b || (n && !b)) {  // capacity only grows between a save and a load
      ++g_st.restore_errors;
      continue;
    }
    if (n) std::memcpy(reinterpret_cast<void*>(b), sv.q[i].data(), n * sizeof(Entry));
    at<uintptr_t>(q + 8) = b + n * sizeof(Entry);
  }
  g_unlock(reinterpret_cast<void*>(m));
  g_live_valid = false;
  ++g_st.loads;
  bool changed = false;
  for (int i = 0; i < kVectors; ++i) changed = changed || now[i] != sv.q[i].size();
  if (changed && g_diag_budget.load() > 0) {
    g_diag_budget.fetch_sub(1);
    RB_LOG("[async] load: q %zu/%zu/%zu pool %zu -> restored q %zu/%zu/%zu pool %zu", now[0], now[1], now[2], now[3],
           sv.q[0].size(), sv.q[1].size(), sv.q[2].size(), sv.q[3].size());
  }
  if (!quiet)
    RB_LOG("[async] load: queues %zu/%zu/%zu, pool %zu restored", sv.q[0].size(), sv.q[1].size(),
           sv.q[2].size(), sv.q[3].size());
}

void pre_load() {
  g_live_valid = false;
  const Saved& sv = g_saved_ring[ring::load_slot()];
  if (!g_installed || !sv.valid) return;
  const uintptr_t m = manager();
  if (m != sv.m || !running(m)) return;
  for (int k = 0; k < 3; ++k) g_live_hdr[k] = at<uintptr_t>(m + kOffQueues[kPending] + 8 * k);
  g_live_valid = true;
}

void set_phase(char phase) {
  if (g_phase.exchange(phase) == '-' && phase != '-') g_diag_budget = 120;
}

void close() {
  if (!g_installed) return;
  begin_cycle();
  for (Saved& sv : g_saved_ring) sv = Saved{};
  g_park = false;
}


void log_stats() {
  if (!g_installed) return;
  RB_LOG("[async] %llu polls at saves, %llu requests completed, max %zu pending, %llu loads, %llu restore errors, "
         "%llu park timeouts",
         static_cast<unsigned long long>(g_st.polls), static_cast<unsigned long long>(g_st.completed), g_st.max_pending,
         static_cast<unsigned long long>(g_st.loads), static_cast<unsigned long long>(g_st.restore_errors),
         static_cast<unsigned long long>(g_st.park_timeouts));
  RB_LOG("[async] instance checks in B: %llu with A's track times restored, %llu nudged to A's verdict, %llu same "
         "result as A, %llu different, %llu unmatched (other request/instance)",
         static_cast<unsigned long long>(g_play.restored), static_cast<unsigned long long>(g_play.nudged),
         static_cast<unsigned long long>(g_play.same),
         static_cast<unsigned long long>(g_play.differ), static_cast<unsigned long long>(g_play.unmatched));
}
}  // namespace rb::async_req
