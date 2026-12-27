#pragma once

namespace rb::aux_heap {
// Sim allocations that would land in the shared general heap at memory manager +0x1470 (256 MB:
// cloth, animation graphs, effects, ...; docs/notes/05-state.md "Aux heap"). That heap can't be
// rolled back, so:
//  - redirect: allocations in +0x1470 made on a thread inside the world update (+0x2836300) go
//    to the battle heap instead, so they roll back with it (whole-heap snapshot, allocator state
//    included). Frees/reallocs of those blocks through +0x1470 are routed back to the battle heap.
//  - hold: between a save and the next save, frees of older +0x1470 blocks from inside the world
//    update are held back (the block stays allocated), so state restored by a load never points at
//    freed memory. The next save frees them for real; a load gives them back to the game.
// Needs alloc_track. Call save/load on the update thread between sim steps, with battle_heap's.
// aux_redirect: also redirect/hold heap +0x1470 (ini aux_heap=1, off by default: it crashed sooner,
// 05-state.md). The heap +0x190 hold (sim frees in a test step) is always installed.
bool install(bool aux_redirect);
bool active();
// The +0x1470 redirect into the battle heap (ini aux_heap=1) is on. active() is true without it too (the holds).
bool redirect_on();
void save(bool quiet = false);
void load(bool quiet = false);
// Sync test stopped: held frees are done, no hold until the next save.
void close();
void log_stats();
}  // namespace rb::aux_heap
