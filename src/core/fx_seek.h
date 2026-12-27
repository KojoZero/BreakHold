#pragma once

namespace rb::fx_seek {
// Stage effect flicker under the sync test (effects blink every other frame). Effect instances live
// outside the battle heap; each step the async consumer FUN_14380ddf0 seeks a playing instance to
// frame req+0x60 through FUN_1424c9910 (instance, ctx, ?, frame, (float)frame, handle). The request
// rolls back, the instance doesn't: pass B seeks an instance pass A already moved to that frame.
// Hook: A records (instance -> frame); B skips a seek to the frame A already seeked the instance to
// (ini [debug] fx_seek_skip=1; default 0: didn't fix the flicker) and returns success. Logs the first calls of both passes.
bool install();
void on_save();  // new cycle: compare with on_load's copies, forget A's seeks
void on_load();  // right after the load: diagnostic copy, then put the saved track blocks back
void close();
// Track rollback (ini [debug] fx_tracks=1): instance+0xa0 is the instance's track block (0x1c0: current time at
// +0xec, frame-time ring at +0x38..+0x50); it advances outside the battle heap, so after B the time was 1/60 s
// behind A's. Every instance seen seeking is registered; its track block is copied at each save and written
// back at the load.
}  // namespace rb::fx_seek
