#pragma once
#include <cstdint>

namespace rb::world_update {
// Hooks the world/battle update (game +0x2836300, FUN_142836300(this, ctx), called by the frame
// update +0x3734b90 once per sim step; docs/notes/05-state.md). in_world() is true on a thread
// while it runs that update or the scene update +0x2835f70 (the step's second half, run by another
// app task: stage logic, deferred callbacks). Jobs they hand to other threads aren't covered.
bool install();
bool in_world();
// True while any thread is inside the world update.
bool any_in_world();
// Calls of the world update / scene update since install.
uint64_t world_calls();
uint64_t scene_calls();
}  // namespace rb::world_update
