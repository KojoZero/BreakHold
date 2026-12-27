#include "core/hooking.h"

#include <atomic>

#include "core/log.h"

namespace rb::hooking {
namespace {
std::atomic<bool> g_batch{false};
int g_queued = 0;
}  // namespace

void begin_batch() {
  g_queued = 0;
  g_batch = true;
}

void end_batch() {
  if (!g_batch.exchange(false)) return;
  // [diag] lines go to the file at once: a start that stops here shows where (other PC, 2026-12-25).
  RB_LOG("[diag] startup: pausing every thread to enable %d hooks", g_queued);
  const MH_STATUS st = MH_ApplyQueued();
  RB_LOG("[diag] startup: threads running again");
  RB_LOG("[hook] %d hooks enabled in one batch: %s", g_queued, st == MH_OK ? "ok" : MH_StatusToString(st));
}

MH_STATUS enable(void* target) {
  if (!g_batch.load()) return MH_EnableHook(target);
  const MH_STATUS st = MH_QueueEnableHook(target);
  if (st == MH_OK) ++g_queued;
  return st;
}
}  // namespace rb::hooking
