#pragma once
#include <cstddef>
#include <cstdint>

namespace rb::page_cow {
// Copy-on-write snapshots of whole game heaps that the sim changes but that aren't the battle heap
// (first: the collision heap at memory manager +0xf30, which holds the stage's collision worlds and
// bodies; docs/notes/05-state.md "Collision world"). Same allocator class as the battle heap
// (boundary-tag, inner object at wrapper+8, region [inner+0x20, inner+0x30)).
// save(): takes the heap lock, copies the allocator fields, marks the region's committed pages
// read-only. The first write to a page (any thread) is caught by a vectored exception handler,
// which copies the page and makes it writable. load(): writes back every copied page and the
// allocator fields, then makes the region writable again. close(): writable, copies dropped.
// Caveat: a kernel-mode write into a read-only page (e.g. ReadFile into a buffer there) fails
// instead of faulting.
bool install();
bool active();
void save();
// Addresses of the mutexes (std::mutex, kMutexSize bytes) of the heaps save() locks; returns how many (at most cap).
// Several are statics in the exe's .data, which battle_heap copies and puts back (see battle_heap::keep_exe).
constexpr size_t kMutexSize = 0x50;
size_t heap_locks(uintptr_t* out, size_t cap);
// keep_armed (the sync test): the region stays read-only after the load, except the pages written since
// the last protect, which the next save re-protects one by one (a few hundred) instead of the whole
// 75 MB (24 ms). Writes between the load and the next save fault once per page, copy nothing.
void load(bool keep_armed = false);  // the latest save
// Rollback window (docs/notes/08-rollback-window.md), write-watch mode: each save is a frame (1, 2, ...);
// the last 8 are kept as undo records. load_frame(f) puts frame f back (0 = the latest) and forgets the
// saves after it. Protect mode keeps only the latest.
bool load_frame(uint64_t frame, bool keep_armed = false);
bool can_load(uint64_t frame);
uint64_t latest_frame();
void close();
void log_stats();
// Diagnostic, right after the sync test's pass B: compares the pages copied since the save (saved,
// pass A's result, pass B's result) and logs words where B differs from A.
void after_b();
// Puts back [addr, addr+len) from the page copies taken since the save (only the parts on pages
// written since then; the rest is unchanged anyway). Call before load(). Returns bytes restored.
// `frame` (write-watch mode): the contents as of that frame's save (0 = the latest; an older one goes
// through the undo records, so it must be loadable: can_load).
size_t restore_bytes(uintptr_t addr, size_t len, uint64_t frame = 0);
// True if `p` lies in a heap handled here (for logs).
bool contains(uintptr_t p);
// True if `p` lies in a heap whose contents a load puts back (full heaps, not copy-only ones).
bool restores(uintptr_t p);
}  // namespace rb::page_cow
