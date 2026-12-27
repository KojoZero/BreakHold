#pragma once
#include <cstdint>

namespace rb::databp {
// Arm a hardware data breakpoint (DR0, read/write, 4 bytes) on `addr` in every thread except
// the caller's, for `ms` milliseconds. Each distinct instruction that touches it is recorded
// with a short call stack; when the window closes, the breakpoint is removed from all threads
// and the results are logged. Call from a non-game thread (the hotkey thread). Blocking.
void trace(uintptr_t addr, const char* label, unsigned ms);
// Write watch on up to 4 addresses (DR0..DR3, `len` = 1, 2, 4 or 8 bytes, aligned), same threads
// and blocking as trace(). Logs a timeline of the writes that changed a value (new value, sync-test
// phase, thread, instruction) and the writing sites with call stacks.
void watch_writes(const uintptr_t* addrs, int n, int len, const char* label, unsigned ms);
}  // namespace rb::databp
