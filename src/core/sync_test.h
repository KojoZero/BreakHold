#pragma once
#include <cstdint>

namespace rb::sync_test {
// Phase 3 exit test (docs/ROADMAP.md): is save -> step -> load -> step with the same inputs
// bit-identical? Runs over pairs of frames while active:
//   frame A: battle_heap::save + sim timing, record device fighters' inputs, run the frame at the
//            game's own speed (frames that run 0 steps, e.g. in slow motion, just retry), copy heap
//            + exe windows;
//   frame B: battle_heap::load + timing, force the recorded inputs, run the frame (same step count
//            expected), compare heap and timing with A's.
// The game continues from B (so it runs at half speed). Differences are grouped by
// (block size, allocating caller, offset in block) for the heap and by RVA for exe globals and
// logged: details for the first mismatching steps, a summary every ~10 s and at the end.
// Don't use F9/F11 while it runs.
// depth: frames per pass (1 = save, step, load, re-step; N = N frames saved and stepped, then the first
// loaded and all N re-run in one displayed frame).
void toggle(int depth = 1);
// Loopback rollback with fake latency (Ctrl+F4; ini [debug] net_delay, net_remote): every frame saved, the
// remote player runs on predicted input, its real input arrives net_delay frames late and a misprediction
// rolls back and re-simulates. Not together with toggle().
void toggle_net();
bool active();
// Requests every test off (no-op if none is requested); true if one was. For online matches (core/net_probe.h).
bool stop_all();
// Loopback rollback (Ctrl+F4) requested or running.
bool net_on();
// Online rollback running; and with frames saved (rollback mode or settling: a load may go back to ring::oldest()).
bool online_rollback();
bool online_saves();
// Frame task 1 start (game thread): online rollback wanted now? (net_online::wanted)
void poll_online();
// Adds `ms` to the per-module save/load time `name` (a string literal: keyed by pointer), logged with the
// "[perf] save/load modules" line. Save/load thread only.
void mod_time(const char* name, double ms);

// Called by frame_step around the frame update when not frozen.
// before(): true = this frame is a test frame (state saved or loaded); after(steps) with the
// steps that ran.
bool before();
void after(int steps);
// True while a test frame's update (save/load + step) is running.
bool in_step();
// True while the loopback rollback re-simulates (from its load to the start of the live frame).
bool in_rerun();
// True if the latest frame started a loopback rollback (set by its load, cleared when the next frame starts).
bool frame_rolled_back();
// This frame's rollback: estimated ms its re-run frames and live frame will take after the step job (0: none).
double pending_rerun_ms();
// The frame limiter let this frame's sim go on, `late_ms` past its slot (0 on time, < 0 unknown). Online: counted by
// the previous frame's rollback depth, and the time splits this frame's rollback into its limiter wait and target frame.
void note_release(double late_ms);
// True if the heap block at `p` (exact start, outside the battle heap) was allocated in a test step
// since the last save and is still live.
bool born_in_cycle(uintptr_t p);
// Thread running the current test step (0 if none yet).
unsigned long step_thread();
// Log the allocations outside the battle heap of the next `cycles` A/B cycles (diagnostics).
void relog_events(int cycles);
}  // namespace rb::sync_test
