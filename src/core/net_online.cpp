#include "core/net_online.h"

#include <windows.h>

#include <MinHook.h>
#include <intrin.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/diagnostics.h"
#include "core/memory.h"
#include "core/net_link.h"
#include "core/net_probe.h"
#include "core/steam_probe.h"
#include "hooks/battle_input.h"
#include "hooks/frame_step.h"

namespace rb::net_online {
namespace {
// docs/notes/09-netcode.md
constexpr uintptr_t kRvaNetDevSys = 0x5e09500;  // online device system*; session* at +0x2dd0
constexpr uintptr_t kOffSession = 0x2dd0;
constexpr uintptr_t kOffCounter = 0xe59;  // u8, the same on both PCs (the input messages carry it)
constexpr uintptr_t kOffIndex = 0xe50, kOffCount = 0xe74, kOffEntries = 0xe5c;  // entries: 0xc each, id at +0
constexpr uintptr_t kRvaPadSync = 0x3945330, kRvaReady = 0x37ba9b0, kRvaRingRead = 0x37ba880;
constexpr uintptr_t kRvaPresent = 0x37baad0, kRvaDeliver = 0x37b6c30;
constexpr uint8_t kPadSyncPro[] = {0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0xB8};
constexpr uint8_t kReadyPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
constexpr uint8_t kRingReadPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48};
constexpr uint8_t kDeliverPro[] = {0x40, 0x53, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xF1, 0x8B, 0xFA, 0x48, 0x8D, 0x0D, 0x17};
// Latency (round trip, ms) -> delay frames: ceil(x * 2997 / 100000), 2..24 (one-way at 59.94 Hz). Every delay
// decision goes through it: session start (+0x37bb790, +0x37bb6b0) and the adaptive history (+0x37ba340).
constexpr uintptr_t kRvaLatFrames = 0x37c3760;
// Where the session start (+0x37bb790; slot 0x3f0 of both session classes, called by the online match states
// +0x3945950 / +0x3945e40 once every remote is ready: each round) returns from it: `call +0x37c3760` at +0x37bb81d.
constexpr uintptr_t kRvaStartLatRet = 0x37bb822;
constexpr uint8_t kLatFramesPro[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x0D, 0xEA, 0xFA, 0xF7, 0x04};
// Prediction stops (the game waits, as stock) this many frames past the newest confirmed remote input, the
// same on every PC. The save ring (ring::kSlots = 12) reaches 11 displayed
// frames back: these plus the frames held or waited in between. At most 6 (user, 2026-12-19; 4 before).
constexpr uint32_t kMaxAhead = 6;
constexpr double kFrameMs = 1000.0 / 59.94;
// Scenes (character intros, KO, results: every battle-flow state but the round's) run without prediction, so the game
// waited for each remote input: with a delay of 2 at ~137 ms it stood still every other frame (run 18). Instead both
// players' inputs take effect kSceneLag frames later there, on both PCs alike: session frame i runs with the inputs of
// i - kSceneLag, which have arrived. Decided per session frame from recorded, confirmed states (scene_lagged), so both
// PCs switch at the same frame. The same on every client: part of the protocol (net_link's kProto).
constexpr uint32_t kSceneLag = 6;
constexpr uint32_t kSceneSettle = 5;   // a scene counts from its 5th frame: no rollback can change it any more
constexpr uint32_t kSceneFirst = 40;   // and not in a session's first frames: the two PCs start recording a few apart
// The end of a round: one PC picks the last frame both run, index - 1 + delay (the last one its inputs were sent
// for), and tells the other, which can't be past it yet. With lagged inputs it can be kSceneLag further on, so the
// stop has to be too: the delay the picker reads there is kSceneLag higher.
constexpr uintptr_t kRvaPickStop = 0x39450d0;
constexpr uintptr_t kRvaDelay[2] = {0x37c1550, 0x37bf7f0};  // session vtable +0x430, per session class
constexpr uintptr_t kOffVtDelay = 0x430;
constexpr uint8_t kPickStopPro[] = {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x40, 0xA8};
constexpr uint8_t kDelayPro[2][16] = {{0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x0D, 0xFA, 0x1C, 0xF8, 0x04},
                                      {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x0D, 0x5A, 0x3A, 0xF8, 0x04}};
// Operation code -> input bit it toggles (+0x48f6550).
constexpr uint32_t kOpBit[18] = {0x1,    0x2,    0x4,     0x8,     0x40,    0x80,    0x100,   0x200,    0x1000,
                                 0x2000, 0x4000, 0x8000,  0x10000, 0x20000, 0x40000, 0x80000, 0x100000, 0x200000};
constexpr uint32_t kNone = UINT32_MAX;

// The room's host (S+0xe54) runs its own pad_sync state, the guest the one above. Same ready check, ring read,
// delivery and index; state +0x34 / +0x3c trade places (host: +0x34 the stop mode, +0x3c the delay change).
constexpr uintptr_t kRvaPadSyncHost = 0x39446b0;
constexpr uint8_t kPadSyncHostPro[] = {0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0xC8};
using PadSync_t = uint64_t(__fastcall*)(uintptr_t);
using Ready_t = uint64_t(__fastcall*)(uintptr_t);
using RingRead_t = uint32_t(__fastcall*)(uintptr_t, uint32_t, uint32_t);
using Present_t = bool(__fastcall*)(uintptr_t, uint32_t, uint32_t);
using Deliver_t = void(__fastcall*)(uint32_t, uint32_t);
using LatFrames_t = uint64_t(__fastcall*)(uint64_t);
LatFrames_t g_orig_lat = nullptr;
using PickStop_t = uint64_t(__fastcall*)(uintptr_t);
using Delay_t = uint64_t(__fastcall*)(uintptr_t);
PickStop_t g_orig_stop = nullptr;
Delay_t g_orig_delay[2] = {};
Deliver_t g_orig_deliver = nullptr;
PadSync_t g_orig_pad[2] = {};  // guest, host
Ready_t g_orig_ready = nullptr;
RingRead_t g_orig_read = nullptr;

bool g_enabled = false, g_hooked = false;
std::atomic<bool> g_active{false}, g_predict{false}, g_broken{false};
std::mutex g_m;

// Parts of the state compared besides the fighters' positions: which one differs first points at a desync's cause.
// Logged only, not counted as BAD, until two-PC runs show that each of them normally matches.
constexpr int kParts = 8;
constexpr const char* kPartName[kParts] = {"health", "gauge", "move", "clock", "random", "flow random", "flow", "phase"};
using Parts = std::array<uint64_t, kParts>;  // one value each (fighters: P1 low, P2 high half)

// Per session frame.
struct Rec {
  uint32_t frame = kNone;
  uint32_t local = 0, used = 0, actual = 0;
  bool local_ok = false, used_ok = false, predicted = false, known = false;
  bool hashed = false;
  uint64_t hash = 0;        // every 30th frame: compared with the peer's
  uint64_t frame_hash = 0;  // every frame (0: none): logged at a round's first mismatch, to compare the two logs
  int phase = -1;           // the fighters' phase after it
  Parts parts{};
  bool parts_ok = false;
  bool scene = false;       // the battle flow wasn't in a round after it (note_scene)
  bool lagged = false;      // ran with the inputs of kSceneLag frames before
};
struct Ent {  // the remote's message entry for a frame
  uint32_t frame = kNone;
  uint8_t kind = 0xff;  // 0 = input, 1 = toggles of the previous frame's input
  uint32_t raw = 0;
  uint8_t ops[4] = {0xff, 0xff, 0xff, 0xff};
};
constexpr uint32_t kN = 1024;
Rec g_rec[kN];

// Every pass of the newest frames (run 33: a re-run frame placed a fighter differently from a frame run once). Written
// to the log at a round's first mismatch only: the first section that differs between the two PCs' logs is where to look.
constexpr size_t kFighterBytes = 0x1c90, kSecBytes = 0x100, kSecs = (kFighterBytes + kSecBytes - 1) / kSecBytes;
struct Pass {
  uint32_t frame = kNone, local = 0, remote = 0;
  bool predicted = false;
  std::array<uint64_t, 14> vals{};
  uint16_t sec[2][kSecs] = {};  // each 0x100 bytes of a fighter, pointers left out
};
constexpr size_t kPasses = 256;
Pass g_pass[kPasses];
uint64_t g_passes = 0;  // since the records were cleared
Ent g_ent[kN];
Rec& rec(uint32_t f) {
  Rec& r = g_rec[f % kN];
  if (r.frame != f) {
    r = Rec{};
    r.frame = f;
  }
  return r;
}
const Rec* rec_if(uint32_t f) {
  const Rec& r = g_rec[f % kN];
  return r.frame == f ? &r : nullptr;
}
std::atomic<uint32_t> g_remote_id{kNone}, g_local_id{kNone};
uint32_t g_known_upto = kNone;  // contiguous
uint32_t g_mis_min = kNone;
uint32_t g_newest_pred = kNone;
std::atomic<uint32_t> g_consumed{kNone};
uint32_t g_redeliver = kNone;
bool g_redeliver_held = false;                   // the target frame's pause bit
int g_miss_lines = 0;
bool g_live_hold = false, g_live_hold_seen = false;  // pad_sync's answer in a rollback's own frame
std::map<uint32_t, uint64_t> g_peer_hash, g_my_hash;  // session frame -> hash (last 64 of each)

// pad_sync state (its argument): +0x34 a delay change is scheduled (target index +0x38), +0x3c another mode
// (devices get 0); in both the consume path neither stores nor sends the local input (docs/notes/09-netcode.md).
constexpr uintptr_t kOffStDelayChange = 0x34, kOffStDelayAt = 0x38, kOffStOther = 0x3c;
struct Stats {
  uint64_t consumed = 0, forced = 0, forced_known = 0, waits = 0, arrived = 0, mispredicted = 0, disagree = 0,
           checks_ok = 0, checks_bad = 0, delivered = 0, held_state = 0, hash_zero = 0, level_holds = 0,
           lagged = 0, scene_waits = 0, wants = 0, from_peer = 0;
  uint32_t max_ahead = 0;
} g_st;
ULONGLONG g_report = 0;
int g_bad_lines = 0;
bool g_bad_dumped = false;  // this round's per-frame hashes are logged
int g_last_phase = -1, g_phase_lines = 0;
constexpr uintptr_t kRvaFighterPhase = 0x5ed850c;  // 1 waiting for both fighters, 2 ready (intro), 3 fight
int g_rerun_pad_lines = 0;

thread_local bool t_in_pad = false, t_forced = false;
thread_local bool t_lagged = false;          // this index runs with lagged inputs
thread_local uint32_t t_read_id = kNone;     // pad_sync read this player's input of t_index: its delivery comes next
thread_local bool t_pick_stop = false;
bool g_lagging = false;                      // last consumed frame (for the log; under g_m)
int g_scene_lines = 0;
thread_local uint32_t t_index = kNone;
thread_local uintptr_t t_state = 0;
int g_flag_lines = 0, g_check_lines = 0;
uint8_t g_last_flags = 0;

template <class T>
bool rd(uintptr_t a, T& out) {
  __try {
    out = *reinterpret_cast<const volatile T*>(a);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
uintptr_t session() {
  uintptr_t sys = 0, s = 0;
  if (!rd(mem::rva(kRvaNetDevSys), sys) || !sys || !rd(sys + kOffSession, s)) return 0;
  return s;
}
uint32_t index_of(uintptr_t S) {
  uint32_t i = kNone;
  return rd(S + kOffIndex, i) ? i : kNone;
}

// The game restarts the index at 0 every round: everything recorded by session frame belongs to one such run.
std::map<uint32_t, std::array<uint64_t, 14>> g_my_vals;  // what the hash of a checked frame was made of
uint32_t g_next_check = 30;
// One PC out of the round while the other plays on (run 23: the guest's round ended right at its start; nothing was
// compared any more, so the checks stayed "ok"). Hashes only go out in a round and shortly after it.
uint32_t g_scene_from = kNone, g_scene_to = kNone;  // our frames out of a round: the current stretch
uint32_t g_peer_check = kNone;                      // newest frame the peer sent a hash of
uint32_t g_unanswered = kNone;                      // first hash we sent after the peer's newest one
bool g_flow_bad = false;                            // logged for this round
std::map<uint32_t, uint64_t> g_peer_tags, g_my_tags;  // session frame -> the parts' tags (last 64 of each)
uint64_t g_part_ok[kParts] = {}, g_part_diff[kParts] = {};  // since the session started
bool g_part_seen[kParts] = {};                      // difference logged for this round
constexpr uint32_t kSceneSlack = 60;                // frames still hashed after a round's end (settling) are fewer
constexpr uint32_t kSilent = 150;                   // frames (5 checks) without a hash from the peer
// Frames this PC is ahead of the newest confirmed remote input (signed, smoothed). Both PCs send each other theirs
// every half second; the one with clearly more (it rolls back more) holds single frames until both are about level.
// Each hold moves the difference by 2, so it starts at 1.5 and then waits for new numbers. Without the peer's
// numbers (older build) g_level, worked out from the round trip, decides. That alone left run 27 at 201 against 2450
// rollbacks: the measured trip is too long (whole frames), so a PC 3 frames ahead looked level.
double g_ahead_avg = 0;
std::atomic<double> g_level{1.0};
bool g_hold = false;
double g_peer_ahead = 0;
uint64_t g_pad_calls = 0, g_peer_ahead_at = 0, g_last_hold = 0;  // pad_sync calls; 0 = never
constexpr uint64_t kAheadEvery = 30, kAheadFresh = 120;
// The newest contiguous confirmed remote input more than kMaxAhead behind: ask the peer for the next ones (its own,
// recorded inputs), every kWantEvery frames until they come. A frame we ran predicted is confirmed only by the game's
// packets, 3 frames each: lose 3 in a row and the game drops a late one, so it never came (run 39: confirmed stuck at
// 1380 for the rest of the match, both PCs at ~5 frames/s). kWantFrames per answer.
constexpr uint64_t kWantEvery = 6;
constexpr uint32_t kWantFrames = 8;
uint64_t g_want_at = 0;
int g_from_peer_lines = 0;
uint8_t session_counter();
bool want_hold(double ahead, bool held) {  // under g_m
  const bool heard = g_peer_ahead_at && g_pad_calls - g_peer_ahead_at < kAheadFresh;
  if (!heard) return !held && ahead >= 1 && g_ahead_avg > g_level.load() + 0.75;
  const double diff = g_ahead_avg - g_peer_ahead;
  return ahead >= 1 && diff > 1.5 && g_pad_calls - g_last_hold >= (diff < 3 ? 60u : 20u);
}
uint32_t g_last_index = kNone;
std::atomic<uint32_t> g_epoch{0};
void clear_records() {  // under g_m
  g_passes = 0;
  for (Rec& r : g_rec) r = Rec{};
  for (Ent& e : g_ent) e = Ent{};
  g_known_upto = kNone;
  g_mis_min = kNone;
  g_newest_pred = kNone;
  g_redeliver = kNone;
  g_consumed = kNone;
  g_peer_hash.clear();
  g_my_hash.clear();
  g_my_vals.clear();
  g_bad_dumped = false;
  g_lagging = false;
  g_next_check = 30;
  g_scene_from = g_scene_to = kNone;
  g_peer_check = kNone;
  g_unanswered = kNone;
  g_flow_bad = false;
  g_peer_tags.clear();
  g_my_tags.clear();
  for (bool& b : g_part_seen) b = false;
  g_ahead_avg = 0;
  g_hold = false;
  g_peer_ahead_at = 0;
}
// The session's index now (pad_sync, and each input message before it is stored; under g_m).
void note_index(uint32_t i) {
  if (i == kNone) return;
  if (g_last_index != kNone && i < g_last_index) {
    // The game's delay for the new round (vtable +0x430): a delay chosen again shows here.
    int game_delay = -1;
    uintptr_t vt = 0, fn = 0;
    if (const uintptr_t S = session(); S && rd(S, vt) && rd(vt + kOffVtDelay, fn) &&
                                       (fn == mem::rva(kRvaDelay[0]) || fn == mem::rva(kRvaDelay[1])))
      game_delay = static_cast<int>(reinterpret_cast<Delay_t>(fn)(S) & 0xff);
    RB_LOG("[online] session index restarted (%u -> %u; confirmed up to %u): records reset; the game's input delay %d",
           g_last_index, i, g_known_upto, game_delay);
    clear_records();
    ++g_epoch;
  }
  g_last_index = i;
}

uint32_t prediction() { return g_known_upto != kNone ? rec(g_known_upto).actual : 0; }

// Frame f's real remote input is v (under g_m).
void set_known(uint32_t f, uint32_t v) {
  Rec& r = rec(f);
  if (r.known) {
    if (r.actual != v) ++g_st.disagree;
    return;
  }
  r.actual = v;
  r.known = true;
  ++g_st.arrived;
  if (r.used_ok && r.used != v) {
    ++g_st.mispredicted;
    if (g_mis_min == kNone || f < g_mis_min) g_mis_min = f;
  }
  if (g_known_upto == kNone || f == g_known_upto + 1) g_known_upto = f;
}
// Decodes forward from the newest contiguous confirmed frame (under g_m).
void resolve() {
  for (int guard = 0; guard < 256; ++guard) {
    if (g_known_upto == kNone) return;
    const uint32_t f = g_known_upto + 1;
    const Rec* r = rec_if(f);
    if (r && r->known) {
      g_known_upto = f;
      continue;
    }
    const Ent& e = g_ent[f % kN];
    if (e.frame != f) return;
    uint32_t v;
    if (e.kind == 0) {
      v = e.raw;
    } else if (e.kind == 1) {
      v = rec(g_known_upto).actual;
      for (uint8_t op : e.ops)
        if (op < 18) v ^= kOpBit[op];
    } else {
      return;
    }
    set_known(f, v);
  }
}

// Session frame i runs with lagged inputs (under g_m). `stopping`: the round's end is set, where a scene can't end
// before the stop frame: the peer sends nothing more past it.
bool scene_lagged(uint32_t i, bool stopping) {
  if (i == kNone || i < kSceneFirst) return false;
  const Rec *a = rec_if(i - kSceneSettle), *b = rec_if(i - 1);
  if (!a || !b) return false;
  return (a->scene && b->scene) || (stopping && b->lagged);
}
// The inputs session frame i runs with: its own, or in a scene those of kSceneLag frames before (under g_m).
uint32_t local_for(const Rec& q) {
  const Rec* s = q.lagged ? rec_if(q.frame - kSceneLag) : &q;
  return s && s->local_ok ? s->local : 0;
}
uint32_t remote_for(const Rec& q) {
  if (q.lagged) {
    const Rec* s = rec_if(q.frame - kSceneLag);
    return s && s->known ? s->actual : 0;
  }
  return q.known ? q.actual : q.used_ok ? q.used : prediction();
}

// ---- hooks (pad_sync and what it asks; the frame task's thread) ----
template <int V>
uint64_t __fastcall hook_pad(uintptr_t st) {
  static std::atomic<bool> seen{false};
  if (!seen.exchange(true)) RB_LOG("[online] pad_sync: this PC runs the %s's", V ? "host" : "guest");
  if (!g_active.load(std::memory_order_relaxed)) return g_orig_pad[V](st);
  const uintptr_t S = session();
  const uint32_t i0 = S ? index_of(S) : kNone;
  {
    std::lock_guard lock(g_m);
    note_index(i0);
    const bool held = g_hold;  // never two frames in a row
    g_hold = false;
    ++g_pad_calls;
    if (i0 != kNone && g_known_upto != kNone) {
      const double ahead = static_cast<double>(static_cast<int32_t>(i0 - g_known_upto));
      g_ahead_avg += (ahead - g_ahead_avg) / 8;
      g_hold = want_hold(ahead, held);
      if (g_pad_calls % kAheadEvery == 0) net_link::send_ahead(i0, g_ahead_avg, session_counter());
      if (i0 > g_known_upto + kMaxAhead && g_pad_calls - g_want_at >= kWantEvery) {
        g_want_at = g_pad_calls;
        ++g_st.wants;
        net_link::send_want(g_known_upto + 1, session_counter());
      }
    }
  }
  if (frame_step::in_rerun_frame() && g_rerun_pad_lines++ < 10)
    RB_LOG("[online] PAD_SYNC IN A RE-RUN FRAME (index %u): the session update isn't guarded; expect a desync", i0);
  t_in_pad = true;
  t_forced = false;
  t_index = i0;
  t_state = st;
  t_read_id = kNone;
  {
    // Guest: +0x3c the round's end is set, +0x34 a delay change; the host the other way round.
    uint8_t stop = 0, change = 0;
    rd(st + (V ? kOffStDelayChange : kOffStOther), stop);
    rd(st + (V ? kOffStOther : kOffStDelayChange), change);
    std::lock_guard lock(g_m);
    t_lagged = !change && !g_broken.load() && scene_lagged(i0, stop != 0);
  }
  {
    uint8_t dc = 0, other = 0;
    uint32_t at = 0;
    rd(st + kOffStDelayChange, dc);
    rd(st + kOffStOther, other);
    rd(st + kOffStDelayAt, at);
    const uint8_t flags = static_cast<uint8_t>((dc ? 1 : 0) | (other ? 2 : 0));
    if (flags != g_last_flags && g_flag_lines++ < 40)
      RB_LOG("[online] pad_sync (%s) index %u: state +0x34 %u, +0x3c %u (+0x38 index %u)", V ? "host" : "guest", i0, dc,
             other, at);
    g_last_flags = flags;
  }
  const uint64_t r = g_orig_pad[V](st);
  t_in_pad = false;
  if (S && i0 != kNone && index_of(S) == i0 + 1) {
    g_consumed = i0;
    std::lock_guard lock(g_m);
    ++g_st.consumed;
    rec(i0).lagged = t_lagged;
    if (t_lagged) ++g_st.lagged;
    if (t_lagged != g_lagging) {
      g_lagging = t_lagged;
      if (g_scene_lines++ < 60)
        RB_LOG("[online] scene: inputs %s from session frame %u", t_lagged ? "lagged" : "as usual again", i0);
    }
  }
  return r;
}

uint64_t __fastcall hook_ready(uintptr_t S) {
  const uint64_t r = g_orig_ready(S);
  if (!t_in_pad || !g_active.load(std::memory_order_relaxed)) return r;
  if (t_lagged) {
    // What this frame runs with, not its own inputs (past the round's end the local one doesn't even exist).
    std::lock_guard lock(g_m);
    const Rec* s = rec_if(t_index - kSceneLag);
    if (!s || !s->known || !s->local_ok) {
      ++g_st.scene_waits;
      return 0;
    }
    t_forced = (r & 0xff) == 0;
    return 1;
  }
  if (r & 0xff) return r;
  if (!g_predict.load(std::memory_order_relaxed) || g_broken.load()) return r;
  {
    // A delay change pending (or the other mode): the game neither stores nor sends the local input when it
    // consumes, so it has to wait as stock.
    uint8_t dc = 0, other = 0;
    if (!t_state || !rd(t_state + kOffStDelayChange, dc) || !rd(t_state + kOffStOther, other) || dc || other) {
      std::lock_guard lock(g_m);
      ++g_st.held_state;
      return r;
    }
  }
  const uint32_t remote = g_remote_id.load(), local = g_local_id.load();
  const uint32_t i = index_of(S);
  if (remote == kNone || local == kNone || i == kNone) return r;
  // Only the remote input missing: the local one is there (stored at i - delay).
  if (!reinterpret_cast<Present_t>(mem::rva(kRvaPresent))(S, local, i)) return r;
  std::lock_guard lock(g_m);
  const Rec* q = rec_if(i);
  const bool known = q && q->known;
  if (!known) {
    if (g_hold) {
      ++g_st.level_holds;
      g_last_hold = g_pad_calls;
      return r;
    }
    if (g_known_upto == kNone || i > g_known_upto + kMaxAhead) {
      ++g_st.waits;
      return r;
    }
    const uint32_t ahead = i - g_known_upto;
    if (ahead > g_st.max_ahead) g_st.max_ahead = ahead;
  } else {
    ++g_st.forced_known;  // arrived, but the game dropped it (past its window): ours
  }
  ++g_st.forced;
  t_forced = true;
  return 1;
}

uint32_t __fastcall hook_read(uintptr_t S, uint32_t id, uint32_t frame) {
  if (!t_in_pad || !g_active.load(std::memory_order_relaxed)) return g_orig_read(S, id, frame);
  const uint32_t i = t_index;
  if (frame == i) t_read_id = id;
  if (id == g_local_id.load()) {
    const uint32_t v = g_orig_read(S, id, frame);
    if (frame == i) {
      std::lock_guard lock(g_m);
      Rec& q = rec(i);
      q.local = v;
      q.local_ok = true;
    }
    return v;
  }
  if (id != g_remote_id.load()) return g_orig_read(S, id, frame);
  if (frame == i) {
    // In the game's ring (not forced): its value is the real input (a base for our decoder).
    const uint32_t game = t_forced ? 0 : g_orig_read(S, id, frame);
    std::lock_guard lock(g_m);
    if (!t_forced) {
      set_known(i, game);
      resolve();
    }
    Rec& q = rec(i);
    const uint32_t v = q.known ? q.actual : prediction();
    if (t_lagged) return v;  // not what the frame runs with (hook_deliver): nothing to correct later
    q.used = v;
    q.used_ok = true;
    q.predicted = !q.known;
    if (q.predicted && (g_newest_pred == kNone || i > g_newest_pred)) g_newest_pred = i;
    return v;
  }
  if (frame + 1 == i) {  // the previous input (operation codes are applied to it): what we used / know
    std::lock_guard lock(g_m);
    if (const Rec* p = rec_if(frame)) {
      if (p->known) return p->actual;
      if (p->used_ok) return p->used;
    }
  }
  return g_orig_read(S, id, frame);
}

// pad_sync hands an input to its player's device: in a lagged frame the one of kSceneLag frames before. Only the
// delivery that follows the read of the index's input (the other one clears the devices after the round's end).
void __fastcall hook_deliver(uint32_t id, uint32_t v) {
  if (t_in_pad && t_lagged && id == t_read_id) {
    std::lock_guard lock(g_m);
    if (const Rec* s = rec_if(t_index - kSceneLag)) v = id == g_local_id.load() ? s->local : s->actual;
  }
  t_read_id = kNone;
  g_orig_deliver(id, v);
}

uint64_t __fastcall hook_pick_stop(uintptr_t st) {
  if (g_active.load(std::memory_order_relaxed)) {
    const uintptr_t S = session();
    uintptr_t vt = 0, fn = 0;
    const bool ours = S && rd(S, vt) && rd(vt + kOffVtDelay, fn) && (fn == mem::rva(kRvaDelay[0]) || fn == mem::rva(kRvaDelay[1]));
    std::lock_guard lock(g_m);
    const uint32_t i = S ? index_of(S) : kNone;
    t_pick_stop = scene_lagged(i, false);
    if (g_scene_lines++ < 60)
      RB_LOG("[online] round's end picked at session frame %u: %s%s", i,
             t_pick_stop ? "moved later by the input lag" : "as the game does", ours ? "" : " (UNKNOWN SESSION CLASS)");
  }
  const uint64_t r = g_orig_stop(st);
  t_pick_stop = false;
  return r;
}
template <int C>
uint64_t __fastcall hook_delay(uintptr_t S) {
  const uint64_t d = g_orig_delay[C](S) & 0xff;
  return t_pick_stop ? d + kSceneLag : d;
}

uint8_t session_counter() {
  uint8_t c = 0;
  const uintptr_t S = session();
  if (S) rd(S + kOffCounter, c);
  return c;
}

void hash_sections(uint16_t (&out)[2][kSecs]) {
  for (int p = 0; p < 2; ++p) {
    const uintptr_t f = battle_input::fighter(p);
    if (!f) continue;
    __try {
      for (size_t s = 0; s < kSecs; ++s) {
        uint64_t h = 0x9e3779b97f4a7c15ull;
        for (size_t o = s * kSecBytes; o < (s + 1) * kSecBytes && o + 8 <= kFighterBytes; o += 8) {
          const uint64_t v = *reinterpret_cast<const uint64_t*>(f + o);
          if ((v & 7) == 0 && v >= 0x1000000000ull && v < 0x800000000000ull) continue;  // a pointer
          h = (h ^ v) * 0xbf58476d1ce4e5b9ull;
          h ^= h >> 29;
        }
        out[p][s] = static_cast<uint16_t>(h ^ h >> 16 ^ h >> 32 ^ h >> 48);
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }
}
// Under g_m: every pass of frames [from, to], oldest first.
void log_passes(uint32_t from, uint32_t to) {
  const uint64_t first = g_passes > kPasses ? g_passes - kPasses : 0;
  RB_LOG("[online]   passes of frames %u..%u (a frame listed again was re-run): x y z, then a hash per 0x100 bytes of the "
         "fighter", from, to);
  for (uint64_t n = first; n < g_passes; ++n) {
    const Pass& q = g_pass[n % kPasses];
    if (q.frame < from || q.frame > to) continue;
    for (int p = 0; p < 2; ++p) {
      float xyz[3];
      std::memcpy(xyz, &q.vals[p * 7], sizeof xyz);
      char sec[kSecs * 5 + 1] = "";
      for (size_t s = 0; s < kSecs; ++s) sprintf_s(sec + s * 5, 6, " %04x", q.sec[p][s]);
      RB_LOG("[online]   pass %llu frame %u P%d in %x/%x%s pos %.3f %.3f %.3f |%s", (unsigned long long)n, q.frame, p + 1,
             q.local, q.remote, q.predicted ? " (predicted)" : "", xyz[0], xyz[1], xyz[2], sec);
    }
  }
}

uint64_t fighters_hash(std::array<uint64_t, 14>& vals) {
  // Positions and the final input of both fighters (no pointers: the same on both PCs when in sync).
  static constexpr uint32_t kOff[] = {0x18, 0x20, 0x40, 0x48, 0xc0, 0xc8};
  // Summed over the fighters: the same whichever of them a PC calls P1.
  uint64_t sum = 0;
  size_t n = 0;
  for (int p = 0; p < 2; ++p) {
    uint64_t h = 1469598103934665603ull;
    const uintptr_t f = battle_input::fighter(p);
    if (!f) return 0;
    for (uint32_t o : kOff) {
      uint64_t v = 0;
      if (!rd(f + o, v)) return 0;
      vals[n++] = v;
      for (int b = 0; b < 8; ++b) h = (h ^ ((v >> (b * 8)) & 0xff)) * 1099511628211ull;
    }
    uint16_t in = 0;
    rd(f + 0x16ac, in);
    h = (h ^ in) * 1099511628211ull;
    vals[n++] = in;
    sum += h;
  }
  return sum;
}

// Fighter (make_shared object): +0x580 u16 health, +0x1738 gauge object (+0x20 int value), +0x68 u16 move, +0x108 u8
// and +0x134 int its state. Flow holder: +0x220 the round clock bytes, +0x3e0 its generator (624 words, index at
// +0xda0), +0x380 the state. docs/notes/05-state.md.
constexpr uintptr_t kRvaHolder = 0x5e5e0c0, kRvaTwister = 0x5e43158;
bool read_parts(Parts& out) {
  uint64_t v[2][3] = {};
  for (int p = 0; p < 2; ++p) {
    const uintptr_t f = battle_input::fighter(p);
    uint16_t hp = 0, move = 0;
    int32_t gauge = 0, st = 0;
    uint8_t s8 = 0;
    if (!f || !rd(f + 0x580, hp) || !rd(f + 0x1758, gauge) || !rd(f + 0x68, move) || !rd(f + 0x108, s8) ||
        !rd(f + 0x134, st))
      return false;
    v[p][0] = hp;
    v[p][1] = static_cast<uint32_t>(gauge);
    v[p][2] = move | static_cast<uint32_t>(s8) << 16 | static_cast<uint32_t>(st & 0xff) << 24;
  }
  for (int k = 0; k < 3; ++k) out[k] = v[0][k] | v[1][k] << 32;
  const uintptr_t h = mem::rva(kRvaHolder);
  uint32_t clock = 0, idx = 0, word = 0, phase = 0;
  uint8_t flow = 0;
  uintptr_t mt = 0;
  if (!rd(h + 0x220, clock) || !rd(h + 0x380, flow) || !rd(mem::rva(kRvaFighterPhase), phase)) return false;
  out[3] = clock;
  // A generator's index and the word there: enough to tell two streams or positions apart.
  if (!rd(mem::rva(kRvaTwister), mt) || !mt || !rd(mt, idx) || !rd(mt + 4 + 4 * (idx < 0x4e0 ? idx : 0), word)) return false;
  out[4] = static_cast<uint64_t>(idx) << 32 | word;
  if (!rd(h + 0xda0, idx) || !rd(h + 0x3e0 + 4 * (idx < 624 ? idx : 0), word)) return false;
  out[5] = static_cast<uint64_t>(idx) << 32 | word;
  out[6] = flow;
  out[7] = phase;
  return true;
}
uint64_t part_tags(const Parts& v) {
  uint64_t tags = 0;
  for (int k = 0; k < kParts; ++k) {
    const auto mix = [](uint64_t x) {
      x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
      x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
      return x ^ (x >> 31);
    };
    // The fighters' values summed: the same whichever of them a PC calls P1.
    const uint64_t x = k < 3 ? mix(v[k] & 0xffffffff) + mix(v[k] >> 32) : mix(v[k]);
    tags |= (x >> 56) << (8 * k);
  }
  return tags;
}
// The shared twister: the game seeds it from each PC's clock (+0x37e71c0), so it differs without a desync. The other
// parts matched in all 138 checks of run 26 and count.
constexpr int kPartRandom = 4;
// Under g_m.
void compare_parts(uint32_t i, uint64_t mine, uint64_t theirs) {
  char names[120] = "";
  bool fresh = false, bad = false, fresh_bad = false;
  for (int k = 0; k < kParts; ++k) {
    if (((mine ^ theirs) >> (8 * k) & 0xff) == 0) {
      ++g_part_ok[k];
      continue;
    }
    ++g_part_diff[k];
    if (k != kPartRandom) bad = true;
    if (g_part_seen[k]) continue;
    g_part_seen[k] = fresh = true;
    if (k != kPartRandom) fresh_bad = true;
    strcat_s(names, " [");
    strcat_s(names, kPartName[k]);
    strcat_s(names, "]");
  }
  if (bad) ++g_st.checks_bad;
  if (!fresh) return;
  if (fresh_bad)
    RB_LOG("[online] DESYNC at session frame %u, parts that differ from the peer's:%s; our frames up to it:", i, names);
  else
    RB_LOG("[parts] session frame %u differs from the peer's in:%s (expected, not a desync); our frames up to it:", i, names);
  for (uint32_t f = i >= 30 ? i - 30 : 0; f <= i; ++f)
    if (const Rec* r = rec_if(f); r && r->parts_ok) {
      const Parts& v = r->parts;
      RB_LOG("[parts]   %u: health %u/%u gauge %d/%d move %08x/%08x clock %08x random %llx flow random %llx flow %u phase %u", f,
             static_cast<uint32_t>(v[0]), static_cast<uint32_t>(v[0] >> 32), static_cast<int>(v[1]),
             static_cast<int>(v[1] >> 32), static_cast<uint32_t>(v[2]), static_cast<uint32_t>(v[2] >> 32),
             static_cast<uint32_t>(v[3]), (unsigned long long)v[4], (unsigned long long)v[5], static_cast<uint32_t>(v[6]),
             static_cast<uint32_t>(v[7]));
    }
}

void compare(uint32_t i, uint64_t mine, uint64_t theirs) {
  if (mine == theirs) {
    ++g_st.checks_ok;
    return;
  }
  ++g_st.checks_bad;
  if (g_bad_lines++ < 20)
    RB_LOG("[online] DESYNC at session frame %u: our fighters hash %016llx, the peer's %016llx", i,
           (unsigned long long)mine, (unsigned long long)theirs);
  if (!g_bad_dumped) {  // the frames since the last good check: the first line that differs between the logs is the frame
    g_bad_dumped = true;
    for (uint32_t f = i >= 35 ? i - 35 : 0; f <= i; ++f)
      if (const Rec* r = rec_if(f); r && r->frame_hash)
        RB_LOG("[online]   frame hash %u: %016llx phase %d inputs %x / %x", f, (unsigned long long)r->frame_hash, r->phase,
               r->local_ok ? r->local : 0, r->known ? r->actual : 0);
    log_passes(i >= 35 ? i - 35 : 0, i);
  }
  auto v = g_my_vals.find(i);
  if (g_bad_lines <= 20 && v != g_my_vals.end())
    for (int p = 0; p < 2; ++p) {
      const uint64_t* q = &v->second[p * 7];
      RB_LOG("[online]   frame %u ours P%d: +18 %016llx +20 %016llx +40 %016llx +48 %016llx +c0 %016llx +c8 %016llx input %llx",
             i, p + 1, (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
             (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5], (unsigned long long)q[6]);
    }
}

// Under g_m. Logging only.
void flow_desync(const char* what, uint32_t a, uint32_t b) {
  if (g_flow_bad) return;
  g_flow_bad = true;
  ++g_st.checks_bad;
  RB_LOG("[online] DESYNC: %s (frames %d, %d)", what, static_cast<int>(a), static_cast<int>(b));
}
void check_peer_round() {
  if (g_scene_from == kNone || g_peer_check == kNone) return;
  if (g_peer_check >= g_scene_from + kSceneSlack && g_peer_check <= g_scene_to)
    flow_desync("the peer is still in the round, ours is over (ours ended at, the peer's newest check)", g_scene_from,
                g_peer_check);
}

void report_locked() {
  const ULONGLONG now = GetTickCount64();
  if (!g_report) g_report = now;
  if (now - g_report < 10000) return;
  g_report = now;
  const Stats& s = g_st;
  RB_LOG("[online] last 10 s: %llu frames consumed, %llu predicted (%llu of them already arrived), max %u ahead, %llu "
         "waits (past %u ahead), %llu inputs confirmed, %llu mispredicted, %llu decoder/game disagreements, %llu "
         "re-run deliveries, %llu not predicted (delay change pending), %llu holds to stay level, %llu with lagged inputs (%llu waits) | desync checks %llu ok, %llu BAD (%llu zero "
         "hashes) | confirmed up to %u",
         (unsigned long long)s.consumed, (unsigned long long)s.forced, (unsigned long long)s.forced_known, s.max_ahead,
         (unsigned long long)s.waits, kMaxAhead, (unsigned long long)s.arrived, (unsigned long long)s.mispredicted,
         (unsigned long long)s.disagree, (unsigned long long)s.delivered, (unsigned long long)s.held_state,
         (unsigned long long)s.level_holds, (unsigned long long)s.lagged, (unsigned long long)s.scene_waits,
         (unsigned long long)s.checks_ok, (unsigned long long)s.checks_bad, (unsigned long long)s.hash_zero,
         g_known_upto);
  char buf[300] = "";
  size_t len = 0;
  for (int k = 0; k < kParts; ++k)
    len += sprintf_s(buf + len, sizeof buf - len, "%s %s %llu/%llu", k ? "," : "", kPartName[k],
                     (unsigned long long)g_part_ok[k], (unsigned long long)g_part_diff[k]);
  RB_LOG("[parts] equal/different so far:%s", buf);
  if (s.wants || s.from_peer)
    RB_LOG("[online] missing remote inputs: %llu requests to the peer, %llu inputs got from it",
           (unsigned long long)s.wants, (unsigned long long)s.from_peer);
  RB_LOG("[online] level: we run %.1f frames ahead of the peer's inputs, the peer %.1f ahead of ours%s; limit %u",
         g_ahead_avg, g_peer_ahead, g_peer_ahead_at && g_pad_calls - g_peer_ahead_at < kAheadFresh ? "" : " (not heard lately)",
         kMaxAhead);
  g_st = Stats{};
}

// ---- input delay, agreed between the two PCs over the side channel ----
// Latched per match when the game first asks: the game only ever raises its delay (the adaptive median must
// exceed the current one), so the value the session starts with is the one that holds.
std::mutex g_choice_m;
uint64_t g_choice_peer = 0;
uint32_t g_choice_number = 0;  // every match has its own choice
int g_choice_delay = -1;
int g_lat_lines = 0;
constexpr int kDelayUnknown = 3;       // no choice arrived: the same on both PCs too
constexpr unsigned kDelayWaitMs = 2000;

// The delay for a linked peer (-1: stock). `start`: the game's session start asks (each round): a delay chosen again for
// this round (net_link::round_start) replaces the match's.
int choose(bool start) {
  const uint64_t peer = net_link::linked_peer();
  std::lock_guard lock(g_choice_m);
  if (!peer || !g_hooked || g_broken.load()) {
    g_choice_peer = 0;
    g_choice_delay = -1;
    return -1;
  }
  const uint32_t number = net_link::choice_number();
  if (peer == g_choice_peer && number == g_choice_number && g_choice_delay >= 0) {
    double trip = 0;
    const int r = start ? net_link::round_start(trip) : -1;
    if (r >= 0 && r != g_choice_delay) {
      const double level = trip / 2 / kFrameMs + 1 - r;
      RB_LOG("[online] peer %06x: input delay %d -> %d frames from this round on (both PCs; round trip %.1f ms, about %.1f "
             "frames predicted, at most %u)", steam_probe::hash(peer), g_choice_delay, r, trip, level > 0 ? level : 0, kMaxAhead);
      g_choice_delay = r;
      g_level = level > 0 ? level : 0;
      net_link::send_used(r);
    }
    return g_choice_delay;
  }
  double trip = 0;
  const int agreed = net_link::agreed_delay(trip, kDelayWaitMs);
  const int delay = agreed >= 0 ? agreed : kDelayUnknown;
  const double level = agreed >= 0 ? trip / 2 / kFrameMs + 1 - delay : 1;
  g_choice_peer = peer;
  g_choice_number = number;
  g_choice_delay = delay;
  g_level = level > 0 ? level : 0;
  net_link::send_used(delay);
  if (start) {
    double t = 0;
    net_link::round_start(t);  // the match's first session start: counted
  }
  RB_LOG("[online] peer %06x: input delay %d frames, %s; round trip %.1f ms, about %.1f frames predicted, at most %u",
         steam_probe::hash(peer), delay, agreed >= 0 ? "agreed by both PCs" : "NOT AGREED in time (the fixed fallback)", trip,
         level > 0 ? level : 0, kMaxAhead);
  return delay;
}

uint64_t __fastcall hook_lat(uint64_t x) {
  const bool start = reinterpret_cast<uintptr_t>(_ReturnAddress()) == mem::rva(kRvaStartLatRet);
  const uint64_t stock = g_orig_lat(x);
  const int d = choose(start);
  static int start_lines = 0;
  if (start && start_lines < 200) {
    ++start_lines;
    RB_LOG("[online] session start asks for its delay: latency value %llu -> stock %llu, ours %s%d", (unsigned long long)x,
           (unsigned long long)stock, d < 0 ? "stock " : "", d < 0 ? static_cast<int>(stock) : d);
  }
  if (g_lat_lines < 10) {
    ++g_lat_lines;
    RB_LOG("[online] game delay decision: latency value %llu -> stock %llu, ours %s%d", (unsigned long long)x,
           (unsigned long long)stock, d < 0 ? "stock " : "", d < 0 ? static_cast<int>(stock) : d);
  }
  return d < 0 ? stock : static_cast<uint64_t>(d);
}

template <class T>
bool hook(uintptr_t rva, const uint8_t* pro, size_t n, const char* what, void* detour, T* orig) {
  if (!build::prologue_matches(rva, pro, n, what)) return false;
  void* t = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(t, detour, reinterpret_cast<void**>(orig)) == MH_OK && hooking::enable(t) == MH_OK;
}
}  // namespace

void install() {
  g_enabled = config::get_int(L"debug", L"net_rollback", 1) != 0;
  if (!g_enabled) {
    RB_LOG("[online] rollback off (ini net_rollback=0)");
    return;
  }
  if (!build::supported()) return;
  const bool ok = hook(kRvaPadSync, kPadSyncPro, sizeof kPadSyncPro, "pad_sync (guest)", reinterpret_cast<void*>(&hook_pad<0>), &g_orig_pad[0]) &&
                  hook(kRvaPadSyncHost, kPadSyncHostPro, sizeof kPadSyncHostPro, "pad_sync (host)", reinterpret_cast<void*>(&hook_pad<1>), &g_orig_pad[1]) &&
                  hook(kRvaReady, kReadyPro, sizeof kReadyPro, "pad_sync ready check", reinterpret_cast<void*>(hook_ready), &g_orig_ready) &&
                  hook(kRvaRingRead, kRingReadPro, sizeof kRingReadPro, "pad_sync ring read", reinterpret_cast<void*>(hook_read), &g_orig_read) &&
                  hook(kRvaDeliver, kDeliverPro, sizeof kDeliverPro, "online device delivery", reinterpret_cast<void*>(hook_deliver), &g_orig_deliver) &&
                  hook(kRvaDelay[0], kDelayPro[0], 16, "session delay", reinterpret_cast<void*>(&hook_delay<0>), &g_orig_delay[0]) &&
                  hook(kRvaDelay[1], kDelayPro[1], 16, "session delay (2)", reinterpret_cast<void*>(&hook_delay<1>), &g_orig_delay[1]) &&
                  hook(kRvaPickStop, kPickStopPro, sizeof kPickStopPro, "round's end pick", reinterpret_cast<void*>(hook_pick_stop), &g_orig_stop);
  g_hooked = ok;
  const bool lat = ok && hook(kRvaLatFrames, kLatFramesPro, sizeof kLatFramesPro, "latency to delay frames",
                              reinterpret_cast<void*>(hook_lat), &g_orig_lat);
  RB_LOG("[online] input delay: %s", !ok ? "stock (rollback off)"
                                         : lat ? "agreed with the peer from the round trip" : "hook FAILED, stock");
  RB_LOG("[online] rollback hooks %s (only with a linked peer in a room or ranked match; ini net_rollback=0: off)",
         ok ? "ok" : "FAILED: rollback off");
}

bool wanted() {
  if (!g_hooked || g_broken.load() || !net_link::linked_peer() || !net_probe::online()) return false;
  const uintptr_t S = session();
  int32_t n = 0;
  if (!S || !rd(S + kOffCount, n) || n != 2) return false;
  const uint32_t remote = g_remote_id.load();
  if (remote == kNone) return false;
  uint32_t local = kNone;
  bool has_remote = false;
  for (int k = 0; k < 2; ++k) {
    uint32_t id = 0;
    if (!rd(S + kOffEntries + k * 0xc, id)) return false;
    if (id == remote)
      has_remote = true;
    else
      local = id;
  }
  if (!has_remote || local == kNone) return false;
  g_local_id = local;
  return true;
}

void begin() {
  std::lock_guard lock(g_m);
  clear_records();
  g_last_index = kNone;
  ++g_epoch;
  g_st = Stats{};
  for (int k = 0; k < kParts; ++k) g_part_ok[k] = g_part_diff[k] = 0;
  g_report = GetTickCount64();
  g_predict = false;
  g_active = true;
  RB_LOG("[online] rollback mode ON (session ids: local %u, remote %u; prediction up to %u frames ahead)",
         g_local_id.load(), g_remote_id.load(), kMaxAhead);
}

void end() {
  g_active = false;
  g_predict = false;
  RB_LOG("[online] rollback mode OFF");
  diag::log_memory("match ended");
}

void set_predict(bool on) { g_predict = on; }

bool active() { return g_active.load(std::memory_order_relaxed); }

uint32_t epoch() { return g_epoch.load(); }

// Both PCs at the same index run `level` frames past the newest remote input: the one-way trip in 59.94 Hz frames, plus
// one (an input goes out after the frame that sampled it), less the delay. The delay is what leaves about 3 frames of
// it to prediction. Each rollback_mode step counts the trip half a frame (16.68 ms of round trip) longer: mode 1 steps
// the delay up ~17 ms of ping earlier, mode 2 a frame earlier (2 frames left to prediction, fewer corrected at once).
// The game's own formula (+0x37c3760: ceil(round trip * 2997 / 100000)) leaves out the extra frame; run 31's depths
// (2.3-2.9 frames re-run at ~130 ms with delay 2) fit the trip plus one, not the game's count.
// No floor of 1 (user, 2026-12-23): below ~83 ms (mode 1: ~67, mode 2: ~50) the delay is 0 and everything is
// predicted. The stock game never uses 0 (its formula rounds up).
int delay_for(double trip_ms, int mode) {
  return std::clamp(static_cast<int>(std::lround((trip_ms + mode * kFrameMs) / 2 / kFrameMs + 1 - 3)), 0, 24);
}

uint8_t status() {
  return static_cast<uint8_t>((g_hooked ? 1 : 0) | (net_probe::online() ? 2 : 0) | (g_active.load() ? 4 : 0) |
                              (g_predict.load() ? 8 : 0));
}

void on_msg(uint32_t id, uint32_t frame, const uint8_t flag[3], const uint32_t in[3], const uint8_t ops[3][4]) {
  g_remote_id = id;
  if (!g_active.load(std::memory_order_relaxed)) return;
  const uintptr_t S = session();
  std::lock_guard lock(g_m);
  if (S) note_index(index_of(S));  // a new round's first messages can come before its first pad_sync
  for (uint32_t k = 0; k < 3 && k <= frame; ++k) {
    const uint32_t f = frame - k;
    Ent& e = g_ent[f % kN];
    if (e.frame == f) continue;
    e.frame = f;
    e.kind = flag[k];
    e.raw = in[k];
    memcpy(e.ops, ops[k], 4);
  }
  resolve();
}

uint32_t take_consumed() { return g_consumed.exchange(kNone); }

uint32_t take_mispredicted() {
  std::lock_guard lock(g_m);
  const uint32_t f = g_mis_min;
  g_mis_min = kNone;
  // Every 30th frame's hash goes out once final: its inputs and all before are real, and no rollback goes back to
  // it (one found now starts at f).
  while (g_known_upto != kNone && g_next_check <= g_known_upto && (f == kNone || g_next_check < f)) {
    const uint32_t i = g_next_check;
    Rec* q = g_rec[i % kN].frame == i ? &g_rec[i % kN] : nullptr;
    if (!q || !q->hashed) {
      if (g_last_index == kNone || i + 1 >= g_last_index) break;  // not run yet
      g_next_check += 30;  // ran outside a round (not hashed)
      continue;
    }
    net_link::send_check(i, q->hash, session_counter());
    if (g_check_lines++ < 5)
      RB_LOG("[online] desync check: sent session frame %u hash %016llx", i, (unsigned long long)q->hash);
    g_my_hash[i] = q->hash;
    while (g_my_hash.size() > 64) g_my_hash.erase(g_my_hash.begin());
    auto it = g_peer_hash.find(i);
    if (it != g_peer_hash.end()) compare(i, q->hash, it->second);
    if (q->parts_ok) {
      const uint64_t tags = part_tags(q->parts);
      net_link::send_parts(i, tags, session_counter());
      g_my_tags[i] = tags;
      while (g_my_tags.size() > 64) g_my_tags.erase(g_my_tags.begin());
      auto t = g_peer_tags.find(i);
      if (t != g_peer_tags.end()) compare_parts(i, tags, t->second);
    }
    g_next_check += 30;
    if (g_peer_check != kNone && g_peer_check >= i)
      g_unanswered = kNone;
    else if (g_unanswered == kNone || (g_peer_check != kNone && g_unanswered <= g_peer_check))
      g_unanswered = i;
    else if (i >= g_unanswered + kSilent)
      flow_desync("no checks from the peer while our round goes on (its newest check, ours)", g_peer_check, i);
  }
  report_locked();
  return f;
}

uint32_t confirmed_upto() {
  std::lock_guard lock(g_m);
  return g_known_upto;
}

uint32_t final_upto() {
  std::lock_guard lock(g_m);
  if (g_known_upto == kNone) return kNone;
  if (g_mis_min == kNone || g_mis_min > g_known_upto) return g_known_upto;
  return g_mis_min ? g_mis_min - 1 : kNone;
}

uint32_t newest_predicted() {
  std::lock_guard lock(g_m);
  return g_newest_pred;
}

void deliver(uint32_t i) {
  const uint32_t remote = g_remote_id.load(), local = g_local_id.load();
  if (i == kNone || remote == kNone || local == kNone) return;
  // i - 1 first: the device's previous / pressed / released are then as when i was delivered live.
  uint32_t lv[2] = {}, rv[2] = {};
  bool prev = false;
  {
    std::lock_guard lock(g_m);
    if (!rec_if(i)) return;
    if (i > 0) {
      if (const Rec* p = rec_if(i - 1)) {
        prev = true;
        lv[0] = local_for(*p);
        rv[0] = remote_for(*p);
      }
    }
    Rec& q = rec(i);
    lv[1] = local_for(q);
    if (q.lagged) {
      rv[1] = remote_for(q);
    } else {
      rv[1] = q.known ? q.actual : prediction();
      q.used = rv[1];
      q.used_ok = true;
      q.predicted = !q.known;
      if (q.predicted && (g_newest_pred == kNone || i > g_newest_pred)) g_newest_pred = i;
    }
    ++g_st.delivered;
  }
  const auto fn = g_orig_deliver;
  for (int k = prev ? 0 : 1; k < 2; ++k) {
    fn(local, lv[k]);
    fn(remote, rv[k]);
  }
}

void set_redeliver(uint32_t i, bool held) {
  std::lock_guard lock(g_m);
  g_redeliver = i;
  g_redeliver_held = held;
  if (i != kNone) g_live_hold_seen = false;
}

bool take_live_hold() {
  std::lock_guard lock(g_m);
  // No session update in that frame: nobody touched the bit, it still is the live frame's.
  if (!g_live_hold_seen && g_miss_lines++ < 10)
    RB_LOG("[online] ROLLBACK WITHOUT A SESSION UPDATE: the target frame ran on the live frame's inputs (the hooked "
           "session update didn't run); expect a desync");
  const bool r = g_live_hold_seen ? g_live_hold : frame_step::hold_requested();
  g_live_hold_seen = false;
  return r;
}

void after_session_update() {
  if (!g_active.load(std::memory_order_relaxed)) return;
  uint32_t i;
  {
    std::lock_guard lock(g_m);
    i = g_redeliver;
    g_redeliver = kNone;
    if (i != kNone) {
      g_live_hold = frame_step::hold_requested();
      g_live_hold_seen = true;
      frame_step::request_hold(g_redeliver_held);
    }
  }
  if (i != kNone) deliver(i);
}

void note_scene(uint32_t i, bool scene) {
  if (i == kNone) return;
  std::lock_guard lock(g_m);
  rec(i).scene = scene;
  if (!scene) {
    g_scene_from = kNone;
    return;
  }
  if (g_scene_from == kNone || i < g_scene_from) g_scene_from = i;
  g_scene_to = i;
  check_peer_round();
}

void frame_simulated(uint32_t i) {
  if (i == kNone) return;
  std::array<uint64_t, 14> vals{};
  const uint64_t h = fighters_hash(vals);
  int phase = -1;
  rd(mem::rva(kRvaFighterPhase), phase);
  Parts parts{};
  const bool parts_ok = read_parts(parts);
  uint16_t sec[2][kSecs] = {};
  hash_sections(sec);
  std::lock_guard lock(g_m);
  Rec& q = rec(i);
  {
    Pass& ps = g_pass[g_passes++ % kPasses];
    ps.frame = i;
    ps.local = local_for(q);
    ps.remote = remote_for(q);
    ps.predicted = !q.lagged && !q.known;
    ps.vals = vals;
    std::memcpy(ps.sec, sec, sizeof sec);
  }
  q.parts = parts;
  q.parts_ok = parts_ok;
  q.frame_hash = h;
  q.phase = phase;
  if (phase != g_last_phase) {
    if (g_phase_lines++ < 60) RB_LOG("[online] fighters' phase %d -> %d at session frame %u", g_last_phase, phase, i);
    g_last_phase = phase;
  }
  if (i % 30) return;
  q.hash = h;  // a re-run replaces it; sent by take_mispredicted once final
  q.hashed = h != 0;
  if (!h) ++g_st.hash_zero;
  g_my_vals[i] = vals;
  while (g_my_vals.size() > 64) g_my_vals.erase(g_my_vals.begin());
}

void on_peer_check(uint32_t i, uint64_t hash, uint8_t counter) {
  const uint8_t ours = session_counter();
  std::lock_guard lock(g_m);
  static int lines = 0;
  if (lines++ < 5)
    RB_LOG("[online] desync check: peer's session frame %u hash %016llx (ours %s; session counter %u, ours %u)", i,
           (unsigned long long)hash, g_my_hash.count(i) ? "there" : "not yet", counter, ours);
  if (counter != ours) return;  // another round's
  if (g_peer_check == kNone || i > g_peer_check) g_peer_check = i;
  check_peer_round();
  g_peer_hash[i] = hash;
  while (g_peer_hash.size() > 64) g_peer_hash.erase(g_peer_hash.begin());
  auto it = g_my_hash.find(i);
  if (it != g_my_hash.end()) compare(i, it->second, hash);
}

void on_peer_ahead(uint32_t, double ahead, uint8_t counter) {
  if (counter != session_counter() || !(ahead > -60 && ahead < 60)) return;
  std::lock_guard lock(g_m);
  g_peer_ahead = ahead;
  g_peer_ahead_at = g_pad_calls;
}

void on_peer_want(uint32_t i, uint8_t counter) {
  if (counter != session_counter() || !g_active.load()) return;
  std::lock_guard lock(g_m);
  for (uint32_t k = 0; k < kWantFrames; ++k) {
    const Rec* r = rec_if(i + k);
    if (!r || !r->local_ok) break;
    net_link::send_input(i + k, r->local, counter);
  }
}

void on_peer_input(uint32_t i, uint32_t v, uint8_t counter) {
  if (counter != session_counter() || !g_active.load()) return;
  std::lock_guard lock(g_m);
  if (g_known_upto == kNone || i <= g_known_upto || i > g_known_upto + kN / 2) return;
  if (const Rec* r = rec_if(i); r && r->known) return;
  set_known(i, v);
  ++g_st.from_peer;
  if (g_from_peer_lines++ < 10)
    RB_LOG("[online] remote input of session frame %u got from the peer (not in the game's packets; confirmed up to %u)", i,
           g_known_upto);
  resolve();
}

void on_peer_parts(uint32_t i, uint64_t tags, uint8_t counter) {
  if (counter != session_counter()) return;
  std::lock_guard lock(g_m);
  g_peer_tags[i] = tags;
  while (g_peer_tags.size() > 64) g_peer_tags.erase(g_peer_tags.begin());
  auto it = g_my_tags.find(i);
  if (it != g_my_tags.end()) compare_parts(i, it->second, tags);
}
}  // namespace rb::net_online
