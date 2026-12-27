#pragma once

namespace rb::setup_watch {
// Lazy setup FUN_140faec80 (+0xfaec80, prologue 48 89 54 24 10 53 56 57 41 55 41 57): `obj+0x1e0` holds flags; bit 0x40000 = setup still
// to do. Then it sets 0x20000 (busy), sets the object up (dependencies via +0x89fe0c) and clears both. The crash of
// 2026-12-17 (+0x319ac27, null read) came from there, called by the fighter-side FUN_143a12060 (+0x3a1232e). Logs
// each setup that runs during a sync test: pass, frame, caller, object (and where it lives), flags; and counts
// per pass. ini [debug] setup_watch (default 1).
void install();
void set_phase(char p);
void log_stats();
}  // namespace rb::setup_watch
