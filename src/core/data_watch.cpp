#include "core/data_watch.h"

#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cstdio>
#include <mutex>

#include "core/config.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "core/sync_test.h"

namespace rb::data_watch {
namespace {
struct Slot {
  std::atomic<uintptr_t> addr{0};
  char label[48] = {};
  std::atomic<uint64_t> hits{0};
  std::atomic<Hit> cb{nullptr};
};
Slot g_slot[4];
std::mutex g_m;
std::atomic<uint64_t> g_logged{0};
constexpr uint64_t kMaxLogged = 60000;
PVOID g_veh = nullptr;
int g_enabled = -1, g_min = -1;

uint64_t dr7_for_slots() {
  uint64_t dr7 = 0;
  for (int i = 0; i < 4; ++i) {
    if (!g_slot[i].addr.load()) continue;
    dr7 |= 1ull << (i * 2);                 // local enable
    dr7 |= 1ull << (16 + i * 4);            // R/W = 01: data writes
    dr7 |= 3ull << (18 + i * 4);            // LEN = 11: 4 bytes
  }
  return dr7;
}

// Sets the debug registers of every other thread; run on a helper thread so the caller is covered too.
DWORD WINAPI apply_all(LPVOID) {
  const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
  const uint64_t dr7 = dr7_for_slots();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 te{sizeof(te)};
  int n = 0, failed = 0;
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
    HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
    if (!t) {
      ++failed;
      continue;
    }
    if (SuspendThread(t) != static_cast<DWORD>(-1)) {
      CONTEXT c{};
      c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      if (GetThreadContext(t, &c)) {
        c.Dr0 = g_slot[0].addr.load();
        c.Dr1 = g_slot[1].addr.load();
        c.Dr2 = g_slot[2].addr.load();
        c.Dr3 = g_slot[3].addr.load();
        c.Dr7 = dr7;
        if (SetThreadContext(t, &c)) ++n; else ++failed;
      } else {
        ++failed;
      }
      ResumeThread(t);
    }
    CloseHandle(t);
  }
  CloseHandle(snap);
  RB_LOG("[dwatch] debug registers set on %d threads (%d failed), dr7 %llx", n, failed, (unsigned long long)dr7);
  return 0;
}

void apply() {
  HANDLE h = CreateThread(nullptr, 0, apply_all, nullptr, 0, nullptr);
  if (h) {
    WaitForSingleObject(h, 5000);
    CloseHandle(h);
  }
}

LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
  if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
  CONTEXT* c = ep->ContextRecord;
  const DWORD64 dr6 = c->Dr6;
  if ((dr6 & 0xf) == 0) return EXCEPTION_CONTINUE_SEARCH;
  for (int i = 0; i < 4; ++i) {
    if (!(dr6 & (1ull << i))) continue;
    Slot& s = g_slot[i];
    const uintptr_t a = s.addr.load();
    if (!a) continue;
    s.hits.fetch_add(1);
    if (const Hit cb = s.cb.load()) {
      uintptr_t st[16];
      const int n = diag::unwind(*c, st, 16);
      cb(st, n);
      continue;
    }
    if (g_logged.fetch_add(1) >= kMaxLogged) continue;
    uintptr_t st[10];
    const int n = diag::unwind(*c, st, 10);
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    char buf[400];
    int len = 0;
    for (int k = 0; k < n && len < 360; ++k) {
      if (st[k] >= exe && st[k] < exe + 0x10000000)
        len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%llx", (unsigned long long)(st[k] - exe));
      else
        len += sprintf_s(buf + len, sizeof(buf) - len, " %llx", (unsigned long long)st[k]);
    }
    RB_LOG("[dwatch] %s %llx = %d (thread %lu, %s) |%s", s.label, (unsigned long long)a,
           *reinterpret_cast<const volatile int*>(a), GetCurrentThreadId(),
           sync_test::in_step() ? (GetCurrentThreadId() == sync_test::step_thread() ? "in step" : "in step, other thread")
                                : "between steps",
           buf);
  }
  c->Dr6 = 0;
  return EXCEPTION_CONTINUE_EXECUTION;
}
}  // namespace

bool enabled() {
  if (g_enabled < 0) g_enabled = config::get_int(L"debug", L"data_watch", 0);
  return g_enabled != 0;
}
int min_uses() {
  if (g_min < 0) g_min = config::get_int(L"debug", L"data_watch_min", 100);
  return g_min;
}

bool arm(uintptr_t addr, const char* label) { return arm(addr, label, nullptr); }

bool arm(uintptr_t addr, const char* label, Hit hit) {
  std::lock_guard lock(g_m);
  int free_i = -1;
  for (int i = 0; i < 4; ++i) {
    if (g_slot[i].addr.load() == addr) return false;
    if (free_i < 0 && !g_slot[i].addr.load()) free_i = i;
  }
  if (free_i < 0) return false;
  if (!g_veh) g_veh = AddVectoredExceptionHandler(1, veh);
  strncpy_s(g_slot[free_i].label, label, _TRUNCATE);
  g_slot[free_i].hits = 0;
  g_slot[free_i].cb = hit;
  g_slot[free_i].addr = addr;
  RB_LOG("[dwatch] armed DR%d on %llx (%s), value %d", free_i, (unsigned long long)addr, label,
         *reinterpret_cast<const volatile int*>(addr));
  apply();
  return true;
}

void mark(const char* what) {
  for (auto& s : g_slot) {
    const uintptr_t a = s.addr.load();
    if (a && g_logged.fetch_add(1) < kMaxLogged)
      RB_LOG("[dwatch] --- %s: %s %llx = %d (thread %lu)", what, s.label, (unsigned long long)a,
             *reinterpret_cast<const volatile int*>(a), GetCurrentThreadId());
  }
}

void disarm_all() {
  std::lock_guard lock(g_m);
  bool any = false;
  for (auto& s : g_slot) any |= s.addr.exchange(0) != 0;
  if (any) apply();
}

void disarm(uintptr_t addr) {
  std::lock_guard lock(g_m);
  bool any = false;
  for (auto& s : g_slot) {
    uintptr_t want = addr;
    any |= s.addr.compare_exchange_strong(want, 0);
  }
  if (any) apply();
}

bool is_armed(uintptr_t addr) {
  for (auto& s : g_slot)
    if (s.addr.load() == addr) return true;
  return false;
}

void log_stats() {
  for (int i = 0; i < 4; ++i)
    if (g_slot[i].addr.load())
      RB_LOG("[dwatch] DR%d %llx (%s): %llu writes", i, (unsigned long long)g_slot[i].addr.load(), g_slot[i].label,
             (unsigned long long)g_slot[i].hits.load());
}
}  // namespace rb::data_watch
