#pragma once

namespace rb::async_req {
// The async request manager (M = *+0x5e21360; docs/notes/05-state.md, "Async request manager",
// first seen on the stage "Road Rage") across save/load.
// Sim steps submit requests (0x80 blocks in the battle heap, so they roll back) into three
// shared_ptr vectors in M (+0x128, +0x140, +0x158; storage in heap +0x4b0, not rolled back),
// and a loader thread polls the +0x158 ones until their resource is ready. A load used to leave
// M's vectors and the loader holding requests that no longer exist.
// While a save exists:
//  - the loader thread is parked at the top of its loop (its _Mtx_lock call on M);
//  - save() does the loader's work itself, in place: polls the pending (+0x158) requests and
//    removes the ready ones, then saves M's three vectors; load() restores them (no refcount
//    changes: the counts are in the request blocks, restored with the battle heap).
// close() unparks the loader.
// Call everything on the update thread between sim steps, with battle_heap's save/load.
bool install();
// Parks the loader and applies finished loads (sets the requests' ready flag, in the battle heap).
// Call before battle_heap::save, so the snapshot holds the same flags the next step will see.
void pre_save();
void save(bool quiet = false);
// Sync test: a new A/B cycle starts (pass A's instance-check records are dropped). Before its first save.
void begin_cycle();
// Call right before battle_heap::load (captures +0x158's live storage), then load() after it.
void pre_load();
void load(bool quiet = false);
void close();
// Sync test diagnostics: tag submits with the phase ('A'/'B', '-' = off; turning on resets the log budget).
void set_phase(char phase);
void log_stats();
}  // namespace rb::async_req
