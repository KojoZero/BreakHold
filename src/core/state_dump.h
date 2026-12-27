#pragma once

namespace rb::state_dump {
// Shift+F11: at the start of the next frame (between sim steps), write
// <data_dir>\dumps\dump_NNN.bin with the exe's .data section and every block the allocation
// tracker knows (all heaps, blocks up to 4 MB). tools/dump_diff.py compares groups of dumps
// ("good" vs "bad") and lists the fields that are constant inside each group but differ between
// them. Used to find state that survives the sync test wrongly (06-stage-checklist.md,
// Unforgettable axis alignment).
void request();
// Called by frame_step before each per-frame update.
void on_frame();
}  // namespace rb::state_dump
