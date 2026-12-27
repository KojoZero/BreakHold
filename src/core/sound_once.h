#pragma once

namespace rb::sound_once {
// Sounds once per rollback (docs/notes/12-sound.md). Task 2 runs the sound manager's update, so a re-run frame
// started its sounds again on top of the ones already playing. Every sound started is noted with its frame; a load
// marks those of the dropped frames as unclaimed. When a frame then starts the same sound (same id, else same sound
// script) within a few frames, it gets the one already playing. A sound no frame claims plays to its end.
// Sound scripts still run in full: they draw from the gameplay random generator. ini [debug] sound_once (default 1).
void install();
void on_load();  // after ring::begin_load
void on_save();  // a new frame: gives up on sounds nobody claimed
void log_stats();
}  // namespace rb::sound_once
