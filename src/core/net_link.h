#pragma once
#include <cstdint>

namespace rb::net_link {
// Phase 5, step 4 (docs/notes/10-netplay-design.md, "Handshake and side channel"): our own messages between two
// modded clients, over the game's Steam P2P session (SteamNetworking006) on a channel the game never reads
// (kChannel; the game uses 0 and 1). Nothing here changes the game.
//
// Only in a room or a ranked lobby (steam_probe::match_lobby(): one we host or joined), and only with the players the
// game itself sends to on channel 0 who are members of that lobby. Never with anyone the game doesn't talk to. In a
// ranked lobby (no player list, one match) the delay is measured from the link.
//   Handshake: HELLO (protocol, game build, mod build) about once a second, reliable, at most kMaxHellos per peer
//   and room (a stock peer never reads the channel: a few queued packets, nothing else). A HELLO is answered with
//   an ACK. Linked = the peer's HELLO had our protocol and game build, and it acknowledged ours. Then a PING every
//   second (round trip, logged every 10 s), more often while the input delay is being chosen. Packets from anyone but a current peer are dropped.
//   Several players in a room can be linked, but only the match opponent counts: who sits in the other fighter's seat at
//   our table (steam_probe::room_opponent), or the only other player if the room's list can't tell. "The linked peer"
//   below is that one. An opponent without the mod: none, so the match stays stock whoever else has it.
//   A peer that leaves or restarts and comes back while we stay in the room gets our HELLO again.
//   ini [debug] net_link=0: off. Lines tagged [side].
void install();
// The linked match opponent (SteamID) and the last round trip, or 0 / -1 if none.
uint64_t linked_peer();
// The ranked opponent's netcode, for the match screen's label: 0 no ranked opponent, 1 still checking (no answer to our
// HELLO yet), 2 rollback (linked), 3 delay (no answer within kNetcodeWaitMs of first seeing it, or a mod we can't link with).
int ranked_netcode();
// Counts the delay choices started: one per link and one per match the room makes with the linked peer.
uint32_t choice_number();
double rtt_ms();
// The input delay both PCs use with the linked peer, and the round trip it was chosen from. One PC chooses it for both
// a few seconds after the room has matched the two players (before the character select), anew for every match. Waits up to wait_ms if it isn't there yet; -1: none came.
int agreed_delay(double& trip_ms, unsigned wait_ms);
// What our game got, told to the peer; both logs say whether the two are the same.
void send_used(int delay);
// net_online, game thread, when a round's session starts (the game's session start asks for its delay): the delay both
// PCs agreed for this round instead of the one they had, and its round trip; -1: keep it. While the delay is above
// kRechooseAbove (6) frames, the delay was chosen during a lasting spike: the leading PC measures again during the round
// and proposes the new delay for the next round's start (REDELAY); the other takes it only if it hasn't started that
// round yet (REDELAY_ANSWER yes). The leader waits up to 3 s at that start for the answer; without one it keeps its delay.
int round_start(double& trip_ms);
// net_online: our fighters hash of session frame `frame` to the linked peer (reliable; any thread).
void send_check(uint32_t frame, uint64_t hash, uint8_t counter);
// net_online: one byte per compared part of the state (health, clock, ...) of that frame, same way.
void send_parts(uint32_t frame, uint64_t tags, uint8_t counter);
// net_online: how many frames we run ahead of the linked peer's newest input (unreliable: the next one replaces it).
void send_ahead(uint32_t frame, double ahead, uint8_t counter);
// net_online: ask the linked peer for its inputs from session frame `frame` on (unreliable: asked again until they come).
void send_want(uint32_t frame, uint8_t counter);
// net_online: our input of session frame `frame`, answering a WANT (unreliable).
void send_input(uint32_t frame, uint32_t input, uint8_t counter);
}  // namespace rb::net_link
