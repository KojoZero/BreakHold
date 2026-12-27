#include "core/threads.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/diagnostics.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::threads {
namespace {
using NtQueryInformationThread_t = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kThreadQuerySetWin32StartAddress = 9;

struct Info {
  DWORD id;
  double cpu_s;
  void* start;
  std::string name;
};

std::string module_rva(void* addr) {
  HMODULE mod = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<LPCWSTR>(addr), &mod))
    return "?";
  char path[MAX_PATH];
  const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
  const char* name = path;
  for (DWORD i = 0; i < n; ++i)
    if (path[i] == '\\') name = path + i + 1;
  char buf[MAX_PATH + 32];
  sprintf_s(buf, "%s+0x%llx", name,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod)));
  return buf;
}
}  // namespace

void log_all() {
  auto query = reinterpret_cast<NtQueryInformationThread_t>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));

  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return;

  std::vector<Info> list;
  THREADENTRY32 te{sizeof(te)};
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
    if (!h) continue;

    Info info{te.th32ThreadID, 0, nullptr, {}};
    FILETIME c, e, k, u;
    if (GetThreadTimes(h, &c, &e, &k, &u)) {
      const auto t = [](FILETIME f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
      info.cpu_s = static_cast<double>(t(k) + t(u)) / 1e7;
    }
    if (query) query(h, kThreadQuerySetWin32StartAddress, &info.start, sizeof(info.start), nullptr);
    PWSTR desc = nullptr;
    if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) {
      char name[128];
      WideCharToMultiByte(CP_UTF8, 0, desc, -1, name, sizeof(name), nullptr, nullptr);
      info.name = name;
      LocalFree(desc);
    }
    CloseHandle(h);
    list.push_back(std::move(info));
  }
  CloseHandle(snap);

  std::sort(list.begin(), list.end(), [](const Info& a, const Info& b) { return a.cpu_s > b.cpu_s; });
  RB_LOG("[threads] %zu threads, by CPU time:", list.size());
  for (const auto& t : list)
    RB_LOG("[threads]   %6lu  %8.2fs  %-40s %s", t.id, t.cpu_s, module_rva(t.start).c_str(), t.name.c_str());
}

void log_stacks() {
  constexpr int kMax = 256, kFrames = 24;
  struct Snap {
    DWORD id;
    double cpu_s;
    int n;
    uintptr_t frames[kFrames];
    bool spin;      // stopped in the render mailbox spin lock (FUN_141144390)
    CONTEXT spin_ctx;  // registers in that frame (nonvolatile ones are the function's own)
  };
  static Snap snaps[kMax];  // filled while threads are suspended: no allocation there
  DWORD ids[kMax];
  int nids = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  THREADENTRY32 te{sizeof(te)};
  for (BOOL ok = Thread32First(snap, &te); ok && nids < kMax; ok = Thread32Next(snap, &te))
    if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId())
      ids[nids++] = te.th32ThreadID;
  CloseHandle(snap);
  int ns = 0;
  for (int i = 0; i < nids; ++i) {
    HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, ids[i]);
    if (!h) continue;
    Snap& sn = snaps[ns];
    sn.id = ids[i];
    sn.n = 0;
    sn.spin = false;
    FILETIME c, e, k, u;
    sn.cpu_s = 0;
    if (GetThreadTimes(h, &c, &e, &k, &u)) {
      const auto t = [](FILETIME f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
      sn.cpu_s = static_cast<double>(t(k) + t(u)) / 1e7;
    }
    if (SuspendThread(h) != static_cast<DWORD>(-1)) {
      CONTEXT ctx{};
      ctx.ContextFlags = CONTEXT_FULL;
      if (GetThreadContext(h, &ctx)) {
        sn.n = diag::unwind(ctx, sn.frames, kFrames);
        // The render mailbox spin lock (2026-12-16 freeze under F4): unwind to its frame and keep its registers.
        const uintptr_t lo = mem::rva(0x1144390), hi = mem::rva(0x11444fb);
        CONTEXT c2 = ctx;
        for (int f = 0; f < kFrames && c2.Rip; ++f) {
          if (c2.Rip >= lo && c2.Rip < hi) {
            sn.spin = true;
            sn.spin_ctx = c2;
            break;
          }
          DWORD64 image = 0;
          PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c2.Rip, &image, nullptr);
          if (!fn) {
            c2.Rip = *reinterpret_cast<DWORD64*>(c2.Rsp);
            c2.Rsp += 8;
          } else {
            void* hd = nullptr;
            DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c2.Rip, fn, &c2, &hd, &est, nullptr);
          }
        }
      }
      ResumeThread(h);
    }
    CloseHandle(h);
    ++ns;
  }
  RB_LOG("[threads] stacks of %d threads:", ns);
  for (int i = 0; i < ns; ++i) {
    std::string line;
    for (int f = 0; f < snaps[i].n; ++f) line += " " + module_rva(reinterpret_cast<void*>(snaps[i].frames[f]));
    RB_LOG("[threads]   %6lu %8.2fs |%s", snaps[i].id, snaps[i].cpu_s, line.c_str());
  }
  // Threads in the mailbox spin lock: its nonvolatile registers (one is the object), with the lock words.
  for (int i = 0; i < ns; ++i) {
    if (!snaps[i].spin) continue;
    const CONTEXT& c = snaps[i].spin_ctx;
    struct {
      const char* n;
      DWORD64 v;
    } regs[] = {{"rbx", c.Rbx}, {"rbp", c.Rbp}, {"rsi", c.Rsi}, {"rdi", c.Rdi},
                {"r12", c.R12}, {"r13", c.R13}, {"r14", c.R14}, {"r15", c.R15}};
    RB_LOG("[threads] thread %lu waits in the mailbox spin lock at +0x%llx:", snaps[i].id,
           static_cast<unsigned long long>(c.Rip - mem::image_base()));
    for (const auto& r : regs) {
      const char* note = diag::addr_note(static_cast<uintptr_t>(r.v));
      MEMORY_BASIC_INFORMATION mbi{};
      const bool readable = r.v > 0x10000 && VirtualQuery(reinterpret_cast<void*>(r.v), &mbi, sizeof(mbi)) &&
                            mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY));
      if (readable && r.v + 0x90 <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize)
        RB_LOG("[threads]   %s = 0x%016llx  +0x6c %d  +0x88 %d  ring idx %u/%u%s%s", r.n, static_cast<unsigned long long>(r.v),
               *reinterpret_cast<int*>(r.v + 0x6c), *reinterpret_cast<int*>(r.v + 0x88), *reinterpret_cast<unsigned*>(r.v + 0x64),
               *reinterpret_cast<unsigned*>(r.v + 0x68), note ? "  " : "", note ? note : "");
      else
        RB_LOG("[threads]   %s = 0x%016llx%s%s", r.n, static_cast<unsigned long long>(r.v), note ? "  " : "", note ? note : "");
    }
  }
}
}  // namespace rb::threads
