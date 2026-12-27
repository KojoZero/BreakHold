#include "core/rng_watch.h"

#include <windows.h>
#include <intrin.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <array>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/data_watch.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"

namespace rb::rng_watch {
namespace {
constexpr uintptr_t kRvaGen = 0x26b98e0;
constexpr uint8_t kGenPrologue[9] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9};
constexpr uintptr_t kRvaPtr = 0x5e43158;   // uint32_t* -> the state (normally +0x5e41dd0)
constexpr size_t kStateBytes = 0x4e2 * 4;  // index + 2 x 624 words + the tempering mask word
using Gen_t = float(__fastcall*)(uint32_t*);
Gen_t g_gen = nullptr;
bool g_on = false;

constexpr int kFrames = 14;  // the script interpreter (+0x1776a40) has 21 callers: the script is deeper
struct Draw {
  uint32_t st[kFrames] = {};  // RVAs, innermost first (the generator hook: st[0] = its caller)
  uint32_t index = 0;         // generator hook: index before the draw; index watch: index after the write
  bool step_thread = false;
  bool same_site(const Draw& o) const { return std::memcmp(st, o.st, sizeof st) == 0; }
};
using Site = std::array<uint32_t, kFrames>;
Site site_of(const Draw& d) {
  Site s;
  std::memcpy(s.data(), d.st, sizeof d.st);
  return s;
}
struct Extra {
  uint64_t a_only = 0, b_only = 0;  // draws in one pass with no matching draw in the other (per cycle)
};
std::map<Site, Extra> g_extra;
// Hardware write watch on the index dword (2026-12-17 training run: A drew 1-3 more numbers than B in 60
// of 1078 cycles, next to request/effect blocks only A made; the draws are inlined, so no function to
// hook). ini [debug] rng_index_watch (default 1).
bool g_index_watch = false;
uintptr_t g_watched = 0;
uint64_t g_index_hits = 0;
thread_local bool t_self = false;  // our own writes (load) are not draws
std::mutex g_m;
char g_pass = '-';  // 'A' / 'B' while a pass records draws
std::vector<Draw> g_draws[2];
uint64_t g_h[4] = {};  // A start, A end, B start, B end
uint32_t g_idx[4] = {};
uint64_t g_cycles = 0, g_start_diff = 0, g_end_diff = 0, g_draws_diff = 0, g_logged = 0, g_with_draws = 0;
uint64_t g_draws_total = 0;
bool g_restore = false;

// Hit-reaction voice (2026-12-17, index watch over a training run: every draw that happened in one pass
// only came from here). Damage code FUN_143aabce0 calls FUN_14399b400(voice manager DAT_145e741a0, player,
// ...); it skips when the sound registry DAT_145e13ae8 still has a voice playing for that player (flags
// 0x10|p, FUN_1437df070), else runs voice script 0x7423f0d9, whose "random int in [a,b]" native
// (FUN_14399d7c0) draws from the shared generator. Audio isn't rolled back, so a re-run frame finds A's voice
// still playing and draws nothing: the gameplay generator ends 1-2 draws apart. While the call runs, the
// generator pointer points at a private generator (voice choice is cosmetic). ini [debug] voice_rng_private.
constexpr uintptr_t kRvaVoice = 0x399b400;
constexpr uint8_t kVoicePrologue[11] = {0x40, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xEC, 0x38};
using Voice_t = void(__fastcall*)(void*, uint8_t, uint8_t, uint32_t, uint8_t, char);
Voice_t g_voice = nullptr;
alignas(64) uint8_t g_private[kStateBytes];
bool g_private_ready = false;
uint64_t g_voice_calls = 0, g_voice_private_draws = 0;
// Per cycle: hit voices that drew (= the voice script ran, unless its range was a single value) in each pass,
// to match against the 0x80 sound-instance blocks (+0x24cd15f, +0x2a6db94) that only one pass has.
uint32_t g_voice_started[2] = {};
uint64_t g_voice_cycles_differ = 0, g_voice_logged = 0;
struct Saved {
  const uint8_t* at = nullptr;
  uint8_t bytes[kStateBytes];
};
Saved g_saved[ring::kSlots];
uint64_t g_loads = 0, g_put_back = 0;

bool read_state(uint64_t& h, uint32_t& idx) {
  __try {
    const auto* p = *reinterpret_cast<const uint8_t* const*>(mem::rva(kRvaPtr));
    if (!p) return false;
    uint64_t x = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < kStateBytes; ++i) x = (x ^ p[i]) * 0x100000001b3ull;
    h = x;
    std::memcpy(&idx, p, 4);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void snap(int i) {
  if (!g_on) return;
  uint64_t h = 0;
  uint32_t idx = 0;
  read_state(h, idx);
  std::lock_guard lock(g_m);
  g_h[i] = h;
  g_idx[i] = idx;
}

float __fastcall hook_gen(uint32_t* st) {
  if (sync_test::in_step() && !g_watched) {  // the index watch sees these draws too
    const uint32_t caller = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - mem::rva(0));
    std::lock_guard lock(g_m);
    if (g_pass == 'A' || g_pass == 'B') {
      auto& v = g_draws[g_pass == 'B'];
      if (v.size() < 4096) {
        Draw d;
        d.st[0] = caller;
        d.index = st ? *st : 0;
        d.step_thread = true;
        v.push_back(d);
      }
    }
  }
  return g_gen(st);
}

void __fastcall hook_voice(void* mgr, uint8_t player, uint8_t a3, uint32_t a4, uint8_t a5, char a6) {
  auto** slot = reinterpret_cast<uint8_t**>(mem::rva(kRvaPtr));
  uint8_t* shared = *slot;
  if (!shared) return g_voice(mgr, player, a3, a4, a5, a6);
  if (!g_private_ready) {  // a valid twister state to start from; the voice picks need no particular seed
    std::memcpy(g_private, shared, kStateBytes);
    g_private_ready = true;
  }
  uint32_t before = 0, after = 0;
  std::memcpy(&before, g_private, 4);
  *slot = g_private;
  g_voice(mgr, player, a3, a4, a5, a6);
  if (*slot == g_private) *slot = shared;  // reseeded inside (it never is): leave the new pointer alone
  std::memcpy(&after, g_private, 4);
  ++g_voice_calls;
  if (after != before) {
    ++g_voice_private_draws;
    std::lock_guard lock(g_m);
    if (g_pass == 'A' || g_pass == 'B') ++g_voice_started[g_pass == 'B'];
  }
}

uint32_t to_rva(uintptr_t a) {
  const uintptr_t base = mem::rva(0);
  return a >= base && a < base + 0x10000000 ? static_cast<uint32_t>(a - base) : 0xffffffffu;
}

uint32_t read_index() {
  __try {
    return *reinterpret_cast<const volatile uint32_t*>(g_watched);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}

void on_index_write(const uintptr_t* stack, int n) {
  if (t_self) return;
  Draw d;
  for (int i = 0; i < n && i < kFrames; ++i) d.st[i] = to_rva(stack[i]);
  d.step_thread = GetCurrentThreadId() == sync_test::step_thread();
  d.index = read_index();
  std::lock_guard lock(g_m);
  ++g_index_hits;
  if (g_pass == 'A' || g_pass == 'B') {
    auto& v = g_draws[g_pass == 'B'];
    if (v.size() < 4096) v.push_back(d);
  }
}

void arm_index_watch() {
  if (!g_index_watch || !data_watch::enabled()) return;
  uintptr_t p = 0;
  __try {
    p = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaPtr));
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    p = 0;
  }
  if (!p || (p == g_watched && data_watch::is_armed(p))) return;
  if (g_watched && g_watched != p) data_watch::disarm(g_watched);
  g_watched = 0;
  if (data_watch::arm(p, "random-number index", &on_index_write)) {
    g_watched = p;
    RB_LOG("[rng] watching the index dword at %p for draws", reinterpret_cast<void*>(p));
  } else {
    RB_LOG("[rng] index watch: no free debug register");
  }
}

int fmt_draw(char* out, size_t cap, const Draw& d, bool with_index = true) {
  int n = with_index ? sprintf_s(out, cap, " [%u%s", d.index, d.step_thread ? "" : " other thread") : sprintf_s(out, cap, " [");
  for (int i = 0; i < kFrames && d.st[i]; ++i)
    n += sprintf_s(out + n, cap - n, i ? "<+0x%x" : " +0x%x", d.st[i]);
  n += sprintf_s(out + n, cap - n, "]");
  return n;
}
}  // namespace

void install() {
  g_restore = config::get_int(L"debug", L"rng_restore", 1) != 0 && build::supported();
  RB_LOG("[rng] state rollback %s", g_restore ? "on" : "off");
  if (!build::supported()) return;
  if (config::get_int(L"debug", L"voice_rng_private", 1) != 0) {
    bool vok = build::prologue_matches(kRvaVoice, kVoicePrologue, sizeof(kVoicePrologue), "hit voice");
    if (vok) {
      void* t = reinterpret_cast<void*>(mem::rva(kRvaVoice));
      vok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_voice), reinterpret_cast<void**>(&g_voice)) == MH_OK &&
            rb::hooking::enable(t) == MH_OK;
    }
    RB_LOG("[rng] hit voice on a private generator: %s", vok ? "ok" : "FAILED");
  }
  g_on = config::get_int(L"debug", L"rng_watch", 1) != 0;
  if (!g_on) return;
  bool ok = build::prologue_matches(kRvaGen, kGenPrologue, sizeof(kGenPrologue), "random generator");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaGen));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_gen), reinterpret_cast<void**>(&g_gen)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  RB_LOG("[rng] generator hook %s (state hashes are taken either way)", ok ? "ok" : "FAILED");
  g_index_watch = config::get_int(L"debug", L"rng_index_watch", 1) != 0;
}

void save() {
  if (!g_restore) return;
  Saved& s = g_saved[ring::save_slot()];
  s.at = nullptr;
  __try {
    const auto* p = *reinterpret_cast<const uint8_t* const*>(mem::rva(kRvaPtr));
    if (!p) return;
    std::memcpy(s.bytes, p, kStateBytes);
    s.at = p;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    s.at = nullptr;
  }
}

void load() {
  if (!g_restore) return;
  Saved& s = g_saved[ring::load_slot()];
  auto* p = *reinterpret_cast<uint8_t* const*>(mem::rva(kRvaPtr));
  ++g_loads;
  if (!s.at || p != s.at) return;  // reseeded / moved since that save: leave it
  if (std::memcmp(p, s.bytes, kStateBytes) == 0) return;
  ++g_put_back;
  t_self = true;
  std::memcpy(p, s.bytes, kStateBytes);
  t_self = false;
}

void a_start() {
  if (!g_on) return;
  arm_index_watch();
  snap(0);
  std::lock_guard lock(g_m);
  g_draws[0].clear();
  g_draws[1].clear();
  g_voice_started[0] = g_voice_started[1] = 0;
  g_pass = 'A';
}
void a_end() {
  snap(1);
  std::lock_guard lock(g_m);
  g_pass = '-';
}
void b_start() {
  snap(2);
  std::lock_guard lock(g_m);
  g_pass = 'B';
}
void b_end() {
  if (!g_on) return;
  snap(3);
  std::lock_guard lock(g_m);
  g_pass = '-';
  ++g_cycles;
  const auto& a = g_draws[0];
  const auto& b = g_draws[1];
  g_draws_total += a.size();
  if (!a.empty() || !b.empty()) ++g_with_draws;
  const bool sdiff = g_h[0] != g_h[2], ediff = g_h[1] != g_h[3];
  bool ddiff = a.size() != b.size();
  size_t first = 0;
  for (; !ddiff && first < a.size(); ++first)
    if (!a[first].same_site(b[first]) || a[first].index != b[first].index) ddiff = true;
  if (!ddiff) first = 0;
  else if (first) --first;
  if (g_voice_started[0] != g_voice_started[1]) {
    ++g_voice_cycles_differ;
    if (g_voice_logged++ < 80)
      RB_LOG("[rng] cycle at frame %llu: hit voices started A %u B %u", (unsigned long long)ring::latest(),
             g_voice_started[0], g_voice_started[1]);
  }
  g_start_diff += sdiff;
  g_end_diff += ediff;
  g_draws_diff += ddiff;
  if (ddiff) {  // which call sites drew in one pass only (multiset difference)
    std::map<Site, int64_t> bal;
    for (const auto& d : a) ++bal[site_of(d)];
    for (const auto& d : b) --bal[site_of(d)];
    for (const auto& [k, v] : bal) {
      if (v > 0) g_extra[k].a_only += v;
      if (v < 0) g_extra[k].b_only += -v;
    }
  }
  if ((sdiff || ediff || ddiff) && g_logged < 120) {
    ++g_logged;
    char la[3000] = "", lb[3000] = "";
    int na = 0, nb = 0;
    for (size_t i = first; i < a.size() && i < first + 6 && na < 2750; ++i) na += fmt_draw(la + na, sizeof la - na, a[i]);
    for (size_t i = first; i < b.size() && i < first + 6 && nb < 2750; ++i) nb += fmt_draw(lb + nb, sizeof lb - nb, b[i]);
    RB_LOG("[rng] cycle at frame %llu: state at the start %s (A %016llx idx %u, B %016llx idx %u), at the end %s "
           "(idx A %u B %u); draws A %zu B %zu%s | from #%zu, A:%s | B:%s",
           (unsigned long long)ring::latest(), sdiff ? "DIFFERS" : "same", (unsigned long long)g_h[0], g_idx[0],
           (unsigned long long)g_h[2], g_idx[2], ediff ? "DIFFERS" : "same", g_idx[1], g_idx[3], a.size(), b.size(),
           ddiff ? " (sequence differs)" : "", first, la, lb);
  }
}

void log_stats() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  RB_LOG("[rng] %llu cycles (%llu with draws, %llu draws in pass A): state differs at B's start %llu, at the end %llu; "
         "draw sequence differs %llu",
         (unsigned long long)g_cycles, (unsigned long long)g_with_draws, (unsigned long long)g_draws_total,
         (unsigned long long)g_start_diff, (unsigned long long)g_end_diff, (unsigned long long)g_draws_diff);
  RB_LOG("[rng] state rollback: %llu loads, %llu put the state back", (unsigned long long)g_loads,
         (unsigned long long)g_put_back);
  if (g_voice)
    RB_LOG("[rng] hit voice: %llu calls, %llu drew from the private generator; cycles where A and B started a "
           "different number: %llu",
           (unsigned long long)g_voice_calls, (unsigned long long)g_voice_private_draws,
           (unsigned long long)g_voice_cycles_differ);
  if (g_watched || g_index_hits)
    RB_LOG("[rng] index watch: %llu writes seen; call sites that drew in one pass only: %zu", (unsigned long long)g_index_hits,
           g_extra.size());
  std::vector<std::pair<Site, Extra>> v(g_extra.begin(), g_extra.end());
  std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) {
    return x.second.a_only + x.second.b_only > y.second.a_only + y.second.b_only;
  });
  for (size_t i = 0; i < v.size() && i < 25; ++i) {
    Draw d;
    std::memcpy(d.st, v[i].first.data(), sizeof d.st);
    d.step_thread = true;
    char buf[400];
    fmt_draw(buf, sizeof buf, d, false);
    RB_LOG("[rng]   only in A %llu, only in B %llu: %s", (unsigned long long)v[i].second.a_only,
           (unsigned long long)v[i].second.b_only, buf);
  }
}
}  // namespace rb::rng_watch
