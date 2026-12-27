#pragma once
#include <cstdint>

namespace rb::frame_step {
// Hooks the app's per-frame update (game +0x3733f90, see docs/notes/03-sim-tick.md).
// That function turns "time to advance" (+0x560, in sim steps) into a whole number of
// steps via an accumulator, then runs the world update. We:
//  - log steps/frame statistics every 5 s;
//  - freeze: advance 0 steps per frame (render keeps going);
//  - single-step while frozen: advance exactly 1 step on the next frame.
bool install();
// True while this thread runs one of the hooked frame tasks (task 1, task 2, the step job).
bool on_sim_thread();

void toggle_freeze();
void set_frozen(bool frozen);
bool frozen();
void request_step(bool quiet = false);
// Test (Shift+F7): after the next frame's step job, run `n` more whole steps (task 1, task 2, step job)
// on that thread with the frame's arguments; logs counts and time per step.
void request_extra(int n);
// Total sim steps run since install (counted after each frame update).
uint64_t steps_done();
// Frame task 1 calls since install (every frame, menus included): the freeze watchdog watches it.
uint64_t task1_calls();
// The cloth / animation object locks held right now (owner thread, depth), for the freeze watchdog.
void log_obj_locks();

// Sim timing in the app object: game speed (+0x560; the world update's slow-motion controller
// writes it at the end of a step, docs/notes/03-sim-tick.md) and the step accumulator (+0x554).
// Both are rollback state: they decide how many steps the next frames run.
struct Timing {
  float speed = 1.0f;
  float acc = 0.0f;
};
bool get_timing(Timing& t);
bool set_timing(const Timing& t);
// Pause bit 0x100: pad_sync requests it (+0x37471c0) when it holds the sim for a missing input and clears it when it
// consumes a frame. The frame update applies the requested bits right after the session update, so a frame's steps
// depend on it. Re-run frames skip the session update: the rollback sets it to what the frame had.
bool hold_requested();
bool hold_applied();  // in the frame that ran last
void request_hold(bool on);
// Deep sync test, on the step job's thread right after the frame's step job (sync_test::after): runs one
// more whole frame (task 1 with timing `t`, task 2, the step job) with this frame's task arguments.
// Returns the steps task 1 computed (-1 if no frame's arguments are known).
int rerun_frame(const Timing& t);
// True on the thread inside rerun_frame (a re-run frame or a rollback's live frame; not the game's own frame).
bool in_rerun_frame();
// Diagnostic ini [debug] rerun_skip: how many task-2 system updates re-run frames skipped.
void log_task2_skips();
// Logs (first 20) when a save (0), load (1) or re-run frame (2) starts while the animation job FUN_14302dde0 or
// the cloth code FUN_142d89aa0 runs on some thread; log_job_overlap() prints the totals.
void note_jobs(int where);
void log_job_overlap();
// Rollback frames: how much the frame limiter was moved earlier (Ctrl+F4 progress lines).
void log_limiter_stats();
}  // namespace rb::frame_step
