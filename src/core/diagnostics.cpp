#include "core/diagnostics.h"

#include <windows.h>
#include <psapi.h>
#include <winternl.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "core/config.h"
#include "core/log.h"
#include "core/res_refs.h"
#include "core/stage_info.h"

namespace rb::diag {
namespace {
// The module list for exceptions inside the loader (refresh_modules). Written by one thread at a time, read without a
// lock: a module loaded since the last copy is only shown as an address.
struct Mod {
  uintptr_t base, end;
  char name[48];
};
constexpr int kMaxMods = 512;
struct Mods {
  Mod m[kMaxMods];
  int n = 0;
} g_mods[2];  // two copies: the one being rewritten isn't the one shown
std::atomic<int> g_mods_shown{0};
std::atomic<bool> g_refreshing{false};
// "module.dll+0x1234" from that copy, or the raw address; no loader call.
void describe_copy(uintptr_t a, char* out, size_t out_size) {
  const Mods& ms = g_mods[g_mods_shown.load()];
  for (int i = 0; i < ms.n; ++i)
    if (a >= ms.m[i].base && a < ms.m[i].end) {
      sprintf_s(out, out_size, "%s+0x%llx", ms.m[i].name, static_cast<unsigned long long>(a - ms.m[i].base));
      return;
    }
  sprintf_s(out, out_size, "0x%llx", static_cast<unsigned long long>(a));
}
bool in_ntdll(const void* a) {
  static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"ntdll.dll"));  // set at install
  MEMORY_BASIC_INFORMATION mbi{};
  return base && VirtualQuery(a, &mbi, sizeof mbi) && reinterpret_cast<uintptr_t>(mbi.AllocationBase) == base;
}
using NtQIT = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
NtQIT g_qit = nullptr;  // resolved at install: by name it takes the loader's lock
bool g_debug = false;   // config::debug(), read at install: the handler doesn't read the ini

// "module.dll+0x1234" for an address, or the raw address if it's in no module.
void describe(const void* addr, char* out, size_t out_size) {
  HMODULE mod = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         static_cast<LPCWSTR>(addr), &mod)) {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    const wchar_t* name = path;
    for (DWORD i = 0; i < n; ++i)
      if (path[i] == L'\\') name = path + i + 1;
    sprintf_s(out, out_size, "%ls+0x%llx", name,
              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod)));
  } else {
    sprintf_s(out, out_size, "0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(addr)));
  }
}

bool is_self(HANDLE process) {
  return process == nullptr || process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId();
}

// --- exit hooks ---------------------------------------------------------------------------------
using RtlExitUserProcess_t = void(NTAPI*)(NTSTATUS);
using NtTerminateProcess_t = NTSTATUS(NTAPI*)(HANDLE, NTSTATUS);
RtlExitUserProcess_t g_orig_exit = nullptr;
NtTerminateProcess_t g_orig_terminate = nullptr;
std::atomic<bool> g_exit_logged{false};

void NTAPI hook_RtlExitUserProcess(NTSTATUS code) {
  RB_LOG("[diag] RtlExitUserProcess(0x%08lx) on thread %lu", static_cast<unsigned long>(code), GetCurrentThreadId());
  log_stack("exit", 1);
  g_exit_logged = true;
  g_orig_exit(code);
}

NTSTATUS NTAPI hook_NtTerminateProcess(HANDLE process, NTSTATUS code) {
  // RtlExitUserProcess also ends up here; only log the stack if it wasn't already explained.
  if (is_self(process) && !g_exit_logged.exchange(true)) {
    RB_LOG("[diag] NtTerminateProcess(self, 0x%08lx) on thread %lu", static_cast<unsigned long>(code),
           GetCurrentThreadId());
    log_stack("terminate", 1);
  }
  return g_orig_terminate(process, code);
}

// --- CRT abort ----------------------------------------------------------------------------------
// The game's static CRT abort() (+0x3690250) ends in INT 0x29 (__fastfail), which no exception handler sees:
// a std::terminate or a std::mutex error just vanished from the log (WER: 0xc0000409 at +0x3690285).
// The CRT's "print message and abort" helper (+0x35f683c, used by std::mutex errors) gets its text logged too.
using void_fn = void (*)();
using msg_fn = void (*)(const char*);
void_fn g_orig_abort = nullptr;
msg_fn g_orig_fatal_msg = nullptr;

void hook_abort() {
  RB_LOG("[diag] CRT abort() on thread %lu (ends in __fastfail, 0xc0000409)", GetCurrentThreadId());
  log_stack("abort", 1);
  g_exit_logged = true;
  g_orig_abort();
}

void hook_fatal_msg(const char* msg) {
  RB_LOG("[diag] CRT fatal message on thread %lu: %.200s", GetCurrentThreadId(), msg ? msg : "(null)");
  g_orig_fatal_msg(msg);
}

bool hook_exe(uintptr_t rva, const uint8_t* expect, size_t n, void* detour, void** original, const char* what) {
  auto* target = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + rva;
  if (memcmp(target, expect, n) != 0) {
    RB_LOG("[diag] %s: bytes at +0x%llx differ, not hooked", what, static_cast<unsigned long long>(rva));
    return false;
  }
  if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK) {
    RB_LOG("[diag] failed to hook %s", what);
    return false;
  }
  return true;
}

// --- exceptions ---------------------------------------------------------------------------------
std::atomic<int> g_exceptions_logged{0};
thread_local bool t_quiet = false;
std::atomic<int> g_av_details{0};
constexpr int kMaxAvDetails = 3;
std::atomic<AddrNote> g_addr_note{nullptr};

// Registers and unwound stack for an access violation in game code (first few only).
// An exception inside the loader (ntdll): names come from the module copy and the unwind is skipped (both go through
// the loader). The other PC's loader crash (ntdll+0x7abfb, 2026-12-25) stopped this function after the register
// dumps, at a GetModuleHandleW by name, and the game then hung: the faulting thread held the loader's lock.
void log_av_details(const CONTEXT& c) {
  const bool loader = in_ntdll(reinterpret_cast<const void*>(c.Rip));
  if (loader) RB_LOG("[diag]   (inside the Windows loader: module names from the copy taken before)");
  struct { const char* n; DWORD64 v; } regs[] = {
      {"rax", c.Rax}, {"rbx", c.Rbx}, {"rcx", c.Rcx}, {"rdx", c.Rdx}, {"rsi", c.Rsi}, {"rdi", c.Rdi},
      {"rbp", c.Rbp}, {"rsp", c.Rsp}, {"r8", c.R8},   {"r9", c.R9},   {"r10", c.R10}, {"r11", c.R11},
      {"r12", c.R12}, {"r13", c.R13}, {"r14", c.R14}, {"r15", c.R15}};
  const AddrNote note = g_addr_note.load();
  for (const auto& r : regs) {
    const char* extra = note ? note(static_cast<uintptr_t>(r.v)) : nullptr;
    char mod[MAX_PATH + 32] = "";
    if (!extra && r.v > 0x10000) {  // a value inside a loaded module (2026-12-16: told us NVIDIA NGX was on the stack)
      if (loader)
        describe_copy(static_cast<uintptr_t>(r.v), mod, sizeof(mod));
      else
        describe(reinterpret_cast<void*>(r.v), mod, sizeof(mod));
      if (mod[0] == '0') mod[0] = 0;
    }
    RB_LOG("[diag]   %-3s = 0x%016llx%s%s", r.n, static_cast<unsigned long long>(r.v), extra || mod[0] ? "  " : "",
           extra ? extra : mod);
  }
  // What the registers point at (a freed or half-built object shows in its first words). Debug mode only: raw memory
  // can hold the player's data (names, account info), which a shared log shouldn't carry.
  for (const auto& r : regs) {
    if (!g_debug) break;
    uint64_t w[10];
    SIZE_T got = 0;
    if (r.v < 0x10000 || (r.v & 7) ||
        !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(r.v), w, sizeof w, &got) || got != sizeof w)
      continue;
    RB_LOG("[diag]   [%s] %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx", r.n, w[0], w[1], w[2], w[3], w[4], w[5], w[6],
           w[7], w[8], w[9]);
    if (loader)  // the modules these words point into (the module being pinned, its node's neighbours)
      for (uint64_t x : w) {
        char m[96];
        describe_copy(static_cast<uintptr_t>(x), m, sizeof m);
        if (m[0] != '0') RB_LOG("[diag]     [%s] word %llx = %s", r.n, x, m);
      }
  }
  // Thread start address: tells whose thread this is (game, driver, runtime).
  void* start = nullptr;
  if (g_qit && g_qit(GetCurrentThread(), 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) == 0) {
    char w[MAX_PATH + 32];
    if (loader)
      describe_copy(reinterpret_cast<uintptr_t>(start), w, sizeof(w));
    else
      describe(start, w, sizeof(w));
    RB_LOG("[diag]   thread start %s", w);
  }
  uintptr_t frames[16];
  const int n = loader ? 0 : unwind(c, frames, 16);
  for (int i = 0; i < n; ++i) {
    char where[MAX_PATH + 32];
    describe(reinterpret_cast<void*>(frames[i]), where, sizeof(where));
    RB_LOG("[diag]   crash #%02d %s", i, where);
  }
  // The unwind stops at code without unwind data (2026-12-16: at ntdll's LdrAddRefDll, called from NVIDIA's
  // DLSS runtime). Then scan the raw stack for values pointing into modules: likely return addresses.
  if (n < 8) {
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const uintptr_t lo = c.Rsp, hi = reinterpret_cast<uintptr_t>(tib->StackBase);
    int found = 0;
    for (uintptr_t a = lo; a + 8 <= hi && a < lo + 0x2000 && found < 24; a += 8) {
      const uintptr_t v = *reinterpret_cast<const uintptr_t*>(a);
      if (v < 0x10000) continue;
      char where[MAX_PATH + 32];
      if (loader)
        describe_copy(v, where, sizeof(where));
      else
        describe(reinterpret_cast<void*>(v), where, sizeof(where));
      if (where[0] == '0') continue;  // not in a module
      MEMORY_BASIC_INFORMATION mbi{};
      if (!VirtualQuery(reinterpret_cast<void*>(v), &mbi, sizeof(mbi)) ||
          !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        continue;  // data, not code
      RB_LOG("[diag]   stack [rsp+0x%llx] %s", static_cast<unsigned long long>(a - lo), where);
      ++found;
    }
  }
}
constexpr int kMaxExceptionLogs = 64;

// The game's fatal-error routine +0xfaebe0 (varargs: format, ...) formats its message into a static 0x200-byte buffer
// (+0x5d1f300) and stops at the int3 at +0xfaec4f (09-netcode.md). There: the message, its caller and a stack.
constexpr uintptr_t kRvaFatalInt3 = 0xfaec4f, kRvaFatalBuffer = 0x5d1f300;
constexpr size_t kFatalBufferSize = 0x200;
bool log_game_fatal(const EXCEPTION_POINTERS* ep) {
  const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  if (reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress) != base + kRvaFatalInt3) return false;
  char msg[kFatalBufferSize + 1] = {};
  SIZE_T got = 0;
  ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(base + kRvaFatalBuffer), msg, kFatalBufferSize, &got);
  for (size_t i = 0; i < kFatalBufferSize && msg[i]; ++i)
    if (msg[i] == '\r' || msg[i] == '\n') msg[i] = ' ';
  uintptr_t ret = 0;  // after push rbx, push rdi, sub rsp 0x48: the return address is at rsp+0x58
  ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(ep->ContextRecord->Rsp + 0x58), &ret, sizeof ret, &got);
  char caller[MAX_PATH + 32];
  describe(reinterpret_cast<void*>(ret), caller, sizeof(caller));
  RB_LOG("[diag] game fatal error (called from %s): \"%s\"", caller, msg);
  uintptr_t frames[24];
  const int n = unwind(*ep->ContextRecord, frames, 24);
  for (int i = 0; i < n; ++i) {
    char where[MAX_PATH + 32];
    describe(reinterpret_cast<void*>(frames[i]), where, sizeof(where));
    RB_LOG("[diag]   fatal #%02d %s", i, where);
  }
  // Registers too: the routine keeps the caller's rbp, which at +0xfa26f0 ("Illegal State of Object Pointer") is the
  // object header; the notes say which heap it's in and whether a rollback restores it.
  log_av_details(*ep->ContextRecord);
  // +0xfa26f5: the check at +0xfa2340 found record rbp ([r15+8], r15 = its list entry) marked loaded with no object.
  if (ret == base + 0xfa26f5) res_refs::log_record(ep->ContextRecord->Rbp, ep->ContextRecord->R15);
  log_memory("at the game's fatal error");
  stage_info::log_now("at the game's fatal error");
  return true;
}

bool interesting(DWORD code) {
  switch (code) {
    case 0x406D1388:              // MSVC SetThreadName
    case DBG_PRINTEXCEPTION_C:
    case DBG_PRINTEXCEPTION_WIDE_C:
    case 0xE06D7363:              // C++ throw: games use these internally, too noisy
    case 0x000006BA:              // RPC_S_SERVER_UNAVAILABLE, benign COM noise
      return false;
    default:
      return code >= 0x80000000;  // warnings and errors only
  }
}

LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
  const auto* rec = ep->ExceptionRecord;
  if (t_quiet || !interesting(rec->ExceptionCode)) return EXCEPTION_CONTINUE_SEARCH;
  // Faults in our own module are our guarded probes (__try reads of objects that may be gone): a few are logged,
  // but they don't use up the budget meant for the game's crash.
  static const HMODULE self = [] {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&veh), &m);
    return m;
  }();
  HMODULE at_mod = nullptr;
  const bool ours = self &&
                    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCWSTR>(rec->ExceptionAddress), &at_mod) &&
                    at_mod == self;
  if (ours) {
    static std::atomic<int> s_own{0};
    if (s_own.fetch_add(1) < 4) {
      char w[MAX_PATH + 32];
      describe(rec->ExceptionAddress, w, sizeof(w));
      RB_LOG("[diag] exception 0x%08lx in our own code at %s (thread %lu; a guarded probe, not counted)", rec->ExceptionCode,
             w, GetCurrentThreadId());
    }
    return EXCEPTION_CONTINUE_SEARCH;
  }
  // The game's fatal error: logged even when the budget below is used up (once).
  if (rec->ExceptionCode == EXCEPTION_BREAKPOINT) {
    static std::atomic<bool> s_fatal{false};
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(rec->ExceptionAddress) == base + kRvaFatalInt3 && !s_fatal.exchange(true)) {
      RB_LOG("[diag] exception 0x%08lx at game+0x%llx (thread %lu): the game's fatal-error routine", rec->ExceptionCode,
             static_cast<unsigned long long>(kRvaFatalInt3), GetCurrentThreadId());
      log_game_fatal(ep);
      return EXCEPTION_CONTINUE_SEARCH;
    }
  }
  if (g_exceptions_logged.fetch_add(1) >= kMaxExceptionLogs) return EXCEPTION_CONTINUE_SEARCH;

  char where[MAX_PATH + 32];
  describe(rec->ExceptionAddress, where, sizeof(where));
  if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
    RB_LOG("[diag] exception 0x%08lx at %s (thread %lu): %s 0x%llx", rec->ExceptionCode, where,
           GetCurrentThreadId(), rec->ExceptionInformation[0] == 0 ? "read" : rec->ExceptionInformation[0] == 1 ? "write" : "exec",
           static_cast<unsigned long long>(rec->ExceptionInformation[1]));
    if (g_av_details.fetch_add(1) < kMaxAvDetails) log_av_details(*ep->ContextRecord);
  } else {
    RB_LOG("[diag] exception 0x%08lx at %s (thread %lu)", rec->ExceptionCode, where, GetCurrentThreadId());
    // Registers and stack for the other fatal codes too (2026-12-16: an integer divide by zero, 0xc0000094, at
    // +0xdb0980 in a slot-pool free came with no details).
    const DWORD c = rec->ExceptionCode;
    if ((c == EXCEPTION_INT_DIVIDE_BY_ZERO || c == EXCEPTION_INT_OVERFLOW || c == EXCEPTION_ILLEGAL_INSTRUCTION ||
         c == EXCEPTION_PRIV_INSTRUCTION || c == EXCEPTION_STACK_OVERFLOW || c == STATUS_HEAP_CORRUPTION ||
         c == EXCEPTION_IN_PAGE_ERROR) &&
        g_av_details.fetch_add(1) < kMaxAvDetails)
      log_av_details(*ep->ContextRecord);
  }
  return EXCEPTION_CONTINUE_SEARCH;  // observe only
}

template <class T>
bool hook(const wchar_t* module, const char* name, void* detour, T* original) {
  void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(module), name));
  if (!target) {
    RB_LOG("[diag] %s not found", name);
    return false;
  }
  if (MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK ||
      MH_EnableHook(target) != MH_OK) {
    RB_LOG("[diag] failed to hook %s", name);
    return false;
  }
  return true;
}
}  // namespace

void set_quiet_thread(bool quiet) { t_quiet = quiet; }
void set_addr_note(AddrNote fn) { g_addr_note = fn; }
const char* addr_note(uintptr_t addr) {
  const AddrNote n = g_addr_note.load();
  return n ? n(addr) : nullptr;
}

int unwind(CONTEXT ctx, uintptr_t* out, int n) {
  int i = 0;
  // RtlLookupFunctionEntry / RtlVirtualUnwind fault inside Wine's ntdll when walking a suspended thread
  // (ntdll+0x3979c, read 0x0). Catch it and return the frames gathered so far instead of crashing. No
  // C++ objects with destructors live in this frame, so SEH is safe here.
  __try {
    for (; i < n; ++i) {
      out[i] = ctx.Rip;
      DWORD64 image = 0;
      PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
      if (!fn) {  // leaf function: return address is at [rsp]
        ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
        ctx.Rsp += 8;
      } else {
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler_data, &establisher, nullptr);
      }
      if (!ctx.Rip) return i + 1;
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return i;
  }
  return i;
}

void log_stack(const char* tag, int skip) {
  void* frames[32];
  const USHORT n = RtlCaptureStackBackTrace(static_cast<DWORD>(skip + 1), 32, frames, nullptr);
  for (USHORT i = 0; i < n; ++i) {
    char where[MAX_PATH + 32];
    describe(frames[i], where, sizeof(where));
    RB_LOG("[diag]   %s #%02u %s", tag, i, where);
  }
}

void refresh_modules() {
  if (g_refreshing.exchange(true)) return;
  HMODULE mods[kMaxMods];
  DWORD bytes = 0;
  if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &bytes)) {
    const int n = static_cast<int>(std::min<DWORD>(bytes / sizeof(HMODULE), kMaxMods));
    const int next = 1 - g_mods_shown.load();
    Mods& out = g_mods[next];
    int k = 0;
    for (int i = 0; i < n; ++i) {
      MODULEINFO mi{};
      if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi)) continue;
      Mod m{reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), reinterpret_cast<uintptr_t>(mi.lpBaseOfDll) + mi.SizeOfImage, {}};
      if (!K32GetModuleBaseNameA(GetCurrentProcess(), mods[i], m.name, sizeof m.name)) strcpy_s(m.name, "?");
      out.m[k++] = m;
    }
    out.n = k;
    g_mods_shown = next;
  }
  g_refreshing = false;
}

void install() {
  g_debug = config::debug();
  g_qit = reinterpret_cast<NtQIT>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
  in_ntdll(nullptr);  // its ntdll base, now
  refresh_modules();
  AddVectoredExceptionHandler(1, veh);

  const MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
    RB_LOG("[diag] MH_Initialize failed: %d", st);
    return;
  }
  const bool a = hook(L"ntdll.dll", "RtlExitUserProcess", reinterpret_cast<void*>(hook_RtlExitUserProcess), &g_orig_exit);
  const bool b = hook(L"ntdll.dll", "NtTerminateProcess", reinterpret_cast<void*>(hook_NtTerminateProcess), &g_orig_terminate);
  RB_LOG("[diag] installed (exit hook %s, terminate hook %s, VEH on)", a ? "ok" : "FAILED", b ? "ok" : "FAILED");
}

// The exe's .text is still encrypted when install() runs; these go in once it has been decrypted.
void install_exe_hooks() {
  static const uint8_t k_abort[] = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x0F, 0x16, 0x02, 0x00, 0x48, 0x85, 0xC0};
  static const uint8_t k_fatal[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xB9, 0x02, 0x00};
  const bool c = hook_exe(0x3690250, k_abort, sizeof(k_abort), reinterpret_cast<void*>(hook_abort),
                          reinterpret_cast<void**>(&g_orig_abort), "CRT abort");
  const bool d = hook_exe(0x35f683c, k_fatal, sizeof(k_fatal), reinterpret_cast<void*>(hook_fatal_msg),
                          reinterpret_cast<void**>(&g_orig_fatal_msg), "CRT fatal message");
  RB_LOG("[diag] abort hook %s, fatal message hook %s", c ? "ok" : "FAILED", d ? "ok" : "FAILED");
}

void log_memory(const char* why) {
  PROCESS_MEMORY_COUNTERS_EX pm{};
  pm.cb = sizeof pm;
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof ms;
  DWORD handles = 0;
  const bool ok_p = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm) != 0;
  const bool ok_s = GlobalMemoryStatusEx(&ms) != 0;
  GetProcessHandleCount(GetCurrentProcess(), &handles);
  constexpr double kMB = 1024.0 * 1024.0;
  RB_LOG("[mem] %s: private %.0f MB (peak commit %.0f), working set %.0f MB, %lu handles; system: %.0f of %.0f MB free, "
         "commit %.0f of %.0f MB free",
         why, ok_p ? pm.PrivateUsage / kMB : -1, ok_p ? pm.PeakPagefileUsage / kMB : -1, ok_p ? pm.WorkingSetSize / kMB : -1,
         handles, ok_s ? ms.ullAvailPhys / kMB : -1, ok_s ? ms.ullTotalPhys / kMB : -1, ok_s ? ms.ullAvailPageFile / kMB : -1,
         ok_s ? ms.ullTotalPageFile / kMB : -1);
}
}  // namespace rb::diag
