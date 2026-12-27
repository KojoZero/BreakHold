#include "core/sound_once.h"

#include <windows.h>

#include <intrin.h>

#include <MinHook.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"

namespace rb::sound_once {
namespace {
// Sound device (KTSL2), two classes: the direct one and one that queues commands, which its worker FUN_141ba8be0
// passes on to the direct one. Vtable +0x3c8 play(dev, params, handle*) -> 0 = ok, params +4 = sound id;
// +0x4e0 stop(dev, handle, mode, fade) -> 0 = ok.
constexpr uintptr_t kRvaPlay[2] = {0x1a33d70, 0x1bad430}, kRvaStop[2] = {0x1a3b010, 0x1bb0610};
constexpr uintptr_t kRvaWorker = 0x1ba8be0, kWorkerSize = 0x1b71;
// The manager's play: makes a 3D emitter, plays, and adds the handle to its map (mgr+0x38).
constexpr uintptr_t kRvaMgrPlay = 0x37e4f00;
// Starts / continues a sound script; obj+0x38 = hash of its name.
constexpr uintptr_t kRvaScriptStart = 0x37e8ee0, kRvaScriptGoOn = 0x37e8d40;
constexpr uint8_t kPlayPro[2][16] = {
    {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xA0},
    {0x48, 0x8B, 0xC4, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48}};
constexpr uint8_t kStopPro[2][16] = {
    {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x70},
    {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x40, 0xC8, 0xFE, 0xFF, 0xFF, 0xFF}};
constexpr uint8_t kMgrPlayPro[16] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x48,
                                     0x89, 0x70, 0x20, 0x89, 0x50, 0x10, 0x55, 0x57};
constexpr uint8_t kStartPro[16] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83,
                                   0xEC, 0x30, 0x48, 0x8B, 0xD9, 0x49, 0x8B, 0xF0};
constexpr uint8_t kGoOnPro[16] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
                                  0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0xFA};

using Play_t = int(__fastcall*)(uintptr_t, const uint32_t*, uint32_t*);
using Stop_t = int(__fastcall*)(uintptr_t, uint32_t, int, float);
using MgrPlay_t = uint32_t(__fastcall*)(uintptr_t, uint32_t, uint32_t, float, float, float, float, uint32_t, uint32_t*,
                                        uint32_t, uint64_t);
using Start_t = uint64_t(__fastcall*)(uintptr_t, uint64_t, uint64_t);
using GoOn_t = uint64_t(__fastcall*)(uintptr_t, uint64_t);
Play_t g_play[2] = {};
Stop_t g_stop[2] = {};
MgrPlay_t g_mgr_play = nullptr;
Start_t g_start = nullptr;
GoOn_t g_go_on = nullptr;

// How far a claim may be from the frame the sound was started in: corrected inputs move it by up to the depth.
constexpr uint64_t kWindow = 8;
constexpr uint64_t kKeep = ring::kSlots + kWindow;  // no load goes back further
constexpr ULONGLONG kKeepMs = 1000;                 // without saves (match over)
struct Sound {
  uint64_t frame;
  ULONGLONG ms;
  uint32_t id, script, handle;
  bool unclaimed = false;
  bool stop = false;  // a stop that came while unclaimed, held back
  int stop_class = 0, stop_mode = 0;
  uintptr_t stop_dev = 0;
  float stop_fade = 0;
};
std::mutex g_m;
std::deque<Sound> g_sounds;
bool g_on = false;
thread_local uint32_t t_script = 0;
uint64_t g_started = 0, g_claimed_id = 0, g_claimed_script = 0, g_never = 0, g_stops_held = 0, g_stops_late = 0;
int g_lines = 0;

uint64_t frame_gap(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

// Under g_m. Stops to pass on are returned: the game's stop runs without our lock.
void expire(std::vector<Sound>& stops) {
  const uint64_t cur = ring::latest();
  const ULONGLONG now = GetTickCount64();
  for (auto it = g_sounds.begin(); it != g_sounds.end();) {
    const bool idle = now - it->ms > kKeepMs;
    if (it->unclaimed && (idle || cur > it->frame + kWindow)) {
      ++g_never;
      if (it->stop) stops.push_back(*it);
      it = g_sounds.erase(it);
    } else if (!it->unclaimed && (idle || cur > it->frame + kKeep)) {
      it = g_sounds.erase(it);
    } else {
      ++it;
    }
  }
}
void pass_on(const std::vector<Sound>& stops) {
  for (const Sound& s : stops) {
    ++g_stops_late;
    g_stop[s.stop_class](s.stop_dev, s.handle, s.stop_mode, s.stop_fade);
  }
}

// The playing sound this frame's start of `id` stands for: the same id, else another variation from the same script.
Sound* find(uint32_t id, uint32_t script) {
  const uint64_t cur = ring::latest();
  Sound* best = nullptr;
  bool best_id = false;
  for (Sound& s : g_sounds) {
    if (!s.unclaimed || frame_gap(s.frame, cur) > kWindow) continue;
    const bool same = s.id == id;
    if (!same && (!script || s.script != script)) continue;
    if (!best || (same && !best_id) || (same == best_id && frame_gap(s.frame, cur) < frame_gap(best->frame, cur))) {
      best = &s;
      best_id = same;
    }
  }
  return best;
}
uint32_t claim(Sound& s, uint32_t id) {
  ++(s.id == id ? g_claimed_id : g_claimed_script);
  if (g_lines++ < 30)
    RB_LOG("[sound] frame %llu starts %08x: already playing since frame %llu (%s)", (unsigned long long)ring::latest(), id,
           (unsigned long long)s.frame, s.id == id ? "same sound" : "another variation of its script");
  s.unclaimed = s.stop = false;
  s.frame = ring::latest();
  s.ms = GetTickCount64();
  return s.handle;
}

// Is `handle` in the manager's map (std::map at mgr+0x38, key at node +0x20)?
bool in_map(uintptr_t mgr, uint32_t handle) {
  __try {
    const uintptr_t head = *reinterpret_cast<uintptr_t*>(mgr + 0x38);
    uintptr_t n = *reinterpret_cast<uintptr_t*>(head + 8);
    for (int guard = 0; guard < 64 && !*reinterpret_cast<uint8_t*>(n + 0x19); ++guard) {
      const uint32_t k = *reinterpret_cast<uint32_t*>(n + 0x20);
      if (k == handle) return true;
      n = *reinterpret_cast<uintptr_t*>(n + (handle < k ? 0 : 0x10));
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return false;
}

bool from_worker(void* ret) {
  const uintptr_t r = reinterpret_cast<uintptr_t>(ret) - mem::image_base();
  return r >= kRvaWorker && r < kRvaWorker + kWorkerSize;
}

template <int C>
int __fastcall hook_play(uintptr_t dev, const uint32_t* params, uint32_t* handle) {
  if (from_worker(_ReturnAddress()) || !params) return g_play[C](dev, params, handle);  // noted when it was queued
  const uint32_t id = params[1];
  std::vector<Sound> stops;
  bool playing = false;
  {
    std::lock_guard lock(g_m);
    expire(stops);
    if (Sound* s = find(id, t_script); s && (s->handle || !handle)) {
      const uint32_t h = claim(*s, id);
      if (handle) *handle = h;
      playing = true;
    }
  }
  pass_on(stops);
  if (playing) return 0;
  const int r = g_play[C](dev, params, handle);
  if (r == 0) {
    std::lock_guard lock(g_m);
    ++g_started;
    g_sounds.push_back({ring::latest(), GetTickCount64(), id, t_script, handle ? *handle : 0});
  }
  return r;
}

template <int C>
int __fastcall hook_stop(uintptr_t dev, uint32_t handle, int mode, float fade) {
  if (handle && !from_worker(_ReturnAddress())) {
    // Aimed at sounds from before the frame that asks: an unclaimed one doesn't exist for it yet. Done later if
    // nobody claims the sound.
    std::lock_guard lock(g_m);
    for (Sound& s : g_sounds)
      if (s.unclaimed && s.handle == handle && ring::latest() <= s.frame + kWindow) {
        ++g_stops_held;
        s.stop = true;
        s.stop_class = C;
        s.stop_dev = dev;
        s.stop_mode = mode;
        s.stop_fade = fade;
        return 0;
      }
  }
  return g_stop[C](dev, handle, mode, fade);
}

// Script sounds: answered here when the manager still has the handle, before it makes another emitter (nothing would
// free it). Otherwise its play runs, hook_play answers, and the manager adds the handle again.
uint32_t __fastcall hook_mgr_play(uintptr_t mgr, uint32_t group, uint32_t id, float gain, float a5, float a6, float a7,
                                  uint32_t a8, uint32_t* pos, uint32_t a10, uint64_t a11) {
  if (mgr && group && id) {
    std::lock_guard lock(g_m);
    if (Sound* s = find(id, t_script); s && s->handle && in_map(mgr, s->handle)) return claim(*s, id);
  }
  return g_mgr_play(mgr, group, id, gain, a5, a6, a7, a8, pos, a10, a11);
}

struct InScript {
  uint32_t before = t_script;
  explicit InScript(uintptr_t obj) { t_script = obj ? *reinterpret_cast<uint32_t*>(obj + 0x38) : 0; }
  ~InScript() { t_script = before; }
};
uint64_t __fastcall hook_start(uintptr_t obj, uint64_t a2, uint64_t a3) {
  InScript in(obj);
  return g_start(obj, a2, a3);
}
uint64_t __fastcall hook_go_on(uintptr_t obj, uint64_t a2) {
  InScript in(obj);
  return g_go_on(obj, a2);
}

template <class F>
bool create(uintptr_t rva, F* fn, F** orig) {
  return MH_CreateHook(reinterpret_cast<void*>(mem::rva(rva)), reinterpret_cast<void*>(fn),
                       reinterpret_cast<void**>(orig)) == MH_OK;
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"sound_once", 1) || !build::supported()) return;
  bool ok = build::prologue_matches(kRvaMgrPlay, kMgrPlayPro, 16, "sound manager play") &&
            build::prologue_matches(kRvaScriptStart, kStartPro, 16, "sound script start") &&
            build::prologue_matches(kRvaScriptGoOn, kGoOnPro, 16, "sound script continue");
  for (int c = 0; c < 2; ++c)
    ok = ok && build::prologue_matches(kRvaPlay[c], kPlayPro[c], 16, "sound device play") &&
         build::prologue_matches(kRvaStop[c], kStopPro[c], 16, "sound device stop");
  // All or none: enabled only once every one exists.
  ok = ok && create(kRvaPlay[0], &hook_play<0>, &g_play[0]) && create(kRvaPlay[1], &hook_play<1>, &g_play[1]) &&
       create(kRvaStop[0], &hook_stop<0>, &g_stop[0]) && create(kRvaStop[1], &hook_stop<1>, &g_stop[1]) &&
       create(kRvaMgrPlay, &hook_mgr_play, &g_mgr_play) && create(kRvaScriptStart, &hook_start, &g_start) &&
       create(kRvaScriptGoOn, &hook_go_on, &g_go_on);
  if (ok)
    for (uintptr_t rva : {kRvaPlay[0], kRvaPlay[1], kRvaStop[0], kRvaStop[1], kRvaMgrPlay, kRvaScriptStart, kRvaScriptGoOn})
      ok = hooking::enable(reinterpret_cast<void*>(mem::rva(rva))) == MH_OK && ok;
  g_on = ok;
  RB_LOG("[sound] rolled-back sounds started once: %s", ok ? "ok" : "FAILED (re-run frames repeat their sounds)");
}

void on_load() {
  if (!g_on) return;
  const uint64_t f = ring::loading();
  std::lock_guard lock(g_m);
  for (Sound& s : g_sounds)
    if (s.frame >= f) s.unclaimed = true;
}

void on_save() {
  if (!g_on) return;
  std::vector<Sound> stops;
  {
    std::lock_guard lock(g_m);
    expire(stops);
  }
  pass_on(stops);
}

void log_stats() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  RB_LOG("[sound] %llu sounds started; repeats after a load given the playing one: %llu same sound, %llu another variation; "
         "%llu nobody claimed; stops held back %llu, done later %llu",
         (unsigned long long)g_started, (unsigned long long)g_claimed_id, (unsigned long long)g_claimed_script,
         (unsigned long long)g_never, (unsigned long long)g_stops_held, (unsigned long long)g_stops_late);
}
}  // namespace rb::sound_once
