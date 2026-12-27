#pragma once
#include <cstdint>

namespace rb::net_probe {
// Passive observer of the game's own online netcode (docs/ROADMAP.md, Phase 5; first step: find where lockstep
// waits for the remote input and where the netcode keeps its state). Read-only: no hooks in the online path,
// nothing written to game memory.
//
// Online detection (sticky for the rest of the process once seen):
//   - a fighter with input delay (fighter +0x16aa) != 0 (0 offline, docs/notes/04-input.md);
//   - a battle player on a remote device (player -> device map at *(+0x5e1ea68), device >= 4);
//   - remote players in the online device system's session (*(*(+0x5e09500) + 0x2dd0) + 0xe74 > 0).
// A signal already true at the first check (main menu) is ignored as unreliable (logged).
// While online, the dev hotkeys that change the game (F2/F3 record/playback, F4 tests, F5 traces, F6/F7 freeze
// and step, F9/F11 snapshots, F10 scan) are refused, and a running test is stopped.
//
// Logging (ini [debug] net_probe, default 1; once online):
//   - every frame with a step count other than 1 or an interval over 25 ms (steps, game speed, accumulator,
//     pause bits, fighters' input history index, battle-flow state), a summary every 10 s;
//   - stalls: frames still running after 25 ms and 60 ms get the stacks of the frame task's, the presenting
//     and the input-read threads;
//   - the online object (*(+0x5da94d8)), the online device system (*(+0x5e09500)) and its session: which dwords
//     change, how often and how many by +1 (frame counters, sequence numbers), where each object lives (exe,
//     battle heap, page_cow heap, other), every 30 s;
//   - all threads at detection, their stacks 10 s and 60 s later.
//   - shadow mode (ini net_shadow, default 1): a read-only hook on the online input receive (+0x21bbed0) records
//     every remote input message; with what pad_sync delivers, every 10 s: how early inputs arrive, how many use
//     flag 1, and what rollback would have done with a remote input delay of 1..4 frames ([shadow] lines).
//   - once, 20 s in during a round: a 4 s write watch (data breakpoints) on the session input ring's present bytes
//     (two frames of each player slot): who writes the remote inputs and who clears them (ini net_probe_watch=1;
//     default 0); the session's vtable entries.
void install();
// frame_step: task 1 of a frame starts / the frame update returned.
void frame_start();
void frame_end(uintptr_t app);
// frame_step: frame task 2 (+0x37358b0; the online object's update runs in it) starts / returns. Online with ini
// net_probe_prof=1 (default 0), its thread is sampled about every 1 ms while inside: functions by inclusive / self
// samples and the top stacks, every 10 s.
void task2_begin();
void task2_end();
// battle_input: before the game's input read for `player` (fighter may be 0).
void input_read(int player, uintptr_t fighter);
// True once online play was detected.
bool online();
// If online: logs "[netp] <what> refused: online match" and returns true.
bool refuse(const char* what);
}  // namespace rb::net_probe
