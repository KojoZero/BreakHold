#pragma once

namespace rb::rng_watch {
// The game's shared Mersenne Twister: state at +0x5e41dd0 in the exe's .data (index dword, then the
// twister words), reached through the pointer at +0x5e43158 (FUN_14391df30 seeds it; battle code such as
// +0x3965720, +0x39895f0, +0x3addc00, +0x37f1b80 draws from it). Generator FUN_1426b98e0 (+0x26b98e0).
// Per sync-test cycle: a hash of the state at the start and end of pass A and pass B, and the draws
// through +0x26b98e0 per pass with their callers. Logs cycles where they differ (2026-12-17: are the
// remaining divergences the CPU's random choices?). ini [debug] rng_watch (default 1).
void install();
// Rollback of the state (2026-12-17 run: B started at A's end index in every cycle where A drew, 197 of
// 2774; the draws are inlined, not through +0x26b98e0). Per ring slot; ini [debug] rng_restore (default 1).
// Draw sites: a hardware write watch (data_watch, one debug register) on the index dword records a 5-frame
// stack per draw in each pass; cycles whose draws differ are logged, and the stop report lists the call
// sites that drew in one pass only (2026-12-17 training run: A drew 1-3 more numbers than B in 60 of 1078
// cycles). ini [debug] rng_index_watch (default 1).
void save();  // after ring::begin_save
void load();  // at a load (ring::load_slot)
void a_start();  // after the cycle's first save
void a_end();    // after pass A's last frame
void b_start();  // after the load
void b_end();    // after pass B's last frame (before the comparison)
void log_stats();
}  // namespace rb::rng_watch
