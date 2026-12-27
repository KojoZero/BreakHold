#pragma once
#include "hooks/alloc_track.h"

namespace rb::flow_objs {
// Battle-flow state objects (round in progress, KO, ...) live in heap +0x190, which isn't rolled back
// (copy-only in page_cow). Their counters advanced in both sync-test passes, so a KO counted twice
// (2026-12-15: the first KO ended the match). The objects are the alternatives of the std::variant in the
// static object +0x5e5e0c0 (see battle_heap.cpp kExeExact). Tracked by allocating caller; their bytes
// are saved at each save and written back at each load. ini [debug] flow_objs=1.
void on_alloc(const alloc_track::Event& e);  // from the sync test's allocation listener
void save();
void load();
void close();
// Between rounds online: the saved copies are dropped, the tracked objects are kept (the allocation listener runs all
// match), so the next round's first save doesn't walk every tracked block again (26 ms under the tracker lock).
void pause();
// Online, before the first round: the walk of every tracked block that the first save would do (~26 ms).
void prepare();
void log_stats();
}  // namespace rb::flow_objs
