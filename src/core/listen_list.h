#pragma once

namespace rb::listen_list {
// Global listener list of the sequence/axis system (2026-12-16, Miyabi transition then exit to the menu,
// crash 0xc0000409 in the CRT abort via _purecall). Head pointer at exe +0x7eff458 (.data); nodes are
// {vtable, next} embedded in listener objects (make_shared by FUN_142abed10, called from FUN_142abcd90),
// linked at the head by FUN_142abc4a0 / FUN_142abed10, unlinked by the base destructor FUN_142abc4e0,
// which also resets the vtable to the base +0x4d8f100 (slot +8 = _purecall +0x36551b4). Walkers call
// slot +8 of every node (e.g. the destructor FUN_142abbcf0 at +0x2abbd3b).
// In a deep sync test pass A can destroy a listener (unlinking it) while a load puts the previous node's
// next pointer back from the rolled-back heap, but not the listener's reference count: the dead node is
// linked again and never destroyed again, and the next walk calls _purecall.
// fix() unlinks every node that has the base vtable; call it after a load and when the test stops.
void fix(const char* when);
void log_stats();
}  // namespace rb::listen_list
