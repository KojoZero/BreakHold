#pragma once

namespace rb::fx_draw {
// Effect draw lists vs. several sim steps per drawn frame (2026-12-16, 05-state.md "Effect draw list
// duplicates"). The effect render functions FUN_14115bbf0 / FUN_14115c600 take the list of effect track
// blocks for the frame slot, lock each block's +0x88 spin lock (FUN_141144390), draw, then release them
// all. A block listed twice made the render thread wait on itself (picture freeze after extra steps).
// Hooks: inside one render call, a second lock of a block this call already holds is skipped (counted
// and logged). The release loop at the end tolerates an unlocked block.
bool install();
void log_stats();
}  // namespace rb::fx_draw
