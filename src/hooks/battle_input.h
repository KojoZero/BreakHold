#pragma once
#include <cstdint>

namespace rb::battle_input {
// Hooks the per-step, per-fighter input read (game +0x3a388c0, docs/notes/04-input.md).
// The game lets an override replace a fighter's input for one step: fighter+0x16ae (0xffff = none).
//  - record (F2 arms): from round start, store each fighter's final input (fighter+0x16ac) per step,
//    plus a per-step checksum of both fighter objects (4 KB chunks);
//  - playback (F3 arms): from round start, write the recorded input into the override slot and
//    compare checksums step by step; logs the first differing step and which chunks differ.
// "Round start" = the first input read after >= 0.5 s without reads (reads only run while the
// fighters exist, so this is the first step of the round intro). Don't skip the intro.
bool install();

void toggle_record();    // F2
void toggle_playback();  // F3

// Sync test support: sync_capture() = during the next step, remember each device-controlled
// fighter's final input; sync_replay() = during the next step, force those inputs through the
// override slot; sync_end() = back to normal.
void sync_capture();
void sync_replay();
void sync_end();
// Deep sync test: the inputs a capture step saw, and a replay of given inputs (several frames per pass).
// ring: the input-delay history u16 fighter+0x1688[16] and its index +0x16a8 after pass A's read. The game
// pushes the live device input there before the override applies, so pass B's replay left the pad's state of
// the re-run moment in it (2026-12-17 training run: 1167 of 2639 steps differed only there). Pass B logs a
// differing ring and puts A's back (ini [debug] input_ring_replay, default 1).
struct SyncInputs {
  uint16_t in[2] = {};
  bool valid[2] = {};
  uint16_t ring[2][17] = {};  // [16] = index word +0x16a8
  bool ring_valid[2] = {};
};
SyncInputs sync_captured();
void sync_replay(const SyncInputs& in);

// Loopback rollback (fake latency, sync_test Ctrl+F4): during the next step(s), force `remote`'s input to
// `value` through the override slot (not while its input is disabled) and remember what its device sent (the
// value the read pushes into the history ring, the input the game would have used at delay 0) and what was
// used; the other fighter's final input is captured, and forced to `local` if local >= 0 (re-run frames).
// Both fighters' history slot of the step gets the final input. net_captured() returns them; sync_end() ends it.
void net_frame(int remote, uint16_t value, int local = -1);
struct NetInputs {
  uint16_t local = 0, remote_device = 0, remote_used = 0;
  bool local_valid = false, remote_valid = false;
};
NetInputs net_captured();

// Fighter object last seen by the input read for player 0/1 (0 if none yet). Any thread.
uintptr_t fighter(int player);

// Per-fighter input reads since install (one per fighter per sim step).
uint64_t reads();
void log_sync_stats();
}  // namespace rb::battle_input
