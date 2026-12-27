#pragma once

namespace rb::rerun_skip {
// Phase 4 (2026-12-17): game systems left out of Ctrl+F4 re-run frames (all but the live frame) so a rollback fits
// in one displayed frame. Each listed function gets a machine-code stub that returns 0 at once when called on the
// thread its own slot names, and otherwise jumps on with every register untouched (only rax and r11, both volatile
// and not argument registers, are used). Only for functions whose callers ignore the result.
//   ini [debug] rerun_skip_fns: comma-separated RVAs (hex), skipped in every re-run frame but the live one.
//   ini [debug] rerun_skip_try: candidates for the Shift+F4 deep test. One candidate per cycle (in turn) is skipped
//   in pass B's re-run frames but the last; the fighter check and the re-run time are counted per candidate
//   (sync_test.cpp). Ctrl+F4 ignores this list.
void install();
// On the re-run thread: true before the skipped re-run frames, false before the live one.
void set_active(bool on);
// On the rollback thread, for its target frame (the game's own frame): ini [debug] target_skip_fns (comma-separated
// RVAs, may repeat rerun_skip_fns entries; default the physics world step and +0x3730180, like the re-run frames).
// The pair stretched vertices on screen once (2026-12-23) and not in three runs after. set_active(false) doesn't
// clear these: call set_target_active(false).
void set_target_active(bool on);
bool any_target();
// Deep test: which candidate the next cycle tries (-1 = none). Returns the candidate count.
int candidates();
void set_trial(int index);
int trial();
const char* candidate_name(int index);  // "+0x..." (static storage)
void log_stats();
}  // namespace rb::rerun_skip
