#pragma once

namespace rb::app_queue {
// The app's deferred-callback queue (app = *+0x5dad680, vector at app+0x460 of 0x28-byte entries
// {manager table | 1 bit, 0x20 inline storage}, mutex app+0x3c0). Game code pushes callables
// (push +0x37377d0, e.g. a released area handle queues its object's destruction, +0x2a0d9a0) and
// the end of the frame update (+0x3735d90, task 1) runs and destroys them all.
// The pushers' state and the objects the callables destroy live outside the battle heap, so a load
// rolls neither back: what pass A queued stayed queued, pass B's task 1 ran it one frame early (in
// plain play the next frame's task 1 runs it) and B didn't queue it again (Miyabi: the old area's
// object was destroyed in B, its resources dropped to pending 0 at the commit, the floor's 8
// collision bodies went away; docs/notes/05-state.md).
// So: load() takes the entries pass A pushed in its step out of the queue and holds them; save()
// (the next frame, before its task 1) puts them back unless pass B pushed the same entry again.
bool install();
// Sync test, on the update thread: before phase A's step / after phase B's load.
void save();
void load();
void close();
// Loopback rollback (sync_test::toggle_net): the drain runs the queue as in plain play. Setting pass A's drain
// aside only works when a pass B follows to run it; in the loopback nothing does, so an entry set aside was
// requeued and set aside again every frame and never ran (2026-12-17: the battle task's destruction at the
// match end, stuck for 40 s, then a freeze leaving for character select).
void set_net(bool on);
void log_stats();
}  // namespace rb::app_queue
