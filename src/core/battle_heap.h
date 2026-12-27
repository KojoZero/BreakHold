#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace rb::battle_heap {
// Whole-heap snapshot of the game's battle heap (memory manager +0x9f0, 05-state.md).
// It's a boundary-tag allocator: all bookkeeping lives in the inner allocator's fields
// (+0x08..+0x60) and in-band in its region (bin table at the region start, 0x20-byte block
// headers). Save = those fields + the region up to the end of the last block, under the heap's
// own mutex. Load writes both back, so objects allocated or freed since the save roll back too.
// Call on the game's update thread, between sim steps.
// `slice`: also copy this save's slice of the exe's .data (discovery of state the known lists miss). Re-run
// saves pass false: the live saves still sweep the whole section, and a re-run save copies ~1.3 MB less.
bool save(bool quiet = false, bool slice = true);
bool load(bool quiet = false);  // the latest save
// Rollback window (docs/notes/08-rollback-window.md): each save is a frame (1, 2, ...); the last 8 are kept
// as undo records. load_frame(f) puts frame f back (0 = the latest) and forgets the saves after it.
bool load_frame(uint64_t frame, bool quiet = false);
bool can_load(uint64_t frame);
uint64_t latest_frame();
size_t saved_bytes();

// For the sync test (all under the heap mutex, current state):
// copy of region[base, end of last block) and its base;
// Region [base, end) of the heap and its wrapper object (what game code calls alloc/free on).
bool region(uintptr_t& base, uintptr_t& end, uintptr_t& wrapper);
// Exe words a load never writes back: [addr, addr + len) for each of the n addresses (at most 16; replaces the
// last set). For the other game heaps' mutexes, static objects in .data: a save copies .data while game threads,
// or page_cow's save, may hold them, and a copy put back locked would hang the game.
void keep_exe(const uintptr_t* addrs, size_t n, size_t len);
// Fixed exe ranges a load never writes back (at most 8, kept for the session): the online objects (net_guard).
void keep_range(uintptr_t addr, size_t len);
// Walks the block chain and the bins' free lists; logs the first problems found (tagged with
// `where`). False if the heap is inconsistent.
bool check(const char* where);
// The same walk for another heap of the allocator class, by memory-manager slot (e.g. 0x1530, the
// animation jobs' scratch heap whose free list looped in the depth-6 sync test freeze, 2026-12-16).
bool check_slot(uintptr_t slot, const char* where);
// Same walk without logging: true if the heap is consistent.
bool slot_ok(uintptr_t slot);
// Logs save/load timing since the last call and the exe chunks found outside the known list.
void log_stats();

bool copy_region(std::vector<uint8_t>& out, uintptr_t& base);
// every block header (in use and free), ascending;
void block_headers(std::vector<uintptr_t>& out);
// absolute address and size of every exe step-state window (sim and mixed).
void exe_windows(std::vector<std::pair<uintptr_t, size_t>>& out);
}  // namespace rb::battle_heap
