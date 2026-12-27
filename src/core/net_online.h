#pragma once
#include <cstdint>

namespace rb::net_online {
// Phase 5, step 5 (docs/notes/10-netplay-design.md): rollback on the game's own netcode, between two modded
// clients in a room (net_link linked). The game's pad_sync keeps its bookkeeping (index, local input stored at
// index + delay and sent); only two answers change, and only inside pad_sync while prediction is on:
//   ready check +0x37ba9b0: also true when only the remote input of index i is missing and i is less than
//     kMaxAhead frames past the newest confirmed remote input (else the game waits, as stock);
//   ring read +0x37ba880: the remote input of i is ours: the real one once decoded from the messages (they reach
//     us through net_probe's receive hook, also the late ones the game drops), else the prediction (the newest
//     confirmed input).
// Session frame numbers (the pad_sync index) are the same on both PCs. sync_test's online mode saves every frame,
// asks take_mispredicted() after each live frame, loads and re-runs; before each re-run frame deliver() puts that
// frame's inputs into the online devices with the game's own delivery (+0x37b6c30), so the fighters read them as
// usual. Desync check: a hash of both fighters after every confirmed frame, exchanged every 30 frames over the
// side channel ([online] lines).
//   ini [debug] net_rollback=0: off (stock lockstep with a linked peer too).
void install();

// Rollback wanted now: ini on, a linked peer, an online match with one remote player, the session found.
bool wanted();
// sync_test: online mode starts / stops (records reset).
void begin();
void end();
// Prediction allowed (rollback mode) or not (settle / delay mode: the game's own answers).
void set_predict(bool on);
// Online mode running (begin() .. end()).
bool active();
// Changes whenever the session frame numbers start over (every round, and at begin()).
uint32_t epoch();
// The input delay for a round trip (ms): what leaves about 3 frames to prediction; `mode` (ini [general] rollback_mode,
// the higher of the two PCs') 1 steps it up half a frame of ping earlier, 2 a whole frame. net_link: one PC chooses for both.
int delay_for(double trip_ms, int mode);
// For the peer's log (net_link pings): 1 hooks ok, 2 online match seen, 4 rollback mode on, 8 predicting allowed.
uint8_t status();

// From net_probe's receive hook: one input message (remote player `id`, frame F, entries for F, F-1, F-2).
void on_msg(uint32_t id, uint32_t frame, const uint8_t flag[3], const uint32_t in[3], const uint8_t ops[3][4]);

// After a live frame: the session index pad_sync consumed in it (UINT32_MAX: none, the sim was held).
uint32_t take_consumed();
// The oldest session frame found mispredicted since the last call (UINT32_MAX: none).
uint32_t take_mispredicted();
// Every session frame up to this one has its real remote input (UINT32_MAX: none yet).
uint32_t confirmed_upto();
// Every session frame up to this one has its real remote input and no rollback is pending for it (a misprediction
// found but not yet taken): frames that ran only these are final (UINT32_MAX: none). Inputs only become known once
// and a misprediction is found only then, so no later rollback goes back to a frame that ran only these.
uint32_t final_upto();
// Newest session frame run on a prediction (UINT32_MAX: none).
uint32_t newest_predicted();
// Puts session frame i's inputs into the online devices (re-run frames; the target frame after the session
// update, see set_redeliver). The remote one: real if known, else the current prediction (recorded as used).
void deliver(uint32_t i);
// The next session update (the game's own frame of a rollback) is followed by deliver(i), and by putting the pause
// bit to `held` (the target frame's). pad_sync's own answer there is the live frame's: take_live_hold().
void set_redeliver(uint32_t i, bool held = false);
bool take_live_hold();
// net_guard: after the game's session update in a live frame.
void after_session_update();
// sync_test: session frame i's sim has just run (live or re-run): hash the fighters.
void frame_simulated(uint32_t i);
// sync_test: after session frame i ran (live or re-run, every mode): the battle flow is outside a round (intros, KO,
// results). There both PCs run on inputs a few frames old instead of waiting (kSceneLag).
void note_scene(uint32_t i, bool scene);
// net_link: the peer's hash of session frame i, and its session counter (S+0xe59) then.
void on_peer_check(uint32_t i, uint64_t hash, uint8_t counter);
// net_link: the peer's tags (one byte per part of the state) of session frame i.
void on_peer_parts(uint32_t i, uint64_t tags, uint8_t counter);
// net_link: how many frames the peer runs ahead of our newest input it has (at its session frame i).
void on_peer_ahead(uint32_t i, double ahead, uint8_t counter);
// net_link: the peer misses our inputs from session frame i on: answer with the ones we have (send_input).
void on_peer_want(uint32_t i, uint8_t counter);
// net_link: the peer's own input of session frame i, as its game ran it (asked for with send_want).
void on_peer_input(uint32_t i, uint32_t v, uint8_t counter);
}  // namespace rb::net_online
