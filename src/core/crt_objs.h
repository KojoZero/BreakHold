#pragma once
#include <cstdint>

namespace rb::crt_objs {
// Game objects allocated with operator_new (CRT heap, not rolled back) whose containers keep their storage
// in the battle heap (rolled back). After a load the object still held pass A's container pointers into
// storage the load had taken back; the round reset after a KO then freed through them (crash in the heap
// allocator +0x18eb960 reading 0xffffffffffffffff, 2026-12-17 arcade run).
// Type 1: make_shared block 0x60 from FUN_142be51b0 (+0x2be51b0, only caller the round reset +0x3af93c7,
// held at obj+0x3820): {vtbl +0x4d92490, uses +8, weaks +0xc, weak_ptr +0x10, deque +0x20..+0x48 (proxy,
// map, mapsize, offset, size), vector +0x48..+0x60}. Its container headers (block +0x20..+0x60) are saved
// per ring frame and written back on load. ini [debug] crt_objs=1.
void install();
void save();
void load();
void close();
void log_stats();
}  // namespace rb::crt_objs
