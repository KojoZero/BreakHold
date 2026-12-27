#include "hooks/battle_input.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <mutex>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_probe.h"

namespace rb::battle_input {
namespace {
constexpr uintptr_t kRvaReadInput = 0x3a388c0;  // void(uint8 player): per-step input read
constexpr uintptr_t kRvaGetFighter = 0x3a57720;  // fighter* (uint8 player)
constexpr uint8_t kReadInputPrologue[32] = {
    0x40, 0x53, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x38, 0x0F, 0xB6, 0xD9, 0x48, 0x8D, 0x0D, 0x88, 0xA9,
    0xD0, 0x04, 0xE8, 0x41, 0xCC, 0x0D, 0x00, 0x0F, 0xB6, 0xCB, 0xE8, 0x41, 0xEE, 0x01, 0x00, 0x4C};
constexpr uint8_t kGetFighterPrologue[32] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x44, 0x24, 0x28, 0xFE, 0xFF, 0xFF, 0xFF, 0x48,
    0x89, 0x5C, 0x24, 0x60, 0x0F, 0xB6, 0xD9, 0x48, 0x8D, 0x0D, 0x1C, 0xBB, 0xCE, 0x04, 0xE8, 0xD5};

// Fighter fields used by the input read.
constexpr uintptr_t kOffControl = 0x10;        // int: 1 = input is read from a device
constexpr uintptr_t kOffInputDisabled = 0xdec;  // u8: nonzero = input forced to 0 (intro, KO, ...?)
constexpr uintptr_t kOffFinal = 0x16ac;         // u16: this step's final input
constexpr uintptr_t kOffOverride = 0x16ae;      // u16: one-step override, 0xffff = none
constexpr uintptr_t kOffDelay = 0x16aa;         // u16: input delay in steps (online)
constexpr int kPlayers = 2;

// Checksum layout: each fighter is hashed in 4 KB chunks, once per step.
constexpr size_t kFighterSizeGuess = 0x1c90;  // fighter object size (make_shared, 05-state.md)
constexpr size_t kChunk = 0x1000;
constexpr size_t kMaxSteps = 60 * 60 * 5;        // 5 minutes of steps

using ReadInput_t = void(__fastcall*)(uint8_t player);
using GetFighter_t = uintptr_t(__fastcall*)(uint8_t player);
ReadInput_t g_orig = nullptr;
GetFighter_t g_get_fighter = nullptr;

enum class Mode { Idle, ArmedRecord, Recording, ArmedPlay, Playing };
const char* name(Mode m) {
  switch (m) {
    case Mode::Idle: return "idle";
    case Mode::ArmedRecord: return "armed (record)";
    case Mode::Recording: return "recording";
    case Mode::ArmedPlay: return "armed (play)";
    case Mode::Playing: return "playing";
  }
  return "?";
}

std::atomic<uintptr_t> g_fighter_seen[kPlayers] = {};
enum class SyncPhase { None, Capture, Replay, Net };
SyncPhase g_sync = SyncPhase::None;  // under g_mutex
uint16_t g_sync_in[kPlayers] = {};
bool g_sync_valid[kPlayers] = {};
constexpr uintptr_t kOffRing = 0x1688;  // u16[16] input-delay history, index u16 at +0x16a8
uint16_t g_sync_ring[kPlayers][17] = {};
bool g_sync_ring_valid[kPlayers] = {};
int g_ring_replay = -1;
int g_net_remote = 1;
uint16_t g_net_value = 0;
int g_net_local = -1;  // >= 0: force the local fighter's input too (re-run frames)
NetInputs g_net_in;
uint64_t g_ring_checked = 0, g_ring_diff = 0, g_ring_logged = 0;

void read_ring(uintptr_t f, uint16_t (&r)[17]) { std::memcpy(r, reinterpret_cast<const void*>(f + kOffRing), sizeof r); }
void fmt_ring(char* out, size_t cap, const uint16_t (&r)[17]) {
  int n = sprintf_s(out, cap, "idx %u:", r[16]);
  for (int i = 0; i < 16 && n > 0 && static_cast<size_t>(n) < cap; ++i) n += sprintf_s(out + n, cap - n, " %x", r[i]);
}
std::mutex g_mutex;  // hook runs on KIDS workers, hotkeys on our thread
Mode g_mode = Mode::Idle;

std::vector<uint16_t> g_tape[kPlayers];
size_t g_cursor[kPlayers] = {};

size_t g_fsize[kPlayers] = {};              // bytes hashed per fighter (clamped to readable memory)
size_t g_chunks = 0;                        // total chunks per step (both fighters)
std::vector<uint64_t> g_rec_hashes;         // recorded: steps * g_chunks
uint64_t g_step = 0;                        // steps since the trigger
std::vector<uint64_t> g_first_diff;         // per chunk: first step it differed (UINT64_MAX = never)
std::vector<uint32_t> g_diff_count;         // per chunk: steps it differed
uint64_t g_steps_compared = 0, g_steps_with_diff = 0, g_first_diff_step = UINT64_MAX;

uint8_t g_last_disabled[kPlayers] = {0xff, 0xff};
uint64_t g_reads = 0;
ULONGLONG g_last_read_tick = 0;  // input reads only happen while fighters exist (intro onwards)
constexpr ULONGLONG kRoundGapMs = 500;

template <class T>
T& field(uintptr_t obj, uintptr_t off) {
  return *reinterpret_cast<T*>(obj + off);
}

uint64_t hash_words(const uint64_t* p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x9e3779b97f4a7c15ull;
    h ^= h >> 29;
  }
  return h;
}

// How many bytes from `base` are committed and readable (up to `want`).
size_t readable_span(uintptr_t base, size_t want) {
  size_t got = 0;
  while (got < want) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(base + got), &mbi, sizeof(mbi))) break;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
    got = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - base;
  }
  return std::min(got, want) & ~(kChunk - 1);
}

void setup_checksums() {
  g_chunks = 0;
  for (int p = 0; p < kPlayers; ++p) {
    const uintptr_t f = g_get_fighter(static_cast<uint8_t>(p));
    g_fsize[p] = f ? readable_span(f, kFighterSizeGuess) : 0;
    g_chunks += g_fsize[p] / kChunk;
    RB_LOG("[sync] P%d fighter 0x%llx: hashing 0x%zx bytes (%zu chunks)", p + 1, static_cast<unsigned long long>(f),
           g_fsize[p], g_fsize[p] / kChunk);
  }
}

// Hash both fighters into `out` (g_chunks entries).
void hash_step(uint64_t* out) {
  size_t i = 0;
  for (int p = 0; p < kPlayers; ++p) {
    const uintptr_t f = g_get_fighter(static_cast<uint8_t>(p));
    for (size_t off = 0; off < g_fsize[p]; off += kChunk)
      out[i++] = f ? hash_words(reinterpret_cast<const uint64_t*>(f + off), kChunk / 8) : 0;
  }
}

void describe_chunk(size_t idx, int* player, size_t* offset) {
  const size_t c0 = g_fsize[0] / kChunk;
  *player = idx < c0 ? 0 : 1;
  *offset = (idx < c0 ? idx : idx - c0) * kChunk;
}

void log_compare_summary() {
  RB_LOG("[sync] compared %llu steps: %llu with differences, first at step %lld",
         static_cast<unsigned long long>(g_steps_compared), static_cast<unsigned long long>(g_steps_with_diff),
         g_first_diff_step == UINT64_MAX ? -1ll : static_cast<long long>(g_first_diff_step));
  std::vector<size_t> idx;
  for (size_t c = 0; c < g_first_diff.size(); ++c)
    if (g_first_diff[c] != UINT64_MAX) idx.push_back(c);
  std::sort(idx.begin(), idx.end(), [](size_t a, size_t b) { return g_first_diff[a] < g_first_diff[b]; });
  RB_LOG("[sync] %zu of %zu chunks ever differed (earliest first):", idx.size(), g_first_diff.size());
  for (size_t k = 0; k < idx.size() && k < 60; ++k) {
    int p;
    size_t off;
    describe_chunk(idx[k], &p, &off);
    RB_LOG("[sync]   P%d +0x%06zx..+0x%06zx  first step %llu  differed %u/%llu steps", p + 1, off, off + kChunk,
           static_cast<unsigned long long>(g_first_diff[idx[k]]), g_diff_count[idx[k]],
           static_cast<unsigned long long>(g_steps_compared));
  }
}

// Once per step (player 0's read, before the game reads input): trigger + checksum.
void on_step_start(uintptr_t /*f0*/) {
  // Trigger: the first input read after a gap. The read is only called while the fighters exist,
  // so after menus/loading the first read is the first step of the round intro: a fixed point in
  // sim time (as long as nobody skips the intro).
  const ULONGLONG tick = GetTickCount64();
  const bool round_start = g_last_read_tick == 0 || tick - g_last_read_tick >= kRoundGapMs;
  g_last_read_tick = tick;
  if (round_start) RB_LOG("[sync] round start (first input read after a gap)");

  if (round_start && (g_mode == Mode::ArmedRecord || g_mode == Mode::ArmedPlay)) {
    g_step = 0;
    setup_checksums();
    if (g_mode == Mode::ArmedRecord) {
      for (auto& t : g_tape) t.clear();
      g_rec_hashes.clear();
      g_rec_hashes.reserve(g_chunks * 3600);
      g_mode = Mode::Recording;
      RB_LOG("[sync] trigger: round start -> RECORDING from step 0");
    } else {
      g_cursor[0] = g_cursor[1] = 0;
      g_first_diff.assign(g_chunks, UINT64_MAX);
      g_diff_count.assign(g_chunks, 0);
      g_steps_compared = g_steps_with_diff = 0;
      g_first_diff_step = UINT64_MAX;
      g_mode = Mode::Playing;
      RB_LOG("[sync] trigger: round start -> PLAYING from step 0 (%zu recorded steps)",
             g_rec_hashes.size() / (g_chunks ? g_chunks : 1));
    }
  }

  if (g_mode == Mode::Recording && g_step < kMaxSteps) {
    const size_t at = g_rec_hashes.size();
    g_rec_hashes.resize(at + g_chunks);
    hash_step(g_rec_hashes.data() + at);
  } else if (g_mode == Mode::Playing) {
    const size_t recorded_steps = g_chunks ? g_rec_hashes.size() / g_chunks : 0;
    if (g_step < recorded_steps) {
      static std::vector<uint64_t> now;
      now.resize(g_chunks);
      hash_step(now.data());
      const uint64_t* rec = g_rec_hashes.data() + g_step * g_chunks;
      size_t diffs = 0;
      for (size_t c = 0; c < g_chunks; ++c) {
        if (now[c] == rec[c]) continue;
        ++diffs;
        ++g_diff_count[c];
        if (g_first_diff[c] == UINT64_MAX) g_first_diff[c] = g_step;
      }
      ++g_steps_compared;
      if (diffs) {
        ++g_steps_with_diff;
        if (g_first_diff_step == UINT64_MAX) {
          g_first_diff_step = g_step;
          RB_LOG("[sync] FIRST DIFFERENCE at step %llu: %zu chunks", static_cast<unsigned long long>(g_step), diffs);
        }
      }
      if (g_step + 1 == recorded_steps) {
        RB_LOG("[sync] reached end of recording");
        log_compare_summary();
      }
    }
  }
  if (g_mode == Mode::Recording || g_mode == Mode::Playing) ++g_step;
}

void __fastcall hook_read_input(uint8_t player) {
  const uintptr_t fighter = player < kPlayers ? g_get_fighter(player) : 0;
  if (player < kPlayers) g_fighter_seen[player] = fighter;
  net_probe::input_read(player, fighter);
  uint16_t net_idx = 0xffff;  // net mode: the history slot this read pushes the device input into
  {
    std::lock_guard lock(g_mutex);
    ++g_reads;
    // Online match (net_probe): never inject recorded input.
    if ((g_mode == Mode::Playing || g_mode == Mode::ArmedPlay) && net_probe::online()) {
      RB_LOG("[sync] playback stopped: online match");
      g_mode = Mode::Idle;
    }
    if (fighter) {
      const uint8_t disabled = field<uint8_t>(fighter, kOffInputDisabled);
      if (disabled != g_last_disabled[player] && g_last_disabled[player] != 0xff)
        RB_LOG("[sync] P%u input-disabled %u -> %u (read #%llu, %s)", player + 1, g_last_disabled[player], disabled,
               static_cast<unsigned long long>(g_reads),
               g_sync == SyncPhase::Capture ? "pass A" : g_sync == SyncPhase::Replay ? "pass B" : "no test step");
      if (player == 0) on_step_start(fighter);
      g_last_disabled[player] = disabled;

      if (g_mode == Mode::Playing && g_cursor[player] < g_tape[player].size())
        field<uint16_t>(fighter, kOffOverride) = g_tape[player][g_cursor[player]++];
      if (g_sync == SyncPhase::Replay && g_sync_valid[player]) field<uint16_t>(fighter, kOffOverride) = g_sync_in[player];
      // Net: not while input is disabled (intro, KO): the game reads 0 then and the override would beat that.
      if (g_sync == SyncPhase::Net && field<int32_t>(fighter, kOffControl) == 1) {
        net_idx = field<uint16_t>(fighter, kOffRing + 0x20) & 0xf;
        if (!disabled && player == g_net_remote) field<uint16_t>(fighter, kOffOverride) = g_net_value;
        if (!disabled && player != g_net_remote && g_net_local >= 0)
          field<uint16_t>(fighter, kOffOverride) = static_cast<uint16_t>(g_net_local);
      }
    }
  }

  g_orig(player);

  if (!fighter) return;
  std::lock_guard lock(g_mutex);
  if (g_mode == Mode::Recording && field<int32_t>(fighter, kOffControl) == 1)
    g_tape[player].push_back(field<uint16_t>(fighter, kOffFinal));
  if (g_sync == SyncPhase::Capture && field<int32_t>(fighter, kOffControl) == 1) {
    g_sync_in[player] = field<uint16_t>(fighter, kOffFinal);
    g_sync_valid[player] = true;
    read_ring(fighter, g_sync_ring[player]);
    g_sync_ring_valid[player] = true;
  }
  if (g_sync == SyncPhase::Net && net_idx != 0xffff) {
    // The read pushed the device input into ring[idx] (0 while disabled) and left the final one in +0x1678 /
    // +0x16ac (docs/notes/04-input.md). The slot gets the final input: what the device sent at re-run time
    // isn't this frame's state.
    uint16_t& slot = field<uint16_t>(fighter, kOffRing + 2 * net_idx);
    const uint16_t fin = field<uint16_t>(fighter, kOffFinal);
    if (player == g_net_remote) {
      g_net_in.remote_device = slot;
      g_net_in.remote_used = fin;
      g_net_in.remote_valid = true;
    } else {
      g_net_in.local = fin;
      g_net_in.local_valid = true;
    }
    slot = fin;
  }
  if (g_sync == SyncPhase::Replay && g_sync_ring_valid[player] && field<int32_t>(fighter, kOffControl) == 1) {
    if (g_ring_replay < 0) g_ring_replay = config::get_int(L"debug", L"input_ring_replay", 1);
    uint16_t now[17];
    read_ring(fighter, now);
    ++g_ring_checked;
    if (std::memcmp(now, g_sync_ring[player], sizeof now) != 0) {
      ++g_ring_diff;
      if (g_ring_logged++ < 60) {
        char a[160], b[160];
        fmt_ring(a, sizeof a, g_sync_ring[player]);
        fmt_ring(b, sizeof b, now);
        RB_LOG("[sync] P%u input history after B's read differs (final input %x, device now %x): A %s | B %s%s", player + 1,
               field<uint16_t>(fighter, kOffFinal), field<uint16_t>(fighter, 0x1678), a, b,
               g_ring_replay ? " -> A's put back" : "");
      }
      if (g_ring_replay) std::memcpy(reinterpret_cast<void*>(fighter + kOffRing), g_sync_ring[player], sizeof now);
    }
  }
}
}  // namespace

bool install() {
  if (!build::supported() ||
      !build::prologue_matches(kRvaReadInput, kReadInputPrologue, sizeof(kReadInputPrologue), "battle input read") ||
      !build::prologue_matches(kRvaGetFighter, kGetFighterPrologue, sizeof(kGetFighterPrologue), "get fighter"))
    return false;
  g_get_fighter = reinterpret_cast<GetFighter_t>(mem::rva(kRvaGetFighter));
  void* target = reinterpret_cast<void*>(mem::rva(kRvaReadInput));
  const bool ok = MH_CreateHook(target, reinterpret_cast<void*>(hook_read_input),
                                reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(target) == MH_OK;
  RB_LOG("[binput] input read hook %s (F2 = arm/stop record, F3 = arm/stop playback; both start at the "
         "next round start)",
         ok ? "ok" : "FAILED");
  return ok;
}

void sync_capture() {
  std::lock_guard lock(g_mutex);
  g_sync = SyncPhase::Capture;
  for (bool& v : g_sync_valid) v = false;
  for (bool& v : g_sync_ring_valid) v = false;
}

void sync_replay() {
  std::lock_guard lock(g_mutex);
  g_sync = SyncPhase::Replay;
}

SyncInputs sync_captured() {
  std::lock_guard lock(g_mutex);
  SyncInputs s;
  for (int p = 0; p < kPlayers && p < 2; ++p) {
    s.in[p] = g_sync_in[p];
    s.valid[p] = g_sync_valid[p];
    std::memcpy(s.ring[p], g_sync_ring[p], sizeof s.ring[p]);
    s.ring_valid[p] = g_sync_ring_valid[p];
  }
  return s;
}

void sync_replay(const SyncInputs& in) {
  std::lock_guard lock(g_mutex);
  for (int p = 0; p < kPlayers && p < 2; ++p) {
    g_sync_in[p] = in.in[p];
    g_sync_valid[p] = in.valid[p];
    std::memcpy(g_sync_ring[p], in.ring[p], sizeof g_sync_ring[p]);
    g_sync_ring_valid[p] = in.ring_valid[p];
  }
  g_sync = SyncPhase::Replay;
}

void net_frame(int remote, uint16_t value, int local) {
  std::lock_guard lock(g_mutex);
  g_net_remote = remote;
  g_net_value = value;
  g_net_local = local;
  g_net_in = NetInputs{};
  g_sync = SyncPhase::Net;
}

NetInputs net_captured() {
  std::lock_guard lock(g_mutex);
  return g_net_in;
}

void sync_end() {
  std::lock_guard lock(g_mutex);
  g_sync = SyncPhase::None;
}

void log_sync_stats() {
  std::lock_guard lock(g_mutex);
  RB_LOG("[sync] input history in pass B: %llu reads checked, %llu differed from pass A's (%s)",
         (unsigned long long)g_ring_checked, (unsigned long long)g_ring_diff,
         g_ring_replay == 0 ? "left as they were" : "A's put back");
}

uintptr_t fighter(int player) { return player >= 0 && player < kPlayers ? g_fighter_seen[player].load() : 0; }

void toggle_record() {
  if (net_probe::refuse("F2 (record)")) return;
  std::lock_guard lock(g_mutex);
  if (g_mode == Mode::Recording || g_mode == Mode::ArmedRecord) {
    RB_LOG("[sync] record stopped (%s): P1 %zu steps, P2 %zu steps, %zu hashed steps", name(g_mode),
           g_tape[0].size(), g_tape[1].size(), g_chunks ? g_rec_hashes.size() / g_chunks : 0);
    g_mode = Mode::Idle;
    return;
  }
  for (int p = 0; p < kPlayers; ++p) {
    const uintptr_t f = g_get_fighter(static_cast<uint8_t>(p));
    if (f)
      RB_LOG("[binput] P%d fighter 0x%llx control %d delay %u input-disabled %u", p + 1,
             static_cast<unsigned long long>(f), field<int32_t>(f, kOffControl), field<uint16_t>(f, kOffDelay),
             field<uint8_t>(f, kOffInputDisabled));
  }
  g_mode = Mode::ArmedRecord;
  RB_LOG("[sync] record ARMED: starts at the next round start (first input read after a 0.5 s gap)");
}

void toggle_playback() {
  if (net_probe::refuse("F3 (playback)")) return;
  std::lock_guard lock(g_mutex);
  if (g_mode == Mode::Playing || g_mode == Mode::ArmedPlay) {
    RB_LOG("[sync] playback stopped (%s) at P1 %zu/%zu", name(g_mode), g_cursor[0], g_tape[0].size());
    if (g_mode == Mode::Playing) log_compare_summary();
    g_mode = Mode::Idle;
    return;
  }
  if (g_tape[0].empty() && g_tape[1].empty()) {
    RB_LOG("[sync] nothing recorded yet");
    return;
  }
  g_mode = Mode::ArmedPlay;
  RB_LOG("[sync] playback ARMED: starts at the next round start (first input read after a 0.5 s gap)");
}
uint64_t reads() {
  std::lock_guard lock(g_mutex);
  return g_reads;
}
}  // namespace rb::battle_input
