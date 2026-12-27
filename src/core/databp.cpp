#include "core/databp.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>

#include "core/coll_world.h"
#include "core/diagnostics.h"
#include "core/log.h"

namespace rb::databp {
namespace {
constexpr int kMaxSites = 64;
constexpr int kFrames = 10;

struct Site {
  std::atomic<uintptr_t> pc{0};
  std::atomic<uint32_t> hits{0};
  DWORD thread = 0;
  uintptr_t frames[kFrames] = {};
};
Site g_sites[kMaxSites];
std::atomic<bool> g_armed{false};
std::atomic<bool> g_busy{false};  // one trace/watch at a time: they share DR0..DR3 and the tables
std::atomic<uint32_t> g_overflow{0};

// Write watch (watch_writes): up to 4 addresses in DR0..DR3. Every write that changes the watched
// value is kept in a timeline (value after the write, sync-test phase, thread, pc).
struct Ev {
  ULONGLONG tick;
  uintptr_t pc;
  DWORD thread;
  uint32_t value;
  uint8_t slot;
  char phase;
};
constexpr int kMaxEvents = 4096;
Ev g_ev[kMaxEvents];
std::atomic<int> g_nev{0};
uintptr_t g_waddr[4] = {};
int g_wlen = 4;
int g_wslots = 0;              // 0 = classic trace (DR0 read/write)
uint32_t g_last[4] = {};
std::atomic<uint32_t> g_unchanged{0};

uint32_t read_watched(int slot) {
  const uintptr_t a = g_waddr[slot];
  if (g_wlen == 1) return *reinterpret_cast<volatile uint8_t*>(a);
  if (g_wlen == 2) return *reinterpret_cast<volatile uint16_t*>(a);
  return *reinterpret_cast<volatile uint32_t*>(a);
}

void note_site(const EXCEPTION_POINTERS* ep, uintptr_t pc) {
  for (auto& s : g_sites) {
    uintptr_t cur = s.pc.load();
    if (cur == pc) {
      s.hits.fetch_add(1);
      return;
    }
    if (cur == 0) {
      uintptr_t expected = 0;
      if (s.pc.compare_exchange_strong(expected, pc)) {
        s.thread = GetCurrentThreadId();
        diag::unwind(*ep->ContextRecord, s.frames, kFrames);
        s.hits.fetch_add(1);
        return;
      }
      if (expected == pc) {
        s.hits.fetch_add(1);
        return;
      }
    }
  }
  g_overflow.fetch_add(1);
}

LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
  if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
  const int nslots = g_wslots ? g_wslots : 1;
  const DWORD64 mask = (1ull << nslots) - 1;
  const DWORD64 hit = ep->ContextRecord->Dr6 & mask;
  if (!hit) return EXCEPTION_CONTINUE_SEARCH;  // not ours
  ep->ContextRecord->Dr6 = 0;
  if (!g_armed) ep->ContextRecord->Dr7 &= ~0xFFull;  // window closed: disarm this thread too

  // Data breakpoints trap *after* the access: the PC is the next instruction.
  const uintptr_t pc = ep->ContextRecord->Rip;
  note_site(ep, pc);
  if (g_wslots) {
    for (int k = 0; k < g_wslots; ++k) {
      if (!(hit & (1ull << k))) continue;
      const uint32_t v = read_watched(k);
      if (v == g_last[k]) {
        g_unchanged.fetch_add(1);
        continue;
      }
      g_last[k] = v;
      const int i = g_nev.fetch_add(1);
      if (i < kMaxEvents)
        g_ev[i] = Ev{GetTickCount64(), pc, GetCurrentThreadId(), v, static_cast<uint8_t>(k), coll_world::phase()};
    }
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

void set_all(const uintptr_t* addrs, int n, DWORD64 rwlen, bool enable) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  THREADENTRY32 te{sizeof(te)};
  int done = 0;
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
    HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
    if (!h) continue;
    if (SuspendThread(h) != static_cast<DWORD>(-1)) {
      CONTEXT ctx{};
      ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      if (GetThreadContext(h, &ctx)) {
        DWORD64* dr[4] = {&ctx.Dr0, &ctx.Dr1, &ctx.Dr2, &ctx.Dr3};
        // Lk enable = bit 2k, RWk/LENk = 4 bits at 16 + 4k (rwlen: RW in bits 0-1, LEN in 2-3).
        ctx.Dr7 &= ~0xFFFF00FFull;
        for (int k = 0; k < 4; ++k) *dr[k] = 0;
        if (enable)
          for (int k = 0; k < n; ++k) {
            *dr[k] = addrs[k];
            ctx.Dr7 |= (1ull << (2 * k)) | (rwlen << (16 + 4 * k));
          }
        ctx.Dr6 = 0;
        if (SetThreadContext(h, &ctx)) ++done;
      }
      ResumeThread(h);
    }
    CloseHandle(h);
  }
  CloseHandle(snap);
  RB_LOG("[databp] %s on %d threads", enable ? "armed" : "disarmed", done);
}

void describe(uintptr_t addr, char* out, size_t size) {
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(addr), &mod)) {
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    const char* name = path;
    for (DWORD i = 0; i < n; ++i)
      if (path[i] == '\\') name = path + i + 1;
    sprintf_s(out, size, "%s+0x%llx", name, static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(mod)));
  } else {
    sprintf_s(out, size, "0x%llx", static_cast<unsigned long long>(addr));
  }
}
void log_sites() {
  int n = 0;
  for (auto& s : g_sites) {
    const uintptr_t pc = s.pc.load();
    if (!pc) continue;
    ++n;
    char where[MAX_PATH + 32];
    describe(pc, where, sizeof(where));
    RB_LOG("[databp] site %2d: after %s  hits %u  thread %lu", n, where, s.hits.load(), s.thread);
    for (int i = 1; i < kFrames && s.frames[i]; ++i) {
      describe(s.frames[i], where, sizeof(where));
      RB_LOG("[databp]      #%d %s", i, where);
    }
  }
  RB_LOG("[databp] %d distinct sites%s", n, g_overflow ? " (table full, some sites dropped)" : "");
}

}  // namespace

void trace(uintptr_t addr, const char* label, unsigned ms) {
  static PVOID handler = AddVectoredExceptionHandler(1, veh);
  (void)handler;
  if (g_busy.exchange(true)) {
    RB_LOG("[databp] %s: another trace is running, skipped", label);
    return;
  }
  for (auto& s : g_sites) {
    s.pc = 0;
    s.hits = 0;
  }
  g_overflow = 0;

  RB_LOG("[databp] tracing %s at 0x%llx for %u ms", label, static_cast<unsigned long long>(addr), ms);
  g_wslots = 0;
  g_armed = true;
  set_all(&addr, 1, 0xF, true);  // read/write, 4 bytes
  Sleep(ms);
  g_armed = false;
  set_all(&addr, 0, 0, false);

  log_sites();
  g_busy = false;
}

void watch_writes(const uintptr_t* addrs, int n, int len, const char* label, unsigned ms) {
  static PVOID handler = AddVectoredExceptionHandler(1, veh);
  (void)handler;
  if (n < 1 || n > 4) return;
  if (g_busy.exchange(true)) {
    RB_LOG("[databp] %s: another trace is running, skipped", label);
    return;
  }
  for (auto& s : g_sites) {
    s.pc = 0;
    s.hits = 0;
  }
  g_overflow = 0;
  g_nev = 0;
  g_unchanged = 0;
  g_wlen = len;
  for (int k = 0; k < n; ++k) g_waddr[k] = addrs[k];
  g_wslots = n;
  for (int k = 0; k < n; ++k) g_last[k] = read_watched(k);
  const ULONGLONG t0 = GetTickCount64();
  RB_LOG("[databp] watching writes to %s (%d addresses, %d bytes) for %u ms; start values %x %x", label, n, len, ms,
         g_last[0], n > 1 ? g_last[1] : 0);
  for (int k = 0; k < n; ++k) RB_LOG("[databp]   #%d at 0x%llx", k, static_cast<unsigned long long>(addrs[k]));
  const DWORD64 lenbits = len == 1 ? 0 : len == 2 ? 1 : len == 8 ? 2 : 3;
  g_armed = true;
  set_all(addrs, n, 1 | (lenbits << 2), true);  // RW = 01: writes only
  Sleep(ms);
  g_armed = false;
  set_all(addrs, 0, 0, false);
  const int nev = std::min(g_nev.load(), kMaxEvents);
  RB_LOG("[databp] %d value changes (%u writes that kept the value)%s", g_nev.load(), g_unchanged.load(),
         g_nev.load() > kMaxEvents ? ", timeline truncated" : "");
  for (int i = 0; i < nev; ++i) {
    char where[MAX_PATH + 32];
    describe(g_ev[i].pc, where, sizeof(where));
    RB_LOG("[databp]   t+%7.3f s #%d -> %x  phase %c  thread %lu  after %s", (g_ev[i].tick - t0) / 1000.0, g_ev[i].slot,
           g_ev[i].value, g_ev[i].phase, g_ev[i].thread, where);
  }
  log_sites();
  g_wslots = 0;
  g_busy = false;
}
}  // namespace rb::databp
