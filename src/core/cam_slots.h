#pragma once

namespace rb::cam_slots {
// The sequence/camera manager (global *+0x5e79b20, a static at +0x5e79ac0 in .data) keeps two
// weak_ptrs: +0x30 the current sequence object, +0x40 the previous one, set by +0x39aa8c0 when a
// stage script starts a sequence (the Road Rage hazard cutscene does). Its per-frame update
// (+0x3985a20) locks both and updates what's alive. The objects are shared from the script that
// starts them and often live outside the battle heap, so the .data chunk escapes the exe-chunk
// restore and a replay sees the sequence pass A started later in the same frame.
// save() keeps the slot words (and a weak ref on each control block outside the battle heap so a
// saved one stays valid); load() puts them back, fixing the weak counts. Call with battle_heap's
// save/load on the update thread: pre_load() before battle_heap::load, load() after it.
// Diagnostics: hook the sequence start (+0x39aa8c0) and log each call with the sync-test phase.
bool install();
void set_phase(char phase);
// Kept objects (sequence objects and the scripts that start them, outside the battle heap) get
// their bytes and use counts put back on load; we hold one use on each from save to the next
// release_holds(), so a release in a step never destroys one. Call release_holds() between steps
// before battle_heap::save (save() also does).
void release_holds();
void save();
void pre_load();
void load();
void close();
void log_stats();
// Diagnostic: logs the battle camera system (*+0x5e6c030) pose and where it lives.
void probe(const char* tag);
}  // namespace rb::cam_slots
