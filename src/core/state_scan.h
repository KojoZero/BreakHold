#pragma once

namespace rb::state_scan {
// Phase 3 state map: which memory does one sim step write?
// Freezes the sim (frame_step), hashes every private writable page plus the exe's writable
// sections, then alternates idle intervals (frozen: only render/audio/UI threads write) with
// single-step intervals. Pages that change across steps but never while idle are sim state.
// Writes a full report to <data_dir>\state_scan_<n>.txt and a summary to the log.
// Blocks the calling thread for several seconds. Run it in a match (hold buttons to make
// the fighters act during the steps).
void run(int rounds = 8);
}  // namespace rb::state_scan
