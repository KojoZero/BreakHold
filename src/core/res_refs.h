#pragma once

#include <cstdint>

namespace rb::res_refs {
// Resource reference counts across save/load (docs/notes/05-state.md "Resources").
// The game's resource manager hands out refcounted resource objects (animation assets, ...).
// Battle objects acquire and release them during sim steps, but the counts live in the resource
// objects, which aren't rolled back. A release in a step that's later rolled back can destroy an
// asset the restored state still uses (sync test crash in +0x2ddd4b0: destroyed motion node).
// While a save exists, inside the world update:
//  - releases (the two count decrements +0x89f940 / +0x89f820) are deferred: the next save
//    performs them, a load drops them (the restored state holds those references again);
//  - acquires (+0xfb0cf0 by id, +0xfb0f10, addrefs +0xfa4b20 / +0xfa4a70) are journaled: a load
//    marks them to be released at the next save (after the replay has re-taken them, so the asset
//    isn't unloaded in between); a save without a load forgets them.
// Call save/load on the update thread between sim steps, with battle_heap's.
bool install();
bool active();
void save(bool quiet = false);
void load(bool quiet = false);
// Perform pending releases and stop deferring (end of a test; no load will follow).
void close();
void log_stats();
// Diagnostic for the game's "Illegal State of Object Pointer" fatal error: record r's state and its recent
// unloads; entry: the list entry that points to it (0 if unknown).
void log_record(uintptr_t r, uintptr_t entry);
}  // namespace rb::res_refs
