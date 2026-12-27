#pragma once
#include <cstdint>
#include <vector>

#include "core/room_list.h"

namespace rb::steam_probe {
// Phase 5, step 4 research (docs/notes/10-netplay-design.md, open 6): what the game does with Steam, read-only.
// Swaps the game's cached SteamNetworking006 / SteamMatchMaking009 pointers (its context data in .data) for proxies
// that pass every call on unchanged and log a few of them. steamclient64's code is not hooked: its vtable slot
// stubs are shared between interfaces (a MinHook there caught other interfaces' calls and crashed, 2026-12-19).
//   ISteamNetworking (SteamNetworking006) SendP2PPacket: the peers the game sends to, per channel and send type
//     (counts every 10 s while sending); IDs are logged as a short hash (enough to match the two PCs' logs).
//   ISteamMatchmaking (SteamMatchMaking009): CreateLobby (type, members), JoinLobby, LeaveLobby, SetLobbyType,
//     SetLobbyData and GetLobbyData (each key's value when it changes), the lobby list filters, RequestLobbyList.
//   The room step (09-netcode.md, run 17): a hook on SteamAPI_RunCallbacks registers our own listeners for Steam's
//     lobby callbacks and logs Steam's copy of the member list, next to how often the game reads it.
//   The one thing here that isn't read-only (run 19): in a room, when the game dropped the lobby update with the new
//     member list because its join wasn't finished yet, its own handler (+0x1f24560) is called again.
//   Lines tagged [steam]. ini [debug] steam_probe=0: off.
//   Also the Steam side of the link (core/net_link.h): which room we're in and whom the game talks to.
void install();
// Short hash of a SteamID for logs.
uint32_t hash(uint64_t id);
// The real ISteamNetworking (SteamNetworking006) once proxied, else null.
void* networking();
// The room lobby we're in (created and set up as the host, or joined; its room settings "__online_si_binary_20"
// hold a room name), 0 if none.
uint64_t room_lobby();
// The lobby a match with a modded player can come from: the room we're in, else the ranked lobby we're in (made as the
// host or joined; its "__online_si_binary_20" has a kind other than 0 and no room name), 0 if neither.
uint64_t match_lobby(bool* ranked = nullptr);
// True if `id` is a member of `lobby` now (asks Steam; only valid for a lobby we're in).
bool lobby_member(uint64_t lobby, uint64_t id);
// Our opponent in a room, from the game's own player list in the lobby's data (read every 250 ms): who sits in the other
// fighter's seat at our table, and whether the room has matched us (from both being ready, before the character select,
// until the match is over).
room_list::Opponent room_opponent(uint64_t lobby);
// How many players are in `lobby` (asks Steam; only valid for a lobby we're in), -1 if unknown.
int lobby_members(uint64_t lobby);
// The players the game sent P2P packets to on channel 0 in the last `ms` milliseconds.
std::vector<uint64_t> recent_peers(unsigned ms);
// Voice chat (the game's SteamUser023 voice calls, proxied; core/voice_chat.h). Voice chat: on at the start, kept
// between lobbies; off = nothing sent or played. Microphone: off at the start and each time a lobby is created or
// joined; sends only with voice chat on (off = the recording is stopped).
bool voice_ready();  // the proxy is in place
bool voice_chat_on();
bool mic_on();
void set_voice_chat(bool on, const char* why);
void set_mic(bool on, const char* why);
}  // namespace rb::steam_probe
