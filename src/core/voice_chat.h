#pragma once

namespace rb::voice_chat {
// Voice chat in a room's lobby, while its controls list (bottom left) is shown, where the entries are added: LB turns voice
// chat on and off (off: nothing sent or played), RB the microphone (off each time a lobby is created or joined; can't be
// on with voice chat off). The switches themselves are in core/steam_probe.cpp, on the game's SteamUser023 voice calls.
// ini [debug] voice_mute=0: neither.
void install();
// Frame task 1 (every frame, menus included; game thread): reads RB.
void tick();
}  // namespace rb::voice_chat
