#pragma once

namespace rb::threads {
// Log every thread in the process: id, name, start address (module+RVA), CPU time,
// sorted by CPU time. The game-loop thread is usually the busiest one starting in the game's exe.
void log_all();
// Shift+F8 (for freezes): every thread's call stack (24 frames) and CPU time. Each thread is suspended
// only while its context and stack are read; nothing is allocated or logged while one is suspended.
void log_stacks();
}  // namespace rb::threads
