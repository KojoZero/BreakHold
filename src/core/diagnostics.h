#pragma once
#include <windows.h>

#include <cstdint>

namespace rb::diag {
// Install early. Logs:
//  - every self-termination (RtlExitUserProcess / NtTerminateProcess on our own process)
//    with exit code and a symbolized-by-module call stack: tells us *who* ended the game;
//  - serious first-chance exceptions (access violations, etc.) with location.
// Requires MinHook.
void install();
void install_exe_hooks();  // after .text is decrypted

// While true on the calling thread, the exception logger ignores this thread's exceptions
// (for code that probes memory under __try on purpose).
void set_quiet_thread(bool quiet);

// Walk a thread's stack from a CONTEXT with the x64 unwind tables; fills up to n return
// addresses (out[0] = ctx.Rip) and returns how many.
int unwind(CONTEXT ctx, uintptr_t* out, int n);

// Optional hook for crash reports: describes an address (e.g. "in snapshot page"); may be null.
using AddrNote = const char* (*)(uintptr_t addr);
void set_addr_note(AddrNote fn);
// The note for an address (null if none is set or it has nothing to say).
const char* addr_note(uintptr_t addr);

// Log "module+0xRVA" call stack of the current thread.
void log_stack(const char* tag, int skip = 0);

// Copies the list of loaded modules (base, size, name) for the crash logger, which reads it when an exception happens
// inside the Windows loader: there the loader's own calls (GetModuleHandle...) could wait on a lock the faulting thread
// holds. Taken at install, at the end of startup and once a second after.
void refresh_modules();

// One line with the process's memory use (private bytes, working set, handles; the system's free memory), tagged `why`.
void log_memory(const char* why);
}  // namespace rb::diag
