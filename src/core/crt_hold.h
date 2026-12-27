#pragma once

namespace rb::crt_hold {
// The game's C runtime heap (static CRT: new/malloc/delete/free end in the exe's KERNEL32 HeapAlloc /
// HeapFree / HeapReAlloc imports). None of it is rolled back. 2026-12-16, deep sync test in a stage
// intro: pass A destroyed an object in heap +0x190 (that hold puts the block's contents back on a
// load), its destructor freed its std::list nodes to the CRT heap, the load brought the object back
// with its list pointing at them, and pass B read a node that held string bytes by then (crash at
// +0x398a3a1).
// So, like heap +0x190: frees on the sim thread in a test step, of blocks older than the save, are
// held. A save frees those older than the window for real; a load of frame j gives back those of
// frames >= j (the restored state owns them again) and keeps the older ones held. Blocks allocated
// since the save (or load) are freed normally.
// Patches the exe's import slots; call from the init thread (not DllMain).
bool install();
void save();
void load();
void close();  // sync test stopped: every held free is done
void log_stats();
}  // namespace rb::crt_hold
