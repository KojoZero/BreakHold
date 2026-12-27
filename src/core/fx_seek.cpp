#include "core/fx_seek.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/build.h"
#include "core/coll_world.h"
#include "core/databp.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "hooks/alloc_track.h"

namespace rb::fx_seek {
namespace {
constexpr uintptr_t kRvaSeek = 0x24c9910;
constexpr uint8_t kSeekPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74,
                                     0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B, 0xE9, 0x41, 0x8B, 0xD9};
constexpr uintptr_t kOffTracks = 0xa0;  // instance -> track block (count +0xc8, tracks of 0xf0 from +0xec)
constexpr size_t kMaxBlock = 0x40000;
// Render-side "last applied" state of an instance, read by the seek apply FUN_14340d840 (+0x340d840):
// +0x58 time, +0x5c frame (it returns without advancing when the requested frame/time equal these),
// +0x60/+0x64 one-shot window. Pass A's apply sets them to frame N, so B's seek to N did nothing and the
// effect wasn't advanced for B's rendered frame: the every-other-frame flicker.
constexpr uintptr_t kOffApplied = 0x58;
constexpr size_t kAppliedLen = 0x10;

using Seek_t = bool(__fastcall*)(uintptr_t inst, uintptr_t ctx, int p3, int frame, float fframe, uintptr_t handle);
Seek_t g_orig = nullptr;
bool g_skip = false;     // ini fx_seek_skip: B skips a seek A already made (experiment; didn't fix the flicker)
bool g_restore = true;   // ini fx_tracks: roll back the instances' track blocks
bool g_frame = true;     // ini fx_frame: roll back the instances' last applied frame/time (+0x58..+0x67)

struct Rec {
  int p3, frame;
  bool result;
};
struct Copy {
  uintptr_t base = 0;
  size_t size = 0;
  std::vector<uint8_t> bytes;
};

std::mutex g_m;
std::unordered_map<uintptr_t, Rec> g_a;          // pass A's seeks this cycle
std::unordered_map<uintptr_t, uintptr_t> g_reg;  // every instance seen seeking -> its track block
// Per rollback-window slot (ring::kSlots): track blocks and applied state at that frame's save.
std::vector<Copy> g_saved_ring[ring::kSlots];
struct Applied {
  uintptr_t tracks;
  uint8_t bytes[kAppliedLen];
};
std::unordered_map<uintptr_t, Applied> g_applied_ring[ring::kSlots];  // instance -> its +0x58 state at the save
uint64_t g_applied_changed = 0;
std::vector<Copy> g_after_a;                      // diagnostic: instance + track blocks as A left them
std::unordered_map<uint64_t, int> g_diff_count;   // (block size << 16 | offset) -> cycles it differed
std::atomic<int> g_logged{0}, g_diff_logged{0};
std::atomic<uint64_t> g_calls_a{0}, g_calls_b{0}, g_skipped{0}, g_b_other{0};
uint64_t g_restored = 0, g_restore_changed = 0;

bool safe_copy(void* d, uintptr_t s, size_t n) {
  __try {
    std::memcpy(d, reinterpret_cast<const void*>(s), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
bool safe_write(uintptr_t d, const void* s, size_t n) {
  __try {
    std::memcpy(reinterpret_cast<void*>(d), s, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// Copies the tracked block that starts at p (or contains it) into out, once.
void add_block(uintptr_t p, std::vector<Copy>& out) {
  alloc_track::Block b;
  if (!p || !alloc_track::try_find(p, b) || b.size > kMaxBlock) return;
  for (const auto& c : out)
    if (c.base == b.base) return;
  Copy c;
  c.base = b.base;
  c.size = b.size;
  c.bytes.resize(b.size);
  if (safe_copy(c.bytes.data(), b.base, b.size)) out.push_back(std::move(c));
}

bool still_there(const Copy& c) {
  alloc_track::Block b;
  return alloc_track::try_find(c.base, b) && b.base == c.base && b.size == c.size;
}

void log_call(char ph, uintptr_t inst, int p3, int frame, float ff, bool result, const char* what) {
  if (g_logged.fetch_add(1) >= 30) return;
  int f0 = 0, f1 = 0;
  float f2 = 0;
  uint8_t b[3] = {};
  safe_copy(&f0, inst + 0x3d8, 4);
  safe_copy(&f1, inst + 0x3dc, 4);
  safe_copy(&f2, inst + 0x3e0, 4);
  safe_copy(b, inst + 0x3e4, 3);
  RB_LOG("[fx] %c seek inst %llx p3 %d frame %d (%.1f) -> %d %s | after: +0x3d8 %d %d %.1f flags %u %u %u", ph,
         static_cast<unsigned long long>(inst), p3, frame, ff, result ? 1 : 0, what, f0, f1, f2, b[0], b[1], b[2]);
}

// Diagnostic (ini fx_watch=1): once per run, a 5 s write watch on the first instance's track time.
std::atomic<bool> g_watch_started{false};
bool g_watch = false;

bool __fastcall hook_seek(uintptr_t inst, uintptr_t ctx, int p3, int frame, float ff, uintptr_t handle) {
  const char ph = coll_world::phase();
  if (ph != '-') {
    uintptr_t tracks = 0;
    if (safe_copy(&tracks, inst + kOffTracks, 8) && tracks) {
      {
        std::lock_guard lock(g_m);
        g_reg[inst] = tracks;
      }
      if (g_watch && !g_watch_started.exchange(true))
        std::thread([tracks, inst] {
          const uintptr_t addrs[2] = {tracks + 0xec, inst + 0x3dc};
          databp::watch_writes(addrs, 2, 4, "effect track time (+0xec) and pending seek frame (inst+0x3dc)", 5000);
        }).detach();
    }
  }
  if (ph == 'B') {
    ++g_calls_b;
    Rec a{};
    bool have = false;
    {
      std::lock_guard lock(g_m);
      auto it = g_a.find(inst);
      if (it != g_a.end()) {
        a = it->second;
        have = true;
      }
    }
    if (have && a.frame == frame && a.p3 == p3 && g_skip) {
      ++g_skipped;
      log_call('B', inst, p3, frame, ff, a.result, "SKIPPED (A seeked it there)");
      return a.result;
    }
    if (have && a.frame != frame) ++g_b_other;
    const bool r = g_orig(inst, ctx, p3, frame, ff, handle);
    log_call('B', inst, p3, frame, ff, r, have ? "" : "(not seeked in A)");
    return r;
  }
  const bool r = g_orig(inst, ctx, p3, frame, ff, handle);
  if (ph == 'A') {
    ++g_calls_a;
    {
      std::lock_guard lock(g_m);
      g_a[inst] = Rec{p3, frame, r};
    }
    log_call('A', inst, p3, frame, ff, r, "");
  }
  return r;
}

// Diagnostic: the state B left vs the state A left (same sim frame), logged per differing block.
void compare_after_b() {
  for (const auto& c : g_after_a) {
    if (!still_there(c)) continue;
    std::vector<uint8_t> now(c.size);
    if (!safe_copy(now.data(), c.base, c.size)) continue;
    char buf[600];
    int len = 0, n = 0;
    buf[0] = 0;
    for (size_t off = 0; off + 4 <= c.size; off += 4) {
      uint32_t a, v;
      std::memcpy(&a, c.bytes.data() + off, 4);
      std::memcpy(&v, now.data() + off, 4);
      if (a == v) continue;
      ++n;
      ++g_diff_count[(uint64_t)c.size << 16 | off];
      if (len < 480) len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx %x->%x", off, a, v);
    }
    if (n && g_diff_logged.fetch_add(1) < 40)
      RB_LOG("[fx] block %llx (0x%zx): %d words differ after B vs after A:%s", static_cast<unsigned long long>(c.base),
             c.size, n, buf);
  }
  g_after_a.clear();
}
}  // namespace

bool install() {
  if (g_orig) return true;
  if (!build::supported() || !build::prologue_matches(kRvaSeek, kSeekPrologue, sizeof(kSeekPrologue), "effect seek"))
    return false;
  g_skip = config::get_int(L"debug", L"fx_seek_skip", 0) != 0;
  g_restore = config::get_int(L"debug", L"fx_tracks", 1) != 0;
  g_watch = config::get_int(L"debug", L"fx_watch", 0) != 0;  // off: it takes and then clears all four debug registers (data_watch)
  g_frame = config::get_int(L"debug", L"fx_frame", 1) != 0;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaSeek));
  const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_seek), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(t) == MH_OK;
  RB_LOG("[fx] effect seek hook %s (track rollback %s, applied-frame rollback %s, B skips A's repeated seeks %s)",
         ok ? "ok" : "FAILED", g_restore ? "on" : "off", g_frame ? "on" : "off", g_skip ? "on" : "off");
  return ok;
}

void on_save() {
  std::lock_guard lock(g_m);
  compare_after_b();
  // Save every registered instance's track block; drop instances whose block is gone.
  std::vector<Copy>& saved = g_saved_ring[ring::save_slot()];
  std::unordered_map<uintptr_t, Applied>& applied = g_applied_ring[ring::save_slot()];
  saved.clear();
  applied.clear();
  for (auto it = g_reg.begin(); it != g_reg.end();) {
    uintptr_t tracks = 0;
    alloc_track::Block b;
    if (!safe_copy(&tracks, it->first + kOffTracks, 8) || tracks != it->second || !alloc_track::try_find(tracks, b) ||
        b.base != tracks) {
      it = g_reg.erase(it);
      continue;
    }
    if (g_restore) add_block(tracks, saved);
    if (g_frame) {
      Applied a{tracks, {}};
      if (safe_copy(a.bytes, it->first + kOffApplied, kAppliedLen)) applied[it->first] = a;
    }
    ++it;
  }
  static int n = 0;
  if ((g_calls_a || g_calls_b) && ++n % 300 == 0) {
    RB_LOG("[fx] seeks: A %llu, B %llu, B skipped %llu, B to another frame %llu; %zu instances, %llu loads put tracks "
           "back (%llu changed), applied frame put back %llu times",
           (unsigned long long)g_calls_a.load(), (unsigned long long)g_calls_b.load(),
           (unsigned long long)g_skipped.load(), (unsigned long long)g_b_other.load(), g_reg.size(),
           (unsigned long long)g_restored, (unsigned long long)g_restore_changed,
           (unsigned long long)g_applied_changed);
    for (const auto& [k, cnt] : g_diff_count)
      if (cnt >= 20)
        RB_LOG("[fx]   block 0x%llx off +0x%llx differed in %d cycles", (unsigned long long)(k >> 16),
               (unsigned long long)(k & 0xffff), cnt);
  }
  g_a.clear();
}

void on_load() {
  std::lock_guard lock(g_m);
  const std::vector<Copy>& saved = g_saved_ring[ring::load_slot()];
  const std::unordered_map<uintptr_t, Applied>& applied = g_applied_ring[ring::load_slot()];
  // Diagnostic copy first: the state A left.
  g_after_a.clear();
  for (const auto& [inst, rec] : g_a) {
    add_block(inst, g_after_a);
    uintptr_t tracks = 0;
    if (safe_copy(&tracks, inst + kOffTracks, 8)) add_block(tracks, g_after_a);
  }
  // Applied frame/time first: an instance whose track block is gone was destroyed, so leave it alone.
  for (const auto& [inst, a] : applied) {
    uintptr_t tracks = 0;
    alloc_track::Block b;
    if (!safe_copy(&tracks, inst + kOffTracks, 8) || tracks != a.tracks || !alloc_track::try_find(tracks, b) ||
        b.base != tracks)
      continue;
    uint8_t now[kAppliedLen];
    if (safe_copy(now, inst + kOffApplied, kAppliedLen) && std::memcmp(now, a.bytes, kAppliedLen) != 0) {
      ++g_applied_changed;
      safe_write(inst + kOffApplied, a.bytes, kAppliedLen);
    }
  }
  if (!g_restore) return;
  // The track block's +0x54..+0x8c is a mailbox the main thread reads while drawing (FUN_141144390
  // +0x1144390): a ring of 4 at +0x54, indices +0x64/+0x68, spin locks +0x6c and +0x88, and the entries it
  // took at +0x70..+0x84. Left as it is: written back, a lock word copied at the save while the main thread
  // held it stayed "held" for good and the picture froze (sim still running, 2026-12-16).
  constexpr size_t kMailLo = 0x54, kMailHi = 0x8c;
  for (const auto& c : saved) {
    if (!still_there(c)) continue;
    ++g_restored;
    if (std::memcmp(c.bytes.data(), reinterpret_cast<const void*>(c.base), c.size) != 0) {
      ++g_restore_changed;
      if (c.size > kMailHi) {
        safe_write(c.base, c.bytes.data(), kMailLo);
        safe_write(c.base + kMailHi, c.bytes.data() + kMailHi, c.size - kMailHi);
      } else {
        safe_write(c.base, c.bytes.data(), std::min(c.size, kMailLo));
      }
    }
  }
}

void close() {
  std::lock_guard lock(g_m);
  g_reg.clear();
  for (auto& v : g_saved_ring) v.clear();
  for (auto& m : g_applied_ring) m.clear();
  g_after_a.clear();
  g_a.clear();
}
}  // namespace rb::fx_seek
