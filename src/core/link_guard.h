#pragma once

namespace rb::link_guard {
// Guard on FUN_1421cd800 (+0x21cd800): each frame it walks a tree of link entries (param_1+0x70),
// looks up two objects per entry by id in a hash map (param_1+0x38..+0x60) and calls vtable +0x10 of
// each object's +0x18 sub-object. The 5-round deep sync test (2026-12-17) crashed there in pass B:
// the second object's vtable was zero (destroyed). The guard repeats both lookups read-only before
// the call, logs any entry whose object isn't alive (with where the object came from) and hides
// that entry from the loop for this one call (id 0 = skipped). ini [debug] link_guard (default 1).
void install();
void set_phase(char p);  // 'A', 'B' or '-' (sync test pass, for the log)
void log_stats();
}  // namespace rb::link_guard
