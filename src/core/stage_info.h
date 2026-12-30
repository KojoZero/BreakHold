#pragma once
#include <cstdint>

namespace rb::stage_info {
// The loaded stage, as the game's stage scripts see it: their native get_stage (+0x3a2cc50) returns
// the first dword of the stage area manager's current area, **(*(exe+0x5e6a5d0) + 0x708). A stage
// with several areas (A.P.O.'s fall) changes it mid-match. 0 = no area (menus, loading).
// docs/notes/16-stage-id.md.

// Reads it now (guarded). False if there's no area or a read faults.
bool read(uint32_t& id);
// The stage name for an ID seen in runs, or "unknown stage or area".
const char* name(uint32_t id);
// Once per displayed frame, on the game's thread (frame task 1): logs the ID when it changes.
void on_frame();
// Logs the current ID and the last one seen, for match starts and the game's fatal error.
void log_now(const char* when);
}  // namespace rb::stage_info
