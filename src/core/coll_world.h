#pragma once

namespace rb::coll_world {
// Stage collision world (docs/notes/05-state.md "Collision world"): bodies are added with
// FUN_1410897f0(world, body, flag) and removed with FUN_141089aa0(world, body); area objects switch
// theirs on/off (+0x39b7ef0 / +0x39b7e60) when the stage changes area. The world lives outside the
// battle heap, so a load doesn't undo adds/removes made in rolled-back frames.
// Diagnostics for now: logs each add/remove with the sync-test phase and where world/body live, and
// skips a remove with a null world (the A.P.O. replay crash) so the run continues.
bool install();
void set_phase(char phase);
// Current sync-test phase: 'A', 'B' or '-' (not testing).
char phase();
// Diagnostic: plain-play removes are logged (200 lines) from the last call of this (a sequence start).
void reset_plain_log();
void log_stats();
// The loopback rollback (Ctrl+F4) has no A/B phases: it calls these after each save / after each load / when
// its saves stop (round end, stop). Same work as set_phase('A' / 'B' / '-'): without them a rollback across a
// rigid-body attach/detach (the KO) left obj+0x2a8 on a body the load had undone (crash +0x3035a7f, 2026-12-17).
void net_saved();
// Online, before the first round: list the collision objects now (a walk of every tracked block, ~26 ms), not at
// the round intro's first save.
void net_prepare();
void net_loaded();
// net_loaded in two parts, for a load that runs the first on the save worker next to battle_heap::load_frame:
// bodies + collision objects (both in the collision objects' own heap, +0x1470; nothing else touched, no timing
// lines, safe on another thread once ring::begin_load ran), then the slab allocators and page pools.
void net_loaded_objects();
void net_loaded_rest();
void net_close();
}  // namespace rb::coll_world
