#include "core/watch_stream.h"

#include <windows.h>

#include <MinHook.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/frame_step.h"

namespace rb::watch_stream {
namespace {
// Sender class (vtable +0x4d41740): +8 start, +0x20 send (task 2), +0x28 record (task 1).
constexpr uintptr_t kRvaStart = 0x38b9390, kRvaSend = 0x38b8fd0, kRvaRecord = 0x38b91e0;
constexpr uint8_t kStartPro[24] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
                                   0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x58, 0x48, 0x89, 0x74, 0x24};
constexpr uint8_t kSendPro[16] = {0x48, 0x8B, 0xC4, 0x56, 0x57, 0x41, 0x56, 0x48,
                                  0x83, 0xEC, 0x70, 0x48, 0xC7, 0x40, 0xA0, 0xFE};
constexpr uint8_t kRecordPro[40] = {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83,
                                    0xEC, 0x40, 0x48, 0xC7, 0x40, 0xB8, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x58, 0x08,
                                    0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x20, 0x4C, 0x8B, 0xF1, 0x48};
// Spectator manager (static): stream object pointer at +0x1b90, sender object at +0x1b98.
constexpr uintptr_t kRvaManager = 0x5e24460, kManagerSize = 0x7420, kOffStream = 0x1b90, kOffSender = 0x1b98;
// Sender: 14 spectator pointers, 1024 frames of 4 bytes per player {u16 input, u8 flags, u8 present}, next frame to send.
constexpr uintptr_t kOffSpectators = 0x18, kOffFrames = 0x88, kOffCursor = 0x2088;
constexpr uint32_t kFrames = 0x400, kNone = UINT32_MAX;
constexpr uintptr_t kRvaApp = 0x5dad680, kOffPauseApplied = 0x510;
constexpr int kMaxPerFrame = 4;      // sent in one frame when several became final at once
constexpr size_t kMaxHeld = 256;     // never expected: sent whatever their state from here on
constexpr uint32_t kHashEvery = 600;  // stream frames between two hash lines

using Start_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Tick_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Start_t g_start = nullptr;
Tick_t g_send = nullptr, g_record = nullptr;
bool g_on = false;

struct Slots {
  uint32_t p[2] = {};
  bool operator==(const Slots&) const = default;
};
// A frame recorded but not sent: it lives in the sender's own ring, after the cursor.
struct Held {
  uint64_t frame;  // ring::latest() when it ran
  Slots was;       // the slots before it was recorded
};

std::mutex g_m;
std::deque<Held> g_held;
bool g_own = false;            // the last record was ours (else the stock path ran)
uint32_t g_open = kNone;       // stream frame whose slots were written but that isn't in g_held yet
Slots g_open_was;
uint32_t g_dropped_from = 0;   // stream frame of g_dropped[0]
std::vector<Slots> g_dropped;  // what the last load dropped, to count the frames it changed
uint64_t g_hash = 0;
uint64_t g_sent = 0, g_changed = 0, g_redone = 0, g_forced = 0;
size_t g_most = 0;

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}
uint32_t& slot(uintptr_t s, uint32_t player, uint32_t frame) {
  return at<uint32_t>(s + kOffFrames + player * 0x1000 + (frame & (kFrames - 1)) * 4);
}
Slots read(uintptr_t s, uint32_t f) { return Slots{{slot(s, 0, f), slot(s, 1, f)}}; }
void write(uintptr_t s, uint32_t f, const Slots& v) {
  slot(s, 0, f) = v.p[0];
  slot(s, 1, f) = v.p[1];
}
bool present(const Slots& v) { return (v.p[0] >> 24) && (v.p[1] >> 24); }
uint32_t next_frame(uintptr_t s) { return at<uint32_t>(s + kOffCursor) + static_cast<uint32_t>(g_held.size()); }
// The running stream if this PC sends one, else 0.
uintptr_t sender() {
  const uintptr_t m = mem::rva(kRvaManager), s = at<uintptr_t>(m + kOffStream);
  return s == m + kOffSender ? s : 0;
}
int spectators(uintptr_t s) {
  int n = 0;
  for (int i = 0; i < 14; ++i) {
    const uintptr_t p = at<uintptr_t>(s + kOffSpectators + i * 8);
    if (p && at<int>(p) != -1) ++n;
  }
  return n;
}
void forget() {
  g_held.clear();
  g_dropped.clear();
  g_open = kNone;
}

// Where stock sends the frame and moves on: not in a held frame (pause bit 0x100, applied since the record step).
void commit(uintptr_t s) {
  if (frame_step::hold_applied()) return;
  const uint32_t f = next_frame(s);
  const Slots now = read(s, f);
  if (g_open != f || !present(now)) return;
  if (f - g_dropped_from < g_dropped.size()) {
    ++g_redone;
    if (!(g_dropped[f - g_dropped_from] == now)) ++g_changed;
  }
  g_held.push_back(Held{ring::latest(), g_open_was});
  if (g_held.size() > g_most) g_most = g_held.size();
  g_open = kNone;
}

void __fastcall hook_start(uintptr_t s, uintptr_t b, uintptr_t c, uintptr_t d) {
  g_start(s, b, c, d);
  std::lock_guard lock(g_m);
  if (!g_held.empty()) RB_LOG("[watch] the last match's stream ended with %zu frames not sent", g_held.size());
  forget();
  g_hash = 0xcbf29ce484222325;
  RB_LOG("[watch] spectator stream started: %d spectators", spectators(s));
}

void __fastcall hook_record(uintptr_t s, uintptr_t b, uintptr_t c, uintptr_t d) {
  std::lock_guard lock(g_m);
  g_own = sync_test::online_rollback() || !g_held.empty();
  if (!g_own) {
    g_open = kNone;
    g_record(s, b, c, d);
    return;
  }
  const uint32_t cursor = at<uint32_t>(s + kOffCursor), f = next_frame(s);
  if (g_open != f) {
    g_open = f;
    g_open_was = read(s, f);
  }
  // Recorded in every frame. Stock leaves out those after a held one (the pause bit is applied later in the frame),
  // which hold the same inputs: nothing was simulated in between. A re-run frame can't rely on the bit of the frame before.
  const uintptr_t app = at<uintptr_t>(mem::rva(kRvaApp));
  const uint32_t pause = app ? at<uint32_t>(app + kOffPauseApplied) & 0x100 : 0;
  if (pause) at<uint32_t>(app + kOffPauseApplied) &= ~0x100u;
  at<uint32_t>(s + kOffCursor) = f;
  g_record(s, b, c, d);
  at<uint32_t>(s + kOffCursor) = cursor;
  if (pause) at<uint32_t>(app + kOffPauseApplied) |= pause;
}

void __fastcall hook_send(uintptr_t s, uintptr_t b, uintptr_t c, uintptr_t d) {
  std::lock_guard lock(g_m);
  if (!g_own) {
    g_send(s, b, c, d);
    return;
  }
  commit(s);
  if (frame_step::hold_applied()) return;  // stock's sender does nothing then
  const bool loads = sync_test::online_saves();
  for (int n = 0; n < kMaxPerFrame && !g_held.empty(); ++n) {
    if (loads && g_held.front().frame >= ring::oldest()) {
      if (g_held.size() <= kMaxHeld) break;
      ++g_forced;
    }
    const uint32_t f = at<uint32_t>(s + kOffCursor);
    const Slots v = read(s, f);
    g_send(s, b, c, d);
    if (at<uint32_t>(s + kOffCursor) == f) break;
    g_held.pop_front();
    ++g_sent;
    for (const uint32_t p : v.p) g_hash = (g_hash ^ (p & 0xffffff)) * 0x100000001b3;
    // Both players' PCs send the same frames: these lines must be the same in both logs.
    if ((f + 1) % kHashEvery == 0)
      RB_LOG("[watch] spectator stream frame %u: hash %016llx", f + 1, static_cast<unsigned long long>(g_hash));
  }
}

bool create(uintptr_t rva, void* detour, void* orig) {
  return MH_CreateHook(reinterpret_cast<void*>(mem::rva(rva)), detour, reinterpret_cast<void**>(orig)) == MH_OK;
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"watch_stream", 1) || !build::supported()) return;
  bool ok = build::prologue_matches(kRvaStart, kStartPro, sizeof kStartPro, "spectator stream start") &&
            build::prologue_matches(kRvaSend, kSendPro, sizeof kSendPro, "spectator stream send") &&
            build::prologue_matches(kRvaRecord, kRecordPro, sizeof kRecordPro, "spectator stream record");
  // All or none: enabled only once every one exists.
  ok = ok && create(kRvaStart, &hook_start, &g_start) && create(kRvaSend, &hook_send, &g_send) &&
       create(kRvaRecord, &hook_record, &g_record);
  if (ok) {
    battle_heap::keep_range(mem::rva(kRvaManager), kManagerSize);
    for (uintptr_t rva : {kRvaStart, kRvaSend, kRvaRecord})
      ok = hooking::enable(reinterpret_cast<void*>(mem::rva(rva))) == MH_OK && ok;
  }
  g_on = ok;
  RB_LOG("[watch] spectators get final inputs only: %s", ok ? "ok" : "FAILED (they desync after rollbacks)");
}

void on_load() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  const uintptr_t s = sender();
  if (!s || !g_own) return;
  const uint64_t target = ring::loading();
  size_t keep = g_held.size();
  while (keep && g_held[keep - 1].frame >= target) --keep;
  const uint32_t cursor = at<uint32_t>(s + kOffCursor), end = next_frame(s);
  if (g_open == end) write(s, end, g_open_was);
  g_open = kNone;
  g_dropped_from = cursor + static_cast<uint32_t>(keep);
  g_dropped.clear();
  for (size_t i = keep; i < g_held.size(); ++i) {
    const uint32_t f = cursor + static_cast<uint32_t>(i);
    g_dropped.push_back(read(s, f));
    write(s, f, g_held[i].was);
  }
  g_held.resize(keep);
}

void rerun_task2() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  if (!g_own) return;
  if (const uintptr_t s = sender()) commit(s);
}

void log_stats() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  const uintptr_t s = sender();
  if (!s) return;
  RB_LOG("[watch] spectator stream: %d spectators, frame %u, %llu sent by the mod, %zu held back (most %zu); re-run before "
         "they were sent %llu, inputs changed in %llu; sent too early %llu",
         spectators(s), at<uint32_t>(s + kOffCursor), (unsigned long long)g_sent, g_held.size(), g_most,
         (unsigned long long)g_redone, (unsigned long long)g_changed, (unsigned long long)g_forced);
}
}  // namespace rb::watch_stream
