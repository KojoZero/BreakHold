#pragma once
#include <cstdint>
#include <cstddef>

namespace rb::alloc_track {
// Tracks the game's own heap allocator (docs/notes/05-state.md, "Allocator").
// Memory manager global at game +0x5d5ba18 holds allocator objects at several offsets; game
// code allocates with obj->vtbl[0x38/8](obj, size, align, &tag) and frees with
// obj->vtbl[0x58/8](obj, ptr). We hook those two functions of the class used at +0x9f0 (which
// covers every heap object of the same class) and keep a map of live blocks.
// Waits (on the calling thread) until the manager exists. ini [debug] alloc_track=1 to enable.
bool install();
bool active();

struct Block {
  uintptr_t base = 0;
  size_t size = 0;
  uintptr_t heap = 0;      // allocator object (`self`)
  uint32_t tag = 0;        // first dword of the tag argument
  uint32_t caller[3] = {};  // return addresses as RVAs (0 = outside the exe)
};

// Live block containing `addr`. False if none (or tracking is off).
bool find(uintptr_t addr, Block& out);

// Same, but gives up instead of waiting if the tracker lock is busy (for crash handlers).
bool try_find(uintptr_t addr, Block& out);

// Optional per-event callback, called on the allocating/freeing thread after the tracker has
// updated its map (outside its lock). `caller` = RVA of the game code calling the heap (for a
// free: the block's allocating caller, 0 if unknown).
struct Event {
  bool free = false;
  uintptr_t heap = 0, ptr = 0;
  size_t size = 0;
  uint32_t caller = 0;
};
using Listener = void (*)(const Event&);
void set_listener(Listener fn);
// A second, independent listener that stays set outside the sync test (core/orphans).
void set_watcher(Listener fn);

// Allocation policy (aux_heap), consulted by every hooked alloc/free/realloc:
//  - redirect_alloc: before an allocation in `heap`; return a block allocated elsewhere to use it
//    instead (the policy allocates it through another heap's vtable, so it's tracked there), or 0.
//  - on_free: before a free of `ptr` in `heap`, or a realloc that would free/move it:
//      kNormal  = the game's free/realloc runs;
//      kKeep    = skip the free, the block stays allocated (the policy owns it now);
//      kForeign = the block belongs to another heap: foreign_free(ptr) frees it there;
//      kMove    = (realloc) new block via redirect_alloc, copy, then really free the old one.
//    For kKeep/kForeign/kMove a realloc becomes: new block (redirect_alloc, else this heap) + copy.
//  - on_alloc: after a block is added to the map (see the field).
struct Policy {
  enum FreeAction { kNormal, kKeep, kForeign, kMove };
  uintptr_t (*redirect_alloc)(uintptr_t heap, size_t size, size_t align, uintptr_t tag) = nullptr;
  FreeAction (*on_free)(uintptr_t heap, uintptr_t ptr, bool realloc) = nullptr;
  void (*foreign_free)(uintptr_t ptr) = nullptr;
  // After any tracked allocation (new block or a realloc's new block), on the allocating thread.
  void (*on_alloc)(uintptr_t heap, uintptr_t ptr) = nullptr;
};
void set_policy(const Policy* p);

// Really free `ptr` through `heap`'s own free (vtable +0x58), bypassing the policy.
void real_free(uintptr_t heap, uintptr_t ptr);

// A load returns a block whose free was held (kKeep) to the game: it's tracked as live again, with its size and
// callers. Without this the re-run's free of it had an unknown size and wasn't held. No listener is called.
bool given_back(uintptr_t ptr);

// For each of `n` addresses: whether a live tracked block of exactly `size` bytes starts there (out[i]), all under
// one lock. Returns how many are live. For callers that check hundreds of blocks per frame (coll_world).
size_t live_exact(const uintptr_t* addrs, size_t n, size_t size, bool* out);

// Calls fn for every live tracked block of `heap` (under the tracker lock: fn must not allocate
// through the game heaps or call back into the tracker).
using BlockFn = void (*)(void* ctx, uintptr_t ptr, size_t size, uint32_t caller0, uint32_t caller1);
void for_each_block(uintptr_t heap, BlockFn fn, void* ctx);

// Free history (crash reports): while the sync test or the loopback rollback runs (ini [debug] free_history:
// 1 = then, the default; 2 = always; 0 = off), every free through the hooked heaps is recorded in a ring of the
// last 524288: block, size (0 = a block the tracker didn't know: matched on its exact address only), heap,
// allocating caller, the freeing stack, ring frame, whether a test step / rollback re-run was running.
// last_free() finds the newest record whose block contains `addr` (lock-free, for crash handlers).
struct FreeRec {
  uintptr_t ptr = 0, heap = 0;
  size_t size = 0;
  uint32_t alloc_caller = 0;
  uint64_t latest = 0, loading = 0;  // ring::latest() / ring::loading() at the free
  uint32_t ms = 0, tid = 0;          // GetTickCount, thread
  uint32_t stack[8] = {};            // freeing stack, exe RVAs (0-terminated)
  uint8_t flags = 0;                 // kFreeInStep | kFreeRerun | kFreeSimThread
};
constexpr uint8_t kFreeInStep = 1, kFreeRerun = 2, kFreeSimThread = 4;
// age: how many frees were recorded after it.
bool last_free(uintptr_t addr, FreeRec& out, uint64_t& age);
// How far back the history reaches: frees recorded in all, and GetTickCount of the oldest one still in it.
void free_history_span(uint64_t& total, uint32_t& oldest_ms);

// Offset of `heap` inside the memory manager (e.g. 0x9f0), or -1.
int heap_offset(uintptr_t heap);

// Per-heap totals of live blocks (heap = allocator object).
struct HeapStat {
  uintptr_t heap = 0;
  size_t blocks = 0, bytes = 0;
  uintptr_t lo = ~uintptr_t{0}, hi = 0;  // address span of its live blocks
};
void heap_stats(HeapStat* out, size_t cap, size_t& n);

// Live blocks / bytes, for logs.
void stats(size_t& blocks, size_t& bytes);

// Logs `heap`'s live tracked blocks grouped by allocating caller (top entries by bytes) and the allocator's
// own used / peak / capacity fields (boundary-tag layout, inner = heap + 8). For heap +0x1530 running out
// in the deep sync test (vertices stretched, 2026-12-16). Takes the tracker lock while it walks.
void log_heap_usage(uintptr_t heap, const char* why);
// Same, by memory-manager slot (e.g. 0x1530).
void log_slot_usage(size_t slot, const char* why);
// Under Ctrl+F4 with ini [debug] net_lean_stacks=1 (default): no call-stack captures for log-only details.
bool lean_stacks();
}  // namespace rb::alloc_track
