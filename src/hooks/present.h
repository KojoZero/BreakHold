#pragma once
#include <cstdint>

namespace rb::present {
// Hooks IDXGISwapChain::Present / Present1 (found via a throwaway D3D12 swapchain).
// Phase 1 use: log which thread presents, frame pacing, and the call stack leading to Present,
// so we can walk up from the render submit to the game's main loop.
bool install();

// Log the call stack of the next Present call.
void request_stack();

// Present calls so far (any thread).
uint64_t count();
// install() hooked Present or Present1.
bool hooked();
// Thread of the latest Present call (0 before the first).
unsigned long thread_id();

// The frame's sim chain ended at `t_ms` (perf::now_ms): the next Present logs the time since (perf kSimToPresent).
void note_sim_end(double t_ms);
// A frame's task 1 started at `t_ms`: the next Present logs the time since (perf kTlPresent).
void note_frame_start(double t_ms);
}  // namespace rb::present
