#pragma once
#include <cstdint>

namespace rb::orphans {
// Diagnostic (2026-12-16, Miyabi transition mesh still drawn on the next stage after a deep sync test).
// Blocks the game allocates in a test step in heaps that aren't rolled back (not the battle heap, not a
// page_cow heap) are tagged with the ring frame; a load that drops that frame makes the ones still alive
// "orphans": pass A made them, the restored state doesn't know them, pass B made its own. Frees remove
// them, also after the test. At stop the survivors are logged by heap, caller and size, then again every
// 15 s while the set changes, so a stage change shows which outlive the stage. ini [debug] orphans=1.
void install();
void on_save();
void on_load();
void on_close();
void log_stats();
// Block p was made in a frame a load dropped and is still alive.
bool is_orphan(uintptr_t p);
// The block holding address p (anywhere inside it) was made in a step of ring frame >= frame, or is an
// orphan already: nothing the restored state holds can point into it after a load of that frame.
bool made_since(uintptr_t p, uint64_t frame);
}  // namespace rb::orphans
