#pragma once
#include <cstddef>
#include <cstdint>

namespace rb::ring {
// Frame numbering for the rollback window (docs/notes/08-rollback-window.md). The coordinator (today the F4
// sync test) calls begin_save() before saving every module and begin_load() before loading them; modules
// index their saved copies by save_slot() / load_slot() (frame % kSlots), and battle_heap / page_cow number
// their saves with latest().
constexpr size_t kSlots = 12;
// A new frame is being saved: latest() becomes that frame.
void begin_save();
// The next frame isn't saved (no load can return to it): its number is used up, latest() stays. A load then
// can't target it; battle_heap / page_cow chain their undo records past it (to the save before), and
// journals tag what its step did with latest(), the save before, which is where a load must undo it from.
void skip_save();
// Frame `frame` (0 = the latest) is being loaded: saves after it are forgotten, the next save is frame+1.
void begin_load(uint64_t frame = 0);
// The frame of the latest save, or the frame a load went back to. Journal entries made during a step are
// tagged with it (the frame the step started from). Safe from any thread.
uint64_t latest();
inline size_t slot_of(uint64_t frame) { return static_cast<size_t>(frame % kSlots); }
size_t save_slot();  // slot of the frame being saved (the latest)
size_t next_slot();  // slot the next save will overwrite (its old frame leaves the window then)
size_t load_slot();  // slot of the frame being loaded
uint64_t loading();      // the frame being loaded (the last begin_load)
uint64_t loaded_from();  // the latest frame before that load (frames loading()+1 .. loaded_from() were dropped)
// Window depth: how many frames a load may go back to, counting the latest (1: only the latest, the F4 sync
// test; at most kSlots - 1). Journals commit what was recorded in frames older than oldest(): no load can
// return before it. Depth 1 commits everything at the next save (the behaviour before the window).
void set_depth(size_t d);
size_t depth();
uint64_t oldest();  // oldest loadable frame: latest() - depth() + 1
}  // namespace rb::ring
