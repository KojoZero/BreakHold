#pragma once
#include <cstdint>

namespace rb::data_watch {
// Hardware write watch (debug registers DR0-DR3) on a few 4-byte words, on every thread of the process.
// Each write is logged with the new value, the thread, whether it was in a sync-test step, and a short
// stack. Built to find who leaks shared_ptr uses (inline `lock xadd`, no function to hook) during the deep
// sync test (2026-12-16, Miyabi transition: a control block's uses grew ~100 per 6-frame cycle).
// ini [debug] data_watch=1 enables arming (default 0: every watched write raises an exception, and the RNG index
// watch traps every random draw; 2026-12-18 run: re-run frames 0.7 ms cheaper with it and rerun_profile off); data_watch_min = the uses a cam object must exceed (default 100).
bool enabled();
int min_uses();
bool arm(uintptr_t addr, const char* label);  // false when all 4 are in use or it is armed already
// Same, but each write calls hit(stack, n) (return addresses, innermost first, the writing instruction's
// address first) on the writing thread instead of logging. Keep it short: it runs in the exception handler.
using Hit = void (*)(const uintptr_t* stack, int n);
bool arm(uintptr_t addr, const char* label, Hit hit);
void mark(const char* what);                    // logs each armed word's value with a marker
void disarm_all();
void disarm(uintptr_t addr);  // no-op when addr isn't armed
bool is_armed(uintptr_t addr);
void log_stats();
}  // namespace rb::data_watch
