#pragma once
#include <cstdint>

namespace rb::area_task {
// Diagnostic (2026-12-17, Miyabi map still drawn in the next stage after a sync test over the area change).
// The area task object (vtbl +0x4d90450, ctor +0x3a13d20, its own make_shared control block: uses at +8)
// holds an area; plain play takes it 2 -> 1 at the change and it lives to the end of the match
// (05-state.md, Miyabi area change). Logs every one made and every end (+0x3a13330), and at the test's
// stop lists the live ones with their use counts, then puts a write watch on the use counts so the match
// end shows who drops them (or that nobody does). ini [debug] area_task=1.
void install();
void on_stop();
void on_made(uintptr_t self);
// Fix (2026-12-17): the areas' shared_ptr control blocks (heap +0x630, not rolled back) get inline copies
// (+0x29d0ded, +0x39c32b5) and releases (+0x39c383f) at the area change that no hook sees; the holders are
// in rolled-back memory, so a load left pass A's uses behind (Miyabi: 1 -> 4 after one change, the old area
// never died and its map showed in the next stage). Each save records the use count of every area's
// block for that frame; a load writes the loaded frame's back. ini [debug] area_uses_restore=1.
void on_save();
void on_load();
// c is an area control block whose use count on_load() restores (res_refs leaves its locks alone).
bool restores(uintptr_t c);
// res_refs commits a deferred release on c made in a step from frame f: the snapshots of later frames
// were taken with it still pending (counted in), so they drop one use (else a load brings it back).
void on_commit(uintptr_t c, uint64_t f);  // from app_queue's hooks on the ctor / end
void on_end(uintptr_t self);
}  // namespace rb::area_task
