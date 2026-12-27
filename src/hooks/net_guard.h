#pragma once

namespace rb::net_guard {
// Phase 5, step 3 (docs/notes/10-netplay-design.md): the game's network updates run once per displayed frame,
// never in a re-run frame (frame_step::rerun_frame: the re-runs of a rollback and its live frame). In a rollback
// the game's own frame (the re-run of the target) is the one that runs them. Skipped in re-run frames:
//   +0x37c1600  online session update (session vtable +0x408; task 1 via +0x3747f20): receive, pad_sync, sends
//              (+0x37bf820 and +0x37bb640: the same for the other session classes; the host runs one of them)
//   +0x3747bd0  task 2's network services (pings, the other sessions' updates)
//   +0x1f69cf0  online object update (task 2 subsystem block, timeouts)
// Also keeps the online objects in the exe's .data out of the battle heap's .data restore
// (battle_heap::keep_range): online object +0x5d75d90, online device system +0x5e05440 (its session included).
//   ini [debug] net_guard=0: off (diagnostic).
void install();
void log_stats();
}  // namespace rb::net_guard
