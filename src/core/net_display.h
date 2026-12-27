#pragma once
#include <cstdint>

namespace rb::net_display {
// "Rollback: <n>F" at the bottom right of the fight's HUD against a modded player: the longest rollback of the last
// second. "Rollback: N/A" in a room or ranked match against a player without the mod (or with a version we can't link
// with). Written into a text box of the HUD that room matches don't use
// (docs/notes/11-network-info.md), and only shown if the game's option "display network status" is on, from a round's
// start to its KO, with the mod's version on a second line. The game's own line isn't changed. ini [debug] net_display (default 1).
void install();
// sync_test: a rollback online went `frames` frames back.
void note_rollback(uint64_t frames);
// The mod's version as the HUD shows it (also logged at startup).
const wchar_t* version();
// The ranked match screen ("Discovered an opponent.", layout 0xee89e3bb): the game empties its spare value box (pane 0x9)
// each time; this gives the text to put there instead, next to the connection picture: "(Checking...)",
// "(Rollback)" or "(Delay)" (net_link::ranked_netcode). False: leave the game's text. Called by the pane text hook.
bool match_label(uint32_t layout, int32_t index, uint32_t pane, const wchar_t* text, int32_t n, const wchar_t** out,
                 int32_t* out_n);
// [debug] ui_log: logs the panes of a layout (once per layout object, a few layouts at most).
void dump_layout(uint32_t layout, int32_t index, const char* why);
}  // namespace rb::net_display
