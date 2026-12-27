#pragma once
#include <MinHook.h>

namespace rb::hooking {
// MinHook freezes every thread of the process for each MH_EnableHook. At startup that was 40+ freezes
// in a row while the game and the NVIDIA driver (DLSS/NGX) load DLLs. Between begin_batch() and
// end_batch(), enable() only queues the hook; end_batch() enables them all in one freeze.
void begin_batch();
// Logs how many hooks were enabled and the MH_ApplyQueued result.
void end_batch();
// MH_EnableHook, or MH_QueueEnableHook inside a batch.
MH_STATUS enable(void* target);
}  // namespace rb::hooking
