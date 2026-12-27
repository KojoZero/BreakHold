#pragma once

namespace rb::watch_stream {
// The inputs the game sends to a match's spectators (docs/notes/13-spectators.md). Stock sends each frame's inputs in
// that frame. With rollback on they may still be predictions, and a sent frame can't be corrected. So while online
// rollback runs, frames are recorded as stock does, but sent once no load can go back to them (~11 frames later).
// Nothing here changes what the players see or send to each other. Switch: ini [debug] watch_stream (default 1).
void install();
// A frame was loaded (after ring::begin_load): the recorded frames from it on are dropped; their re-runs record them again.
void on_load();
// A re-run frame reached the point where the game's own frame would send (between tasks 1 and 2; net_guard keeps the
// game's sender from running there).
void rerun_task2();
void log_stats();
}  // namespace rb::watch_stream
