#pragma once

namespace rb::kept_objs {
// Long-lived stage objects outside the battle heap whose state the sim changes each frame (stage
// area-change manager *+0x5e6a5d0, its current area at +0x708, ...): they're built at stage load
// in other heaps, so a load doesn't roll them back and a replay sees the state pass A left
// (A.P.O.'s fall transition: docs/notes/05-state.md). Each root is a global pointer, optionally
// followed by one field; its whole tracked block is copied at save and put back on load.
// Call on the update thread with battle_heap's save/load (load after battle_heap::load).
void save();
void load();
void close();
void log_stats();
}  // namespace rb::kept_objs
