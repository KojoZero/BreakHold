#pragma once
#include <cstddef>
#include <cstdint>

namespace rb::write_watch {
// The memory manager's constructor (+0x3706850) reserves and commits its whole arena (0x1075e0000 bytes,
// carved into ~50 heaps: battle, small-object, physics, ...) with one VirtualAlloc, during the game's
// startup. To get Windows' page write tracking on it, DllMain redirects the exe's import-table entry for
// VirtualAlloc (the one exception to "no work under the loader lock"; it only writes one pointer). The
// redirect adds MEM_WRITE_WATCH to that one request; if that fails it retries without, so the worst case
// is no write tracking (page_cow then falls back to page protection).
void patch_iat_early();  // DllMain only
void log_status();       // from the init thread

// True if [p, p+len) is inside the write-watched arena.
bool covers(uintptr_t p, size_t len);
// Pages of [base, base+len) written since the last reset (reset = clear their bits too). Returns the
// number found (at most cap), or -1 if the range isn't watched or the call failed. n == cap means
// there may be more.
long long dirty_pages(uintptr_t base, size_t len, uintptr_t* out, size_t cap, bool reset);
void reset(uintptr_t base, size_t len);
}  // namespace rb::write_watch
