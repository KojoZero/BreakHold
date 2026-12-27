#pragma once

namespace rb::world_queue {
// The world's deferred-callback queue (world = *+0x5e63390, vector at world+0xce8 of 0x28-byte
// entries {manager table | 1 bit, 0x20 inline storage}, mutex world+0x8e8, storage in heap
// +0x4b0; docs/notes/05-state.md). Game code pushes callables (push +0x395f3b0) and the scene
// update (+0x2835f70) runs and destroys them all once per frame. The callables' state is a
// battle-heap block (manager +0x2ac93c0: op 0 clones in heap +0x9f0, op 2 frees there), so it
// rolls back, but the queue itself is a static outside the battle heap and doesn't.
// save() copies the raw entries; load() rebuilds the queue from them, plus entries pushed after
// mark() (between a step's end and the load, by other code). Entries the rolled-back frames left
// are dropped without running their destructors: their state went back with the battle heap.
// The second queue at world+0xcd0 (same layout and mutex, push +0x395f490, used by the battle
// flow at the round switch) is handled the same way, except all live entries are dropped at load
// (no mark). world+0xcd0/+0xce8 = battle-flow holder +0x390/+0x3a8, which battle_heap's exact
// ranges skip on purpose.
// Call on the update thread between frames, with battle_heap's save/load.
void save();
// Sync test: the step that followed the save has ended; later pushes belong to the next frame.
void mark();
// Right before battle_heap::load (captures the live vector), then load() after it.
void pre_load();
void load();
void close();
void log_stats();
}  // namespace rb::world_queue
