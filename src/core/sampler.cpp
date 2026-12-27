#include "core/sampler.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/config.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::sampler {
namespace {
constexpr int kFrames = 48;

std::atomic<DWORD> g_target{0};  // thread id being sampled, 0 = none
std::atomic<bool> g_started{false};
std::mutex g_m;  // the tables below (sampler thread vs report)

struct Count {
  uint64_t incl = 0, self = 0;
};
std::unordered_map<uintptr_t, Count> g_counts;  // function entry (absolute) -> counts
uint64_t g_samples = 0;
// Whole stacks, outermost function first (since the start): written to pbh_rollback\rerun_profile.txt in the
// "folded" format (frame;frame;frame count) at every report.
std::map<std::vector<uintptr_t>, uint64_t> g_stacks;
double g_inside_ms = 0;  // wall time between begin() and end()
thread_local LARGE_INTEGER t_begin{};
thread_local int t_depth = 0;  // begin/end nest (a whole rollback, its re-run frames inside)
LARGE_INTEGER g_freq{};

int enabled() {
  static const int on = config::get_int(L"debug", L"rerun_profile", 0);
  return on;
}

// Entry of the function containing `addr` (a return address points after the call: look up addr - 1).
uintptr_t func_of(uintptr_t addr, bool ret) {
  const DWORD64 a = ret ? addr - 1 : addr;
  DWORD64 image = 0;
  PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(a, &image, nullptr);
  if (!fn) return addr;  // no unwind data: keep the address itself
  // Chained entries (UNW_FLAG_CHAININFO) describe a part of a larger function: follow to the primary one.
  for (int i = 0; i < 8; ++i) {
    const auto* ui = reinterpret_cast<const uint8_t*>(image + fn->UnwindData);
    if (!((ui[0] >> 3) & 0x4)) break;  // flags in the top 5 bits of byte 0; 4 = UNW_FLAG_CHAININFO
    const uint8_t codes = ui[2];
    const auto* chained = reinterpret_cast<const RUNTIME_FUNCTION*>(ui + 4 + ((codes + 1) & ~1) * 2);
    fn = const_cast<PRUNTIME_FUNCTION>(chained);
  }
  return static_cast<uintptr_t>(image + fn->BeginAddress);
}

DWORD WINAPI sampler_thread(void*) {
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer) RB_LOG("[prof] no high-resolution timer: sampling every ~1 ms");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  DWORD open_id = 0;
  HANDLE h = nullptr;
  uintptr_t frames[kFrames];
  std::vector<uintptr_t> funcs;
  funcs.reserve(kFrames);
  for (;;) {
    if (timer) {
      LARGE_INTEGER due;
      due.QuadPart = -2500;  // 0.25 ms
      SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
      WaitForSingleObject(timer, INFINITE);
    } else {
      Sleep(1);
    }
    const DWORD id = g_target.load();
    if (!id) continue;
    if (id != open_id) {
      if (h) CloseHandle(h);
      h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
      open_id = id;
    }
    if (!h) continue;
    int n = 0;
    // Nothing allocated and no locks taken while the thread is suspended.
    if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    const bool still = g_target.load() == id;
    if (still && GetThreadContext(h, &ctx)) n = diag::unwind(ctx, frames, kFrames);
    ResumeThread(h);
    if (n <= 0) continue;
    funcs.clear();
    for (int i = 0; i < n; ++i) {
      const uintptr_t f = func_of(frames[i], i > 0);
      if (std::find(funcs.begin(), funcs.end(), f) == funcs.end()) funcs.push_back(f);
    }
    std::lock_guard lock(g_m);
    ++g_samples;
    std::vector<uintptr_t> key;
    key.reserve(n);
    for (int i = n - 1; i >= 0; --i) key.push_back(func_of(frames[i], i > 0));
    ++g_stacks[std::move(key)];
    for (size_t i = 0; i < funcs.size(); ++i) {
      Count& c = g_counts[funcs[i]];
      ++c.incl;
      if (i == 0) ++c.self;
    }
  }
}

const char* name_of(uintptr_t a, char* buf, size_t cap) {
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(a), &mod) && mod) {
    char path[MAX_PATH];
    GetModuleFileNameA(mod, path, MAX_PATH);
    const char* base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    if (reinterpret_cast<uintptr_t>(mod) == mem::image_base())
      sprintf_s(buf, cap, "+0x%llx", (unsigned long long)(a - mem::image_base()));
    else
      sprintf_s(buf, cap, "%s+0x%llx", base, (unsigned long long)(a - reinterpret_cast<uintptr_t>(mod)));
  } else {
    sprintf_s(buf, cap, "%llx", (unsigned long long)a);
  }
  return buf;
}

void write_stacks() {
  std::map<std::vector<uintptr_t>, uint64_t> copy;
  {
    std::lock_guard lock(g_m);
    copy = g_stacks;
  }
  FILE* f = nullptr;
  if (_wfopen_s(&f, (config::data_dir() / L"rerun_profile.txt").c_str(), L"w") || !f) return;
  char buf[160];
  for (const auto& [k, c] : copy) {
    for (size_t i = 0; i < k.size(); ++i) fprintf(f, "%s%s", i ? ";" : "", name_of(k[i], buf, sizeof(buf)));
    fprintf(f, " %llu\n", (unsigned long long)c);
  }
  fclose(f);
}
}  // namespace

void begin() {
  if (!enabled()) return;
  if (!g_started.exchange(true)) {
    QueryPerformanceFrequency(&g_freq);
    if (HANDLE t = CreateThread(nullptr, 0, sampler_thread, nullptr, 0, nullptr)) CloseHandle(t);
  }
  if (t_depth++) return;
  QueryPerformanceCounter(&t_begin);
  g_target = GetCurrentThreadId();
}

void end() {
  if (!enabled() || t_depth <= 0 || --t_depth) return;
  g_target = 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  std::lock_guard lock(g_m);
  g_inside_ms += static_cast<double>(now.QuadPart - t_begin.QuadPart) * 1000.0 / g_freq.QuadPart;
}

void report() {
  std::vector<std::pair<uintptr_t, Count>> v;
  uint64_t samples = 0;
  double ms = 0;
  {
    std::lock_guard lock(g_m);
    if (!g_samples) return;
    v.assign(g_counts.begin(), g_counts.end());
    samples = g_samples;
    ms = g_inside_ms;
    g_counts.clear();
    g_samples = 0;
    g_inside_ms = 0;
  }
  write_stacks();
  RB_LOG("[prof] re-run frames: %llu samples over %.0f ms; function: %% of samples with it on the stack (incl) / innermost (self)",
         (unsigned long long)samples, ms);
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.incl > b.second.incl; });
  char buf[160];
  for (size_t i = 0; i < v.size() && i < 40; ++i)
    RB_LOG("[prof]   incl %5.1f%%  self %5.1f%%  %s", 100.0 * v[i].second.incl / samples, 100.0 * v[i].second.self / samples,
           name_of(v[i].first, buf, sizeof(buf)));
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.self > b.second.self; });
  RB_LOG("[prof] top by self:");
  for (size_t i = 0; i < v.size() && i < 20; ++i)
    RB_LOG("[prof]   self %5.1f%%  incl %5.1f%%  %s", 100.0 * v[i].second.self / samples, 100.0 * v[i].second.incl / samples,
           name_of(v[i].first, buf, sizeof(buf)));
}
}  // namespace rb::sampler
