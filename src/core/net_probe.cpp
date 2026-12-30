#include "core/net_probe.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_map>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/battle_heap.h"
#include "core/build.h"
#include "core/hooking.h"
#include "core/config.h"
#include "core/databp.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_online.h"
#include "core/page_cow.h"
#include "core/perf.h"
#include "core/threads.h"
#include "hooks/present.h"

namespace rb::net_probe {
namespace {
// Globals (RVAs, build 0x6b064024; docs/notes/04-input.md, 05-state.md).
constexpr uintptr_t kRvaInputSys = 0x5e1ea68;    // input device system*; its bytes 0..3 = battle player -> device
constexpr uintptr_t kRvaNetDevSys = 0x5e09500;   // online device system* (+0x37bd8e0: remote devices, dev >= 4)
constexpr uintptr_t kRvaOnlineObj = 0x5da94d8;   // online object* (pad sync; updated by +0x1f69cf0 in task 2)
constexpr uintptr_t kRvaBattleObj = 0x5e63390;   // battle object*; online flags at +0x47e5 / +0x47e6 (battle::pause)
constexpr uintptr_t kRvaFlowHolder = 0x5e5e0c0;  // battle-flow variant index at +0x380
// Online device system: session* at +0x2dd0 (remote count int at +0xe74, entries of 0xc bytes at +0xe5c, device
// id at entry +5), remote device objects at +0x2dd8 + i * 0xf0 (i < 2).
constexpr uintptr_t kOffSession = 0x2dd0, kOffRemoteDevs = 0x2dd8;
constexpr uintptr_t kOffSessCount = 0xe74, kOffSessEntries = 0xe5c;
// Fighter fields (battle_input.cpp).
constexpr uintptr_t kOffControl = 0x10, kOffDelay = 0x16aa, kOffRingIdx = 0x16a8, kOffFinal = 0x16ac;
// App object (frame_step.cpp).
constexpr uintptr_t kOffPauseApplied = 0x510, kOffPauseReq = 0x514, kOffSteps = 0x548, kOffAcc = 0x554,
                    kOffSpeed = 0x560;

bool g_log_on = true;
std::atomic<bool> g_online{false};
char g_reason[160] = "";
bool g_ignore_session = false;  // session signal already true in the main menu

// ---- safe reads (game memory may go away under us) ----
template <class T>
bool rd(uintptr_t a, T& out) {
  if (!a) return false;
  __try {
    out = *reinterpret_cast<const volatile T*>(a);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
uintptr_t ptr_at(uintptr_t a) {
  uintptr_t v = 0;
  return rd(a, v) ? v : 0;
}
bool safe_copy(void* dst, uintptr_t src, size_t n) {
  __try {
    std::memcpy(dst, reinterpret_cast<const void*>(src), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
size_t readable_span(uintptr_t base, size_t want) {
  size_t got = 0;
  while (got < want) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(base + got), &mbi, sizeof mbi)) break;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
    got = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - base;
  }
  return std::min(got, want) & ~size_t{3};
}

std::string where(uintptr_t a) {
  char buf[200];
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(a), &mod)) {
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    const char* name = path;
    for (DWORD i = 0; i < n; ++i)
      if (path[i] == '\\') name = path + i + 1;
    sprintf_s(buf, "%s+0x%llx", name, static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(mod)));
    return buf;
  }
  return "";
}
std::string addr_str(uintptr_t a) {
  std::string m = where(a);
  if (!m.empty()) return m;
  char buf[32];
  sprintf_s(buf, "0x%llx", static_cast<unsigned long long>(a));
  return buf;
}
// Which memory an object lives in: what a rollback would save / restore.
std::string location(uintptr_t a) {
  if (!a) return "null";
  std::string m = where(a);
  if (!m.empty()) return "image " + m;
  uintptr_t b = 0, e = 0, w = 0;
  if (battle_heap::region(b, e, w) && a >= b && a < e) return "battle heap";
  if (page_cow::contains(a)) return "page_cow heap";
  MEMORY_BASIC_INFORMATION mbi;
  char buf[160];
  if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi)) {
    sprintf_s(buf, "other (allocation 0x%llx, +0x%llx, type 0x%lx)",
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mbi.AllocationBase)),
              static_cast<unsigned long long>(a - reinterpret_cast<uintptr_t>(mbi.AllocationBase)), mbi.Type);
    return buf;
  }
  return "unknown";
}

// ---- online detection ----
int session_remote_count() {
  const uintptr_t sys = ptr_at(mem::rva(kRvaNetDevSys));
  const uintptr_t sess = sys ? ptr_at(sys + kOffSession) : 0;
  int32_t n = 0;
  return sess && rd(sess + kOffSessCount, n) ? n : 0;
}
void set_online(const char* why) {
  if (g_online.exchange(true)) return;
  strcpy_s(g_reason, why);
  RB_LOG("[netp] ONLINE MATCH detected (%s): game-changing dev hotkeys and tests are off for the rest of this "
         "session (restart the game for offline tests)",
         why);
}
void check_session() {
  if (g_ignore_session || g_online.load(std::memory_order_relaxed)) return;
  const int n = session_remote_count();
  if (n > 0) {
    char why[96];
    sprintf_s(why, "online session lists %d remote player%s", n, n == 1 ? "" : "s");
    set_online(why);
  }
}

// ---- change log (fields that should change rarely) ----
int g_changes = 0;
constexpr int kMaxChanges = 400;
template <class T>
void track(const char* name, T& last, T now, bool& seen) {
  if (seen && last == now) return;
  if (g_changes < kMaxChanges) {
    ++g_changes;
    if (seen)
      RB_LOG("[netp] %s: 0x%llx -> 0x%llx", name, static_cast<unsigned long long>(last),
             static_cast<unsigned long long>(now));
    else
      RB_LOG("[netp] %s: 0x%llx", name, static_cast<unsigned long long>(now));
  }
  last = now;
  seen = true;
}

// Per-player values from the latest input read (game's input thread).
struct PlayerSeen {
  std::atomic<int32_t> control{-1};
  std::atomic<int32_t> delay{-1};
  std::atomic<int32_t> device{-2};
  std::atomic<int32_t> ring_idx{-1};
  std::atomic<int32_t> final_in{-1};
};
PlayerSeen g_pl[2];
std::atomic<DWORD> g_input_thread{0};

// ---- frames ----
std::atomic<double> g_t_start{0};
std::atomic<uint64_t> g_frame_seq{0};
std::atomic<DWORD> g_task1_thread{0};
double g_prev_start = 0;
struct Window {
  uint64_t frames = 0, steps = 0, hist[4] = {}, over20 = 0, over33 = 0;
  double max_int = 0;
} g_win;
ULONGLONG g_win_t = 0;
int g_frame_lines = 0;
constexpr int kMaxFrameLines = 4000;
std::atomic<int> g_stall_samples{0};
std::atomic<uint64_t> g_stalled_frames{0};

int flow_state() {
  uint8_t v = 0xff;
  return rd(mem::rva(kRvaFlowHolder) + 0x380, v) ? v : -1;
}

// True under Wine/Proton (Linux). Wine's RtlLookupFunctionEntry / RtlVirtualUnwind fault when they walk a
// suspended thread's stack from another thread, so the thread-sampling below is skipped there.
bool on_wine() {
  static const bool wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
  return wine;
}

// ---- stack samples of a few threads (watcher thread) ----
void sample_thread(DWORD id, const char* role, double ms) {
  if (!id || id == GetCurrentThreadId()) return;
  if (on_wine()) {  // the suspend-and-unwind below crashes Wine's ntdll; log the stall without a stack
    RB_LOG("[netp]   stall %.1f ms, %s thread %lu (stack walk skipped on Wine)", ms, role, id);
    return;
  }
  HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, id);
  if (!h) return;
  uintptr_t frames[28];
  int n = 0;
  if (SuspendThread(h) != static_cast<DWORD>(-1)) {
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(h, &ctx)) n = diag::unwind(ctx, frames, 28);  // no allocation while suspended
    ResumeThread(h);
  }
  CloseHandle(h);
  std::string line;
  for (int i = 0; i < n; ++i) line += " " + addr_str(frames[i]);
  RB_LOG("[netp]   stall %.1f ms, %s thread %lu:%s", ms, role, id, line.c_str());
}
void sample_stall(double ms) {
  const DWORD t1 = g_task1_thread.load(), tp = present::thread_id(), ti = g_input_thread.load();
  sample_thread(t1, "frame task", ms);
  if (tp != t1) sample_thread(tp, "present", ms);
  if (ti != t1 && ti != tp) sample_thread(ti, "input read", ms);
}

// ---- task 2 profile (watcher thread only, except the begin/end flags) ----
std::atomic<DWORD> g_t2_tid{0};  // thread inside task 2, 0 = none
std::atomic<uint64_t> g_t2_frames{0};
std::atomic<double> g_t2_ms{0};
struct Cnt {
  uint64_t incl = 0, self = 0;
};
std::unordered_map<uintptr_t, Cnt> g_prof;
std::map<std::vector<uintptr_t>, uint64_t> g_prof_stacks;
uint64_t g_prof_samples = 0;
uintptr_t func_of(uintptr_t addr, bool ret) {
  const DWORD64 a = ret ? addr - 1 : addr;
  DWORD64 image = 0;
  PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(a, &image, nullptr);
  if (!fn) return addr;
  for (int i = 0; i < 8; ++i) {  // chained unwind info: the primary function's entry
    const auto* ui = reinterpret_cast<const uint8_t*>(image + fn->UnwindData);
    if (!((ui[0] >> 3) & 0x4)) break;
    const uint8_t codes = ui[2];
    fn = const_cast<PRUNTIME_FUNCTION>(reinterpret_cast<const RUNTIME_FUNCTION*>(ui + 4 + ((codes + 1) & ~1) * 2));
  }
  return static_cast<uintptr_t>(image + fn->BeginAddress);
}
void prof_sample() {
  static DWORD open_id = 0;
  static HANDLE h = nullptr;
  const DWORD id = g_t2_tid.load();
  if (!id || on_wine()) return;  // see sample_thread: the suspend-and-unwind crashes Wine's ntdll
  if (id != open_id) {
    if (h) CloseHandle(h);
    h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
    open_id = id;
  }
  if (!h) return;
  uintptr_t frames[40];
  int n = 0;
  if (SuspendThread(h) == static_cast<DWORD>(-1)) return;
  CONTEXT ctx{};
  ctx.ContextFlags = CONTEXT_FULL;
  if (g_t2_tid.load() == id && GetThreadContext(h, &ctx)) n = diag::unwind(ctx, frames, 40);  // no allocation here
  ResumeThread(h);
  if (n <= 0) return;
  ++g_prof_samples;
  std::vector<uintptr_t> key;
  key.reserve(n);
  for (int i = n - 1; i >= 0; --i) key.push_back(func_of(frames[i], i > 0));
  std::vector<uintptr_t> seen;
  for (int i = 0; i < n; ++i) {
    const uintptr_t f = key[n - 1 - i];
    if (std::find(seen.begin(), seen.end(), f) != seen.end()) continue;
    seen.push_back(f);
    Cnt& c = g_prof[f];
    ++c.incl;
    if (i == 0) ++c.self;
  }
  ++g_prof_stacks[std::move(key)];
}
void prof_report() {
  const uint64_t frames = g_t2_frames.exchange(0);
  const double ms = g_t2_ms.exchange(0);
  if (!g_prof_samples) return;
  RB_LOG("[netp] task 2 profile: %llu frames, avg %.2f ms in task 2, %llu samples:", (unsigned long long)frames,
         frames ? ms / frames : 0.0, (unsigned long long)g_prof_samples);
  std::vector<std::pair<uintptr_t, Cnt>> v(g_prof.begin(), g_prof.end());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.incl > b.second.incl; });
  for (size_t i = 0; i < v.size() && i < 30; ++i)
    RB_LOG("[netp]   incl %5.1f%%  self %5.1f%%  %s", 100.0 * v[i].second.incl / g_prof_samples,
           100.0 * v[i].second.self / g_prof_samples, addr_str(v[i].first).c_str());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.self > b.second.self; });
  RB_LOG("[netp]   by self time:");
  for (size_t i = 0; i < v.size() && i < 12; ++i)
    RB_LOG("[netp]   self %5.1f%%  %s", 100.0 * v[i].second.self / g_prof_samples, addr_str(v[i].first).c_str());
  std::vector<std::pair<const std::vector<uintptr_t>*, uint64_t>> st;
  for (const auto& [k, c] : g_prof_stacks) st.push_back({&k, c});
  std::sort(st.begin(), st.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  RB_LOG("[netp]   top stacks (outermost first):");
  for (size_t i = 0; i < st.size() && i < 8; ++i) {
    std::string line;
    for (uintptr_t f : *st[i].first) line += " " + addr_str(f);
    RB_LOG("[netp]   %5.1f%% |%s", 100.0 * st[i].second / g_prof_samples, line.c_str());
  }
  g_prof.clear();
  g_prof_stacks.clear();
  g_prof_samples = 0;
}

// ---- watched objects: which dwords change ----
struct Watched {
  const char* name;
  size_t want;
  uintptr_t base = 0;
  size_t size = 0;
  std::vector<uint32_t> prev, cur, changes, plus1;
  uint64_t polls = 0;
};
Watched g_objs[] = {{"online object *(+0x5da94d8)", 0x34000},
                    {"online device system *(+0x5e09500)", 0x3000},
                    {"online session *(*(+0x5e09500)+0x2dd0)", 0x1000}};
uintptr_t obj_base(int i) {
  switch (i) {
    case 0: return ptr_at(mem::rva(kRvaOnlineObj));
    case 1: return ptr_at(mem::rva(kRvaNetDevSys));
    default: {
      const uintptr_t sys = ptr_at(mem::rva(kRvaNetDevSys));
      return sys ? ptr_at(sys + kOffSession) : 0;
    }
  }
}
void poll_obj(Watched& w, int i) {
  const uintptr_t b = obj_base(i);
  if (b != w.base) {
    if (w.base && w.polls) RB_LOG("[netp] %s moved 0x%llx -> 0x%llx (counters reset)", w.name,
                                  (unsigned long long)w.base, (unsigned long long)b);
    w.base = b;
    w.size = b ? readable_span(b, w.want) : 0;
    w.prev.assign(w.size / 4, 0);
    w.cur.assign(w.size / 4, 0);
    w.changes.assign(w.size / 4, 0);
    w.plus1.assign(w.size / 4, 0);
    w.polls = 0;
    if (b) {
      RB_LOG("[netp] %s at 0x%llx (0x%zx bytes readable): %s", w.name, (unsigned long long)b, w.size,
             location(b).c_str());
      if (!safe_copy(w.prev.data(), b, w.size)) w.size = 0;
    }
    return;
  }
  if (!w.size || !safe_copy(w.cur.data(), b, w.size)) return;
  ++w.polls;
  const size_t n = w.size / 4;
  for (size_t k = 0; k < n; ++k) {
    if (w.cur[k] == w.prev[k]) continue;
    ++w.changes[k];
    if (w.cur[k] == w.prev[k] + 1) ++w.plus1[k];
  }
  w.prev.swap(w.cur);
}
void report_obj(Watched& w) {
  if (!w.size || !w.polls) return;
  struct Hit {
    size_t k;
    uint32_t c;
  };
  std::vector<Hit> hits;
  for (size_t k = 0; k < w.changes.size(); ++k)
    if (w.changes[k]) hits.push_back({k, w.changes[k]});
  RB_LOG("[netp] %s: %zu of %zu dwords changed over %llu polls (~1 per frame)%s", w.name, hits.size(),
         w.changes.size(), (unsigned long long)w.polls, hits.empty() ? "" : "; most changed first:");
  std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.c != b.c ? a.c > b.c : a.k < b.k; });
  for (size_t i = 0; i < hits.size() && i < 48; ++i) {
    const size_t k = hits[i].k;
    RB_LOG("[netp]   +0x%05zx  changed %u  (+1: %u)  now 0x%08x", k * 4, hits[i].c, w.plus1[k], w.prev[k]);
  }
  std::fill(w.changes.begin(), w.changes.end(), 0);
  std::fill(w.plus1.begin(), w.plus1.end(), 0);
  w.polls = 0;
}

// Values that change rarely: logged on change (watcher thread).
struct Rare {
  uintptr_t online = 0, devsys = 0, session = 0, battle = 0;
  int32_t count = 0;
  uint32_t flags = 0, dev_ids = 0;
  int32_t dev[2] = {}, delay[2] = {}, control[2] = {};
  bool s[10] = {};
} g_rare;
void poll_rare() {
  Rare& r = g_rare;
  track("online object *(+0x5da94d8)", r.online, ptr_at(mem::rva(kRvaOnlineObj)), r.s[0]);
  const uintptr_t sys = ptr_at(mem::rva(kRvaNetDevSys));
  track("online device system *(+0x5e09500)", r.devsys, sys, r.s[1]);
  const uintptr_t sess = sys ? ptr_at(sys + kOffSession) : 0;
  track("online session", r.session, sess, r.s[2]);
  int32_t cnt = 0;
  uint32_t ids = 0;
  if (sess && rd(sess + kOffSessCount, cnt))
    for (int i = 0; i < 2 && i < cnt; ++i) {
      uint8_t d = 0;
      if (rd(sess + kOffSessEntries + i * 0xc + 5, d)) ids |= static_cast<uint32_t>(d) << (8 * i);
    }
  track("online session remote count", r.count, cnt, r.s[3]);
  track("online session remote devices (byte per entry)", r.dev_ids, ids, r.s[4]);
  const uintptr_t bo = ptr_at(mem::rva(kRvaBattleObj));
  track("battle object *(+0x5e63390)", r.battle, bo, r.s[5]);
  uint8_t f5 = 0, f6 = 0;
  const uint32_t flags = bo && rd(bo + 0x47e5, f5) && rd(bo + 0x47e6, f6) ? (f5 | (f6 << 8)) : 0xffffffffu;
  track("battle object online flags +0x47e5 | +0x47e6 << 8", r.flags, flags, r.s[6]);
  for (int p = 0; p < 2; ++p) {
    char n[64];
    sprintf_s(n, "P%d device / delay / control", p + 1);
    const int32_t d = g_pl[p].device.load(), dl = g_pl[p].delay.load(), c = g_pl[p].control.load();
    const uint64_t packed = (static_cast<uint64_t>(static_cast<uint32_t>(d)) << 32) |
                            (static_cast<uint64_t>(dl & 0xffff) << 16) | static_cast<uint64_t>(c & 0xffff);
    static uint64_t last[2];
    static bool seen[2];
    if (d == -2) continue;  // no input read yet
    if (!seen[p] || last[p] != packed) {
      if (g_changes < kMaxChanges) {
        ++g_changes;
        RB_LOG("[netp] %s: %d / %d / %d", n, d, dl, c);
      }
      last[p] = packed;
      seen[p] = true;
    }
  }
}

// One-time write watch (hardware data breakpoints, writes only), 20 s into an online match: the present bytes of the
// session's input ring (S + 0x854 + (frame & 0x3f + slot*0x40) * 0xc) for frames 10 and 11 (mod 64) of both player
// slots. The ring wraps every 64 frames, so 4 s cover ~4 arrivals and consumptions per slot: who writes the remote
// inputs (the receive path) and who clears them, with call stacks. Also logs the session's vtable and the entries
// +0x408 (per-frame session update, runs pad_sync) and +0x430 (input delay).
DWORD WINAPI input_watch(LPVOID) {
  const uintptr_t sys = ptr_at(mem::rva(kRvaNetDevSys));
  const uintptr_t sess = sys ? ptr_at(sys + kOffSession) : 0;
  if (!sess) return 0;
  const uintptr_t vt = ptr_at(sess);
  RB_LOG("[netp] session 0x%llx vtable %s: +0x408 -> %s, +0x430 -> %s, +0x400 -> %s", (unsigned long long)sess,
         addr_str(vt).c_str(), addr_str(ptr_at(vt + 0x408)).c_str(), addr_str(ptr_at(vt + 0x430)).c_str(),
         addr_str(ptr_at(vt + 0x400)).c_str());
  uint32_t index = 0, delay = 0;
  rd(sess + 0xe50, index);
  rd(sess + 0xe58, delay);
  RB_LOG("[netp] session index %u, +0xe58 (delay) %u, players:", index, delay & 0xff);
  for (int i = 0; i < 2; ++i) {
    uint32_t id = 0;
    uint8_t d = 0;
    rd(sess + kOffSessEntries + i * 0xc, id);
    rd(sess + kOffSessEntries + i * 0xc + 5, d);
    RB_LOG("[netp]   entry %d: id 0x%x device %u", i, id, d);
  }
  uintptr_t a[4];
  int n = 0;
  for (int slot = 0; slot < 2; ++slot)
    for (int f = 10; f < 12; ++f) a[n++] = sess + 0x854 + (static_cast<uintptr_t>(f) + slot * 0x40) * 0xc;
  databp::watch_writes(a, 4, 1, "session input ring present bytes: slot 0 frames 10/11, slot 1 frames 10/11", 4000);
  rd(sess + 0xe50, index);
  RB_LOG("[netp] input ring watch done (index now %u)", index);
  return 0;
}

// ---- shadow mode: the remote input messages against what rollback would do (docs/notes/10-netplay-design.md) ----
// Read-only hook on the receive handler +0x21bbed0(S, msg) (09-netcode.md, run 4): the original always runs; before
// it, a message of an input type (0x39/0x3a/0x3e/0x3f, same session counter) is recorded: frames F, F-1, F-2, each
// with its flag (0 = input, 1 = operations on the previous input) and the index it arrived at. After each frame
// (frame_end), the remote input pad_sync delivered for the frame it consumed (remote device +0xc0) completes the
// record. Then for a remote input delay d = 1..4 (instead of the game's D = S+0x168c; each remote input would come
// D - d frames later) the stats rollback would have had: frames simulated on a prediction, rollback depth, and
// mispredictions (prediction = the newest remote input already arrived at that point).
constexpr uintptr_t kRvaRecvInput = 0x21bbed0;
constexpr uint8_t kRecvPrologue[] = {0x41, 0x55, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0xF1,
                                     0x4C, 0x8B, 0xEA, 0x48, 0x8D, 0x0D, 0x82, 0x73, 0x58, 0x06};
using Recv_t = void(__fastcall*)(uintptr_t sess, uintptr_t msg);
Recv_t g_orig_recv = nullptr;
bool g_shadow_on = true;
bool g_forward_on = false;  // net_rollback: input messages go to net_online too
struct Msg {
  uint16_t type = 0;
  uint32_t id = 0, frame = 0;
  uint8_t counter = 0, want_counter = 0;
  uint8_t flag[3] = {};
  uint32_t in[3] = {};
  uint8_t ops[3][4] = {};
  uint32_t index = 0;
  uint8_t delay = 0;
};
bool read_msg(uintptr_t S, uintptr_t m, Msg& o) {
  __try {
    const uintptr_t a = *reinterpret_cast<const uintptr_t*>(S + 0x7f0);
    const uintptr_t b = *reinterpret_cast<const uintptr_t*>(a);
    if (b == *reinterpret_cast<const uintptr_t*>(S + 0x800)) return false;
    const uintptr_t c = *reinterpret_cast<const uintptr_t*>(b + 0x10);
    const uintptr_t d = *reinterpret_cast<const uintptr_t*>(c + 0x10);
    o.type = *reinterpret_cast<const uint16_t*>(*reinterpret_cast<const uintptr_t*>(d));
    o.id = *reinterpret_cast<const uint32_t*>(m + 0x8);
    o.frame = *reinterpret_cast<const uint32_t*>(m + 0x18);
    o.counter = *reinterpret_cast<const uint8_t*>(m + 0x1c);
    for (int k = 0; k < 3; ++k) {
      o.flag[k] = *reinterpret_cast<const uint8_t*>(m + 0x20 + k * 0xc);
      o.in[k] = *reinterpret_cast<const uint32_t*>(m + 0x24 + k * 0xc);
      for (int j = 0; j < 4; ++j) o.ops[k][j] = *reinterpret_cast<const uint8_t*>(m + 0x28 + k * 0xc + j);
    }
    o.index = *reinterpret_cast<const uint32_t*>(S + 0xe50);
    o.want_counter = *reinterpret_cast<const uint8_t*>(S + 0xe59);
    o.delay = *reinterpret_cast<const uint8_t*>(S + 0x168c);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
struct ShFrame {
  uint32_t frame = UINT32_MAX;
  uint32_t arr_index = 0;  // index when its first entry arrived
  uint8_t kind = 0;        // flag of that entry
  bool consumed = false;
  uint32_t actual = 0;  // what pad_sync delivered for it
  uint8_t ops[4] = {0xff, 0xff, 0xff, 0xff};  // flag 1: bit toggles on the previous input
  uint32_t raw = 0;     // flag 0: the input
};
// Operation code -> the input bit it toggles (the table at +0x48f6550: 18 one-bit toggles, 09-netcode.md).
constexpr uint32_t kOpBit[18] = {0x1,    0x2,    0x4,     0x8,     0x40,    0x80,    0x100,   0x200,    0x1000,
                                 0x2000, 0x4000, 0x8000,  0x10000, 0x20000, 0x40000, 0x80000, 0x100000, 0x200000};
// The input of frame f decoded from the messages alone: flag 0 = its input, flag 1 = frame f-1's decoded input
// with the toggles. False if the chain back to a flag-0 entry or a consumed frame isn't there.
bool decode(uint32_t f, uint32_t& out, int depth = 0);
constexpr uint32_t kShN = 512;
ShFrame g_sh[kShN];
std::mutex g_sh_m;
uint32_t g_remote_id = UINT32_MAX;
uint32_t g_last_index = UINT32_MAX;
struct ShStats {
  uint64_t msgs = 0, other_type = 0, bad_counter = 0, entries = 0, new_frames = 0, flag1 = 0, late = 0;
  int64_t lead_sum = 0;
  int lead_min = INT32_MAX, lead_max = INT32_MIN;
  uint64_t consumed = 0, no_arrival = 0;
  uint64_t dec_ok = 0, dec_bad = 0, dec_none = 0;
  uint64_t pred[5] = {}, mis[5] = {}, depth_sum[5] = {}, unknown[5] = {};
  int depth_max[5] = {};
  uint8_t delay = 0;
} g_shs;
int g_raw_logged = 0;

void __fastcall hook_recv(uintptr_t S, uintptr_t m) {
  if (g_forward_on) {
    // Before the game sees it: it drops the late frames (those under its index), rollback needs them.
    Msg o;
    if (read_msg(S, m, o) && (o.type == 0x39 || o.type == 0x3a || o.type == 0x3e || o.type == 0x3f) &&
        o.counter == o.want_counter)
      net_online::on_msg(o.id, o.frame, o.flag, o.in, o.ops);
  }
  if (g_shadow_on && g_online.load(std::memory_order_relaxed)) {
    Msg o;
    if (read_msg(S, m, o)) {
      std::lock_guard lock(g_sh_m);
      ShStats& st = g_shs;
      ++st.msgs;
      const bool input_type = o.type == 0x39 || o.type == 0x3a || o.type == 0x3e || o.type == 0x3f;
      if (!input_type) {
        ++st.other_type;
      } else if (o.counter != o.want_counter) {
        ++st.bad_counter;
      } else {
        g_remote_id = o.id;
        st.delay = o.delay;
        if (g_raw_logged < 40) {
          ++g_raw_logged;
          RB_LOG("[shadow] msg type 0x%x id %u frame %u (index %u, delay %u): [%u] %x ops %02x%02x%02x%02x, [%u] %x ops "
                 "%02x%02x%02x%02x, [%u] %x ops %02x%02x%02x%02x",
                 o.type, o.id, o.frame, o.index, o.delay, o.flag[0], o.in[0], o.ops[0][0], o.ops[0][1], o.ops[0][2],
                 o.ops[0][3], o.flag[1], o.in[1], o.ops[1][0], o.ops[1][1], o.ops[1][2], o.ops[1][3], o.flag[2], o.in[2],
                 o.ops[2][0], o.ops[2][1], o.ops[2][2], o.ops[2][3]);
        }
        for (uint32_t k = 0; k < 3 && k <= o.frame; ++k) {
          const uint32_t f = o.frame - k;
          ++st.entries;
          ShFrame& r = g_sh[f % kShN];
          if (r.frame == f) continue;
          r = ShFrame{};
          r.frame = f;
          r.arr_index = o.index;
          r.kind = o.flag[k];
          r.raw = o.in[k];
          for (int j = 0; j < 4; ++j) r.ops[j] = o.ops[k][j];
          ++st.new_frames;
          if (o.flag[k]) ++st.flag1;
          const int lead = static_cast<int>(f) - static_cast<int>(o.index);
          st.lead_sum += lead;
          st.lead_min = std::min(st.lead_min, lead);
          st.lead_max = std::max(st.lead_max, lead);
          if (lead < 0) ++st.late;
        }
      }
    }
  }
  g_orig_recv(S, m);
}

// After a frame: pad_sync consumed index - 1 (if the index moved); record what it delivered and score it.
void shadow_frame() {
  const uintptr_t sys = ptr_at(mem::rva(kRvaNetDevSys));
  const uintptr_t S = sys ? ptr_at(sys + kOffSession) : 0;
  if (!S) return;
  uint32_t index = 0;
  int32_t count = 0;
  if (!rd(S + 0xe50, index) || !rd(S + kOffSessCount, count)) return;
  std::lock_guard lock(g_sh_m);
  const uint32_t last = g_last_index;
  g_last_index = index;
  if (last == UINT32_MAX || index != last + 1 || g_remote_id == UINT32_MAX) return;
  int slot = -1;
  for (int i = 0; i < 2 && i < count; ++i) {
    uint32_t id = 0;
    if (rd(S + kOffSessEntries + i * 0xc, id) && id == g_remote_id) slot = i;
  }
  uint32_t actual = 0;
  if (slot < 0 || !rd(sys + kOffRemoteDevs + slot * 0xf0 + 0xc0, actual)) return;
  const uint32_t c = index - 1;
  ShStats& st = g_shs;
  ShFrame& r = g_sh[c % kShN];
  ++st.consumed;
  if (r.frame != c) {
    ++st.no_arrival;
    r = ShFrame{};
    r.frame = c;
    r.arr_index = c;  // unknown: treat as just in time
    r.kind = 0xfe;    // no message: not decodable
  }
  // The decoder against what pad_sync delivered (before this frame counts as consumed).
  {
    uint32_t dv = 0;
    if (decode(c, dv))
      ++(dv == actual ? st.dec_ok : st.dec_bad);
    else
      ++st.dec_none;
  }
  r.consumed = true;
  r.actual = actual;
  const int D = st.delay;
  for (int d = 1; d <= 4; ++d) {
    const int shift = D > d ? D - d : 0;
    const int arrive = static_cast<int>(r.arr_index) + shift;  // index the input would arrive at with delay d
    if (arrive <= static_cast<int>(c)) continue;                // in time: no prediction
    ++st.pred[d];
    const int depth = arrive - static_cast<int>(c);
    st.depth_sum[d] += depth;
    st.depth_max[d] = std::max(st.depth_max[d], depth);
    // Prediction: the newest remote input that had arrived by index c.
    bool found = false;
    uint32_t p = 0;
    for (uint32_t g = c; g-- > 0 && c - g <= 64;) {
      const ShFrame& q = g_sh[g % kShN];
      if (q.frame != g || !q.consumed) break;
      if (static_cast<int>(q.arr_index) + shift <= static_cast<int>(c)) {
        p = q.actual;
        found = true;
        break;
      }
    }
    if (!found)
      ++st.unknown[d];
    else if (p != actual)
      ++st.mis[d];
  }
}

bool decode(uint32_t f, uint32_t& out, int depth) {
  const ShFrame& r = g_sh[f % kShN];
  if (r.frame != f || depth > 64) return false;
  if (r.kind == 0) {
    out = r.raw;
    return true;
  }
  if (r.kind != 1 || f == 0) return false;
  uint32_t prev = 0;
  const ShFrame& q = g_sh[(f - 1) % kShN];
  if (q.frame == f - 1 && q.consumed)
    prev = q.actual;
  else if (!decode(f - 1, prev, depth + 1))
    return false;
  for (uint8_t op : r.ops)
    if (op < 18) prev ^= kOpBit[op];
  out = prev;
  return true;
}

void shadow_report() {
  std::lock_guard lock(g_sh_m);
  ShStats& st = g_shs;
  if (!st.msgs && !st.consumed) return;
  RB_LOG("[shadow] %llu messages (%llu other types, %llu other session), %llu entries, %llu new frames (%llu with flag 1), "
         "lead (frame - index at arrival) min %d avg %.1f max %d, %llu late | game delay %u | %llu frames consumed, "
         "%llu with no arrival seen",
         (unsigned long long)st.msgs, (unsigned long long)st.other_type, (unsigned long long)st.bad_counter,
         (unsigned long long)st.entries, (unsigned long long)st.new_frames, (unsigned long long)st.flag1,
         st.lead_min == INT32_MAX ? 0 : st.lead_min, st.new_frames ? double(st.lead_sum) / st.new_frames : 0.0,
         st.lead_max == INT32_MIN ? 0 : st.lead_max, (unsigned long long)st.late, st.delay,
         (unsigned long long)st.consumed, (unsigned long long)st.no_arrival);
  RB_LOG("[shadow]   decoder (messages only) vs delivered: %llu match, %llu differ, %llu not decodable",
         (unsigned long long)st.dec_ok, (unsigned long long)st.dec_bad, (unsigned long long)st.dec_none);
  for (int d = 1; d <= 4; ++d)
    RB_LOG("[shadow]   with delay %d: %llu frames predicted (%.1f%%), depth avg %.2f max %d, %llu mispredicted "
           "(%.1f%% of frames), %llu with no prediction",
           d, (unsigned long long)st.pred[d], st.consumed ? 100.0 * st.pred[d] / st.consumed : 0.0,
           st.pred[d] ? double(st.depth_sum[d]) / st.pred[d] : 0.0, st.depth_max[d], (unsigned long long)st.mis[d],
           st.consumed ? 100.0 * st.mis[d] / st.consumed : 0.0, (unsigned long long)st.unknown[d]);
  const uint8_t delay = st.delay;
  st = ShStats{};
  st.delay = delay;
}

DWORD WINAPI watcher(LPVOID) {
  // Baseline: a session signal true already in the main menu isn't a usable sign of online play.
  Sleep(5000);
  if (session_remote_count() > 0) {
    g_ignore_session = true;
    RB_LOG("[netp] online session lists %d remote players at startup: that signal is ignored",
           session_remote_count());
  }
  ULONGLONG t_detect = 0, t_report = 0, t_prof = 0;
  int stack_dumps = 0;
  bool watched = false;
  uint64_t sampled25 = UINT64_MAX, sampled60 = UINT64_MAX;
  double t_poll = 0;
  for (;;) {
    Sleep(1);
    check_session();
    const bool on = g_online.load();
    const ULONGLONG now = GetTickCount64();
    const double t = perf::now_ms();
    if (g_log_on && t - t_poll >= 16.0) {
      t_poll = t;
      poll_rare();
      if (on)
        for (int i = 0; i < 3; ++i) poll_obj(g_objs[i], i);
    }
    if (!on || !g_log_on) continue;
    prof_sample();
    if (!t_detect) {
      t_detect = now;
      t_report = now;
      t_prof = now;
      threads::log_all();
    }
    if ((stack_dumps == 0 && now - t_detect >= 10'000) || (stack_dumps == 1 && now - t_detect >= 60'000)) {
      ++stack_dumps;
      RB_LOG("[netp] all threads' stacks (%d of 2):", stack_dumps);
      threads::log_stacks();
    }
    if (now - t_prof >= 10'000) {
      t_prof = now;
      prof_report();
      shadow_report();
    }
    // The write watches once, 20 s in, while both fighters read online devices (a round, not a menu).
    if (!watched && now - t_detect >= 20'000 && g_pl[0].device.load() >= 4 && g_pl[1].device.load() >= 4 &&
        config::get_int(L"debug", L"net_probe_watch", 0)) {
      watched = true;
      if (HANDLE h = CreateThread(nullptr, 0, input_watch, nullptr, 0, nullptr)) CloseHandle(h);
    }
    if (now - t_report >= 30'000) {
      t_report = now;
      for (Watched& w : g_objs) report_obj(w);
    }
    // Stalls: the frame that started at g_t_start hasn't reached the next task 1.
    const double st = g_t_start.load();
    const uint64_t seq = g_frame_seq.load();
    if (st > 0 && g_stall_samples.load() < 300) {
      const double ms = t - st;
      if (ms >= 25.0 && sampled25 != seq) {
        sampled25 = seq;
        g_stalled_frames.fetch_add(1);
        g_stall_samples.fetch_add(1);
        RB_LOG("[netp] frame %llu still running after %.1f ms (flow %d):", (unsigned long long)seq, ms, flow_state());
        sample_stall(ms);
      } else if (ms >= 60.0 && sampled60 != seq) {
        sampled60 = seq;
        g_stall_samples.fetch_add(1);
        sample_stall(ms);
      }
    }
  }
}
}  // namespace

void install() {
  g_log_on = config::get_int(L"debug", L"net_probe", 1) != 0;
  g_shadow_on = g_log_on && config::get_int(L"debug", L"net_shadow", 1) != 0;
  g_forward_on = config::get_int(L"debug", L"net_rollback", 1) != 0;
  if ((g_shadow_on || g_forward_on) && build::supported() &&
      build::prologue_matches(kRvaRecvInput, kRecvPrologue, sizeof kRecvPrologue, "online input receive")) {
    void* target = reinterpret_cast<void*>(mem::rva(kRvaRecvInput));
    const bool ok = MH_CreateHook(target, reinterpret_cast<void*>(hook_recv), reinterpret_cast<void**>(&g_orig_recv)) ==
                        MH_OK &&
                    hooking::enable(target) == MH_OK;
    RB_LOG("[shadow] online input receive hook %s (read-only; shadow scoring %s, messages to rollback %s)",
           ok ? "ok" : "FAILED", g_shadow_on ? "on" : "off (ini net_shadow=0)",
           g_forward_on ? "on" : "off (ini net_rollback=0)");
  }
  if (HANDLE h = CreateThread(nullptr, 0, watcher, nullptr, 0, nullptr)) {
    SetThreadDescription(h, L"rb net_probe");
    CloseHandle(h);
  }
  RB_LOG("[netp] online probe on (read-only; logs once an online match is detected; ini net_probe=0: detection "
         "and the hotkey lockout only)%s",
         g_log_on ? "" : " -- logging OFF");
}

void frame_start() {
  const double t = perf::now_ms();
  g_task1_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  g_t_start.store(t);
  g_frame_seq.fetch_add(1);
  if (!g_online.load(std::memory_order_relaxed) || !g_log_on) {
    g_prev_start = t;
    return;
  }
  const double interval = g_prev_start > 0 ? t - g_prev_start : 0;
  g_prev_start = t;
  if (interval > g_win.max_int) g_win.max_int = interval;
  if (interval > 20.0) ++g_win.over20;
  if (interval > 33.4) ++g_win.over33;
}

void frame_end(uintptr_t app) {
  if (!g_online.load(std::memory_order_relaxed) || !g_log_on || !app) return;
  // While online rollback runs the devices hold predictions: nothing to score.
  if (g_shadow_on && !net_online::active()) shadow_frame();
  int32_t steps = 0;
  uint32_t pa = 0, pr = 0;
  float acc = 0, speed = 0;
  rd(app + kOffSteps, steps);
  rd(app + kOffPauseApplied, pa);
  rd(app + kOffPauseReq, pr);
  rd(app + kOffAcc, acc);
  rd(app + kOffSpeed, speed);
  Window& w = g_win;
  ++w.frames;
  w.steps += steps > 0 ? steps : 0;
  ++w.hist[steps <= 0 ? 0 : steps >= 3 ? 3 : steps];
  const double ms = perf::now_ms() - g_t_start.load();  // this frame's update so far
  static double s_last_start = 0;
  const double start = g_t_start.load();
  const double frame_int = s_last_start > 0 ? start - s_last_start : 0;
  s_last_start = start;
  if ((steps != 1 || frame_int > 25.0) && g_frame_lines < kMaxFrameLines) {
    ++g_frame_lines;
    RB_LOG("[netp] f%llu %+6.1f ms since last, update %.1f ms | steps %d speed %.3f acc %.3f pause 0x%x/0x%x | "
           "ring P1 %d P2 %d | final P1 %x P2 %x | flow %d",
           (unsigned long long)g_frame_seq.load(), frame_int, ms, steps, speed, acc, pa, pr, g_pl[0].ring_idx.load(),
           g_pl[1].ring_idx.load(), g_pl[0].final_in.load() & 0xffff, g_pl[1].final_in.load() & 0xffff, flow_state());
  }
  const ULONGLONG now = GetTickCount64();
  if (!g_win_t) g_win_t = now;
  if (now - g_win_t >= 10'000) {
    const double secs = (now - g_win_t) / 1000.0;
    RB_LOG("[netp] %.1f s: %llu frames, %llu steps | steps/frame 0:%llu 1:%llu 2:%llu 3+:%llu | intervals >20 ms "
           "%llu, >33 ms %llu, max %.1f ms | stalled frames sampled %llu | P1 delay %d dev %d, P2 delay %d dev %d",
           secs, (unsigned long long)w.frames, (unsigned long long)w.steps, (unsigned long long)w.hist[0],
           (unsigned long long)w.hist[1], (unsigned long long)w.hist[2], (unsigned long long)w.hist[3],
           (unsigned long long)w.over20, (unsigned long long)w.over33, w.max_int,
           (unsigned long long)g_stalled_frames.load(), g_pl[0].delay.load(), g_pl[0].device.load(),
           g_pl[1].delay.load(), g_pl[1].device.load());
    w = Window{};
    g_win_t = now;
  }
}

void input_read(int player, uintptr_t fighter) {
  if (player < 0 || player > 1) return;
  g_input_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  if (!fighter) return;
  int32_t control = -1;
  uint16_t delay = 0, idx = 0, fin = 0;
  rd(fighter + kOffControl, control);
  rd(fighter + kOffDelay, delay);
  rd(fighter + kOffRingIdx, idx);
  rd(fighter + kOffFinal, fin);
  const uintptr_t sys = ptr_at(mem::rva(kRvaInputSys));
  int8_t dev = -1;
  if (sys) rd(sys + static_cast<uintptr_t>(player), dev);
  PlayerSeen& p = g_pl[player];
  p.control.store(control, std::memory_order_relaxed);
  p.delay.store(delay, std::memory_order_relaxed);
  p.device.store(dev, std::memory_order_relaxed);
  p.ring_idx.store(idx, std::memory_order_relaxed);
  p.final_in.store(fin, std::memory_order_relaxed);
  if (g_online.load(std::memory_order_relaxed) || control != 1) return;
  char why[96];
  if (delay != 0) {
    sprintf_s(why, "P%d has input delay %u", player + 1, delay);
    set_online(why);
  } else if (dev >= 4) {
    sprintf_s(why, "P%d reads remote device %d", player + 1, dev);
    set_online(why);
  }
}

namespace {
thread_local double t_t2_start = 0;
}
void task2_begin() {
  static const bool prof = config::get_int(L"debug", L"net_probe_prof", 0) != 0;
  if (!prof || !g_online.load(std::memory_order_relaxed) || !g_log_on) return;
  t_t2_start = perf::now_ms();
  g_t2_tid.store(GetCurrentThreadId());
}
void task2_end() {
  if (!t_t2_start) return;
  g_t2_tid.store(0);
  g_t2_frames.fetch_add(1);
  g_t2_ms.store(g_t2_ms.load() + (perf::now_ms() - t_t2_start));
  t_t2_start = 0;
}

bool online() { return g_online.load(std::memory_order_relaxed); }

bool refuse(const char* what) {
  if (!online()) return false;
  RB_LOG("[netp] %s refused: online match (%s)", what, g_reason);
  return true;
}
}  // namespace rb::net_probe
