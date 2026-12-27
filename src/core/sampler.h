#pragma once

namespace rb::sampler {
// Sampling profile of re-run frames (Phase 4, 2026-12-17: a re-run frame costs ~4.3 ms of game sim, which has to
// fall a lot for a 5-frame rollback to fit in one displayed frame). While a thread is between begin() and end(),
// a sampler thread suspends it every ~0.25 ms, unwinds its stack and counts every function on it (inclusive) and
// the innermost one (self). Nested begin/end count once. ini [debug] rerun_profile: 1 = on, 0 (default) = off: the
// pauses inflate what it measures, so use it for profiling runs only (read the percentages, not the times).
void begin();  // on the thread that runs the re-run frame
void end();
// Logs the top functions since the last report and resets (no-op without samples).
void report();
}  // namespace rb::sampler
