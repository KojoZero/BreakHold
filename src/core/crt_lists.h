#pragma once

namespace rb::crt_lists {
// Stage-intro sequence objects (2026-12-16, deep sync test in an intro). 0x8b8-byte objects in heap
// +0x190 (vtable +0x4d84bb8, constructor FUN_1428d5aa0, made by FUN_1428ceba0) keep a std::list at
// +0x888 (head node pointer, size at +0x890) of {shared_ptr, byte} entries; the list's nodes and the
// shared_ptr control blocks are in the CRT heap. None of it rolls back: pass A took the second
// character's intro off the list, the load left it off, pass B skipped that intro (and earlier, A
// destroyed the object and B walked freed nodes, crash at +0x398a3a1).
// Per ring frame this keeps the object's bytes, the list's head and nodes, and each entry's control
// block (with its object when that block holds it); a load puts them back. Reference counts are
// adjusted by the list's own references the load brings back or drops; a block whose count reached
// zero in pass A is put back whole. Freed CRT blocks stay readable because crt_hold holds the sim's
// frees inside the window.
// Call on the update thread with the other modules' save/load (load after aux_heap::load).
bool install();
void save();
void load();
void close();
void log_stats();
}  // namespace rb::crt_lists
