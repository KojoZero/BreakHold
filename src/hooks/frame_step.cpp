#include "hooks/frame_step.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <atomic>
#include <mutex>
#include <utility>
#include <array>
#include <cstdint>
#include <iterator>

#include "core/build.h"
#include "hooks/alloc_track.h"
#include "core/page_cow.h"
#include "core/battle_heap.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/fx_draw.h"
#include "core/perf.h"
#include "core/sampler.h"
#include "core/snapshot.h"
#include "core/stage_info.h"
#include "core/state_dump.h"
#include "core/sync_test.h"
#include "core/watch_stream.h"
#include "core/net_probe.h"
#include "core/threads.h"
#include "core/voice_chat.h"
#include "hooks/battle_input.h"
#include "hooks/input_probe.h"
#include "hooks/present.h"
#include "hooks/world_update.h"

namespace rb::frame_step {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
constexpr uintptr_t kRvaFrameUpdate = 0x3733f90;  // app per-frame update
constexpr uintptr_t kRvaAppGlobal = 0x5dad680;    // global holding the app/system object pointer
// Second per-frame app task: runs the step's second half (scene update via +0x37358b0) with the
// step count the frame update computed (+0x548). The sync test brackets both.
constexpr uintptr_t kRvaFrameTask2 = 0x3737d30;
// Step job (scheduled, +0x3745ef6): drains the app's callback queue (app+0x490) and runs the
// world update through +0x3734b90.
constexpr uintptr_t kRvaStepJob = 0x3734510;
constexpr uint8_t kStepJobPrologue[24] = {0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
                                          0x48, 0x81, 0xEC, 0x20, 0x02, 0x00, 0x00, 0x48, 0xC7, 0x84, 0x24, 0xB0};
constexpr uint8_t kFrameTask2Prologue[20] = {0x40, 0x53, 0x56, 0x57, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00,
                                             0x00, 0x48, 0xC7, 0x44, 0x24, 0x50, 0xFE, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kFrameUpdatePrologue[32] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24,
    0xC0, 0x48, 0x81, 0xEC, 0x40, 0x01, 0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x68, 0xFE, 0xFF, 0xFF};

// Fields of the app object (param_1 of the frame update).
constexpr uintptr_t kOffPauseApplied = 0x510;    // uint32 pause bits currently in effect
constexpr uintptr_t kOffPauseRequested = 0x514;  // uint32 pause bits requested
constexpr uintptr_t kOffSteps = 0x548;           // int32  whole sim steps to run this frame
constexpr uintptr_t kOffAccumulator = 0x554;     // float  fractional step carry
constexpr uintptr_t kOffDt = 0x558;              // float  steps to advance this frame (0 when paused)
constexpr uintptr_t kOffDtSource = 0x560;        // float  copied into +0x558 each frame

template <class T>
T& field(uintptr_t obj, uintptr_t off) {
  return *reinterpret_cast<T*>(obj + off);
}

using FrameUpdate_t = void(__fastcall*)(uintptr_t app, uintptr_t a2, uintptr_t a3, uintptr_t a4);
FrameUpdate_t g_orig = nullptr;
using FrameTask2_t = void(__fastcall*)(uintptr_t app, uintptr_t a2, uintptr_t a3);
FrameTask2_t g_orig_task2 = nullptr;
// This frame's task arguments, for re-running steps (run_extra).
uintptr_t g_args1[4] = {}, g_args2[3] = {}, g_args_job[4] = {};
std::atomic<int> g_extra{0};
std::atomic<int> g_fx_report{0};
bool g_task2_hooked = false;
std::atomic<bool> g_in_task1{false};
std::atomic<uint64_t> g_task1_calls{0};  // frame task 1 runs (the freeze watchdog, dllmain.cpp)
std::atomic<bool> g_await_task2{false};  // a sync test frame ran task 1; waiting for task 2
// ...then for the step job, which runs after task 2 and drains the app's callback queue
// (app+0x490: the async manager's consumer among them); after() runs when it ends.
std::atomic<bool> g_await_job{false};
bool g_step_job_hooked = false;
std::atomic<int32_t> g_sync_steps{0};
int g_order_logged = 0;

std::atomic<bool> g_in_task2{false};
// Order of the frame's tasks for the first frames after the sync test turns on (diagnostic).
std::atomic<int> g_trace{0};
std::atomic<bool> g_serial_batch{false};  // a re-run frame ran in this displayed frame: its animation batch is a catch-up one
std::atomic<uint32_t> g_disp_frame{0};  // displayed frames (task 1 calls)
constexpr int kTraceMax = 600;  // lines per sync test start (a depth-6 cycle with its cloth / animation calls)
void trace(const char* what) {
  if (!sync_test::active()) {
    g_trace = 0;
    return;
  }
  if (g_trace.fetch_add(1) < kTraceMax)
    RB_LOG("[order] %s (thread %lu, %s)", what, GetCurrentThreadId(), sync_test::in_step() ? "in a test step" : "outside");
}
// Same trace for cloth / animation calls (2026-12-16, cloth stretching in the deep test): where each one falls
// relative to the tasks, the load and the re-run frames. `rerun` = threads inside rerun_frame right now.
void trace_job(const char* what, uintptr_t obj, int rerun, bool inline_rerun) {
  if (!sync_test::active()) return;
  if (g_trace.fetch_add(1) < kTraceMax)
    RB_LOG("[order] %s %llx (thread %lu, %s, re-run running %d%s)", what, (unsigned long long)obj, GetCurrentThreadId(),
           sync_test::in_step() ? "in a test step" : "outside", rerun, inline_rerun ? ", inside it on this thread" : "");
}
using StepJob_t = void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
StepJob_t g_orig_step_job = nullptr;
// Depth of frame tasks (task 1, task 2, step job) running on this thread: the job system may run
// them on different worker threads.
thread_local int t_sim_depth = 0;
// Game sim time of the current frame (task 1 + task 2 + step job), recorded when the next frame starts.
std::atomic<double> g_frame_sim_ms{0};
std::atomic<int32_t> g_frame_steps{0};
void add_sim(double ms) {
  double cur = g_frame_sim_ms.load();
  while (!g_frame_sim_ms.compare_exchange_weak(cur, cur + ms)) {
  }
}
struct SimScope {
  SimScope() { ++t_sim_depth; }
  ~SimScope() { --t_sim_depth; }
};
void run_extra(int k, uintptr_t app, uintptr_t a2, uintptr_t a3, uintptr_t a4);
bool g_frozen_flag();

// Frame budget timers (perf kChain/kInterval): when the current frame's task 1 started, and whether the last
// finished frame rolled back.
std::atomic<double> g_t_frame_start{0};
std::atomic<bool> g_last_rb{false};
std::atomic<double> g_tl_start{0};  // the current frame's task 1 start, for the timeline marks (not cleared)
// A timeline mark for a frame that didn't roll back (rollback frames: the chain timers only).
void tl_mark(perf::Id id) {
  const double t0 = g_tl_start.load();
  if (t0 > 0 && !sync_test::frame_rolled_back()) perf::add(id, perf::now_ms() - t0);
}

// Frame limiter (FUN_1431f8d20, 02-frame-loop.md): waits until 1/rate s since the last frame's timestamp
// (*(param_1[0xc]+0x20) +0, QueryPerformanceCounter ticks), then computes the frame's dt from that timestamp. On a
// rollback frame its re-run frames run after the step job, where ~1.5 ms is left before the next frame: the stored
// timestamp is moved back by the time they'll need (sync_test::pending_rerun_ms), so task 2 and the step job run that
// much earlier. Never by more than the wait left, so dt stays one frame. The same ticks go back on at the next call
// (settle_limiter), so the frames after keep the original cadence (60 fps). ini [debug] rb_pull_limiter
// (default 1); rb_pull_max (default 1) pulls all the wait left instead of the estimate.
constexpr uintptr_t kRvaLimiter = 0x31f8d20;
constexpr uint8_t kLimiterPrologue[20] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41,
                                          0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xC8, 0x00, 0x00, 0x00};
constexpr uintptr_t kRvaClockGlobal = 0x5d508c0;  // +0x12 byte: QPC clock (else clock()); +0x18: ticks per second
using Limiter_t = void(__fastcall*)(uintptr_t*, uintptr_t);
Limiter_t g_orig_limiter = nullptr;
struct PullStats {
  std::atomic<uint64_t> frames{0}, pulled{0}, capped{0}, no_wait{0}, during_task1{0};
  std::atomic<double> asked_ms{0}, pulled_ms{0};
} g_pull;
// No C++ objects here (__try).
// Returns the ticks the stored timestamp was moved back.
uint64_t pull_limiter(uintptr_t* job, double want, bool max_pull) {
    uint64_t pulled = 0;
    __try {
      const uintptr_t clk = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaClockGlobal));
      const uintptr_t obj = job[0xc] ? *reinterpret_cast<const uintptr_t*>(job[0xc] + 0x20) : 0;
      if (clk && obj && *reinterpret_cast<const uint8_t*>(clk + 0x12)) {
        const uint64_t freq = *reinterpret_cast<const uint64_t*>(clk + 0x18);
        const int rate_raw = *reinterpret_cast<const int*>(obj + 0x30);  // puVar3[6]
        const uint64_t rate = rate_raw > 0 ? static_cast<uint64_t>(rate_raw) : 1;
        auto& last = *reinterpret_cast<uint64_t*>(obj);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const uint64_t interval = freq / rate;
        const uint64_t n = static_cast<uint64_t>(now.QuadPart);
        // Left of the wait (keep 0.2 ms so dt can't exceed one frame), and what the re-runs need beyond the ~1.5 ms
        // the frame has after its step job anyway.
        const double tick_ms = 1000.0 / static_cast<double>(freq);
        const double left_ms = n >= last && n - last < interval ? static_cast<double>(interval - (n - last)) * tick_ms : 0.0;
        const double need_ms = want - 1.0;
        // Max mode (ini rb_pull_max, default 1): everything left. With the repay below that costs nothing (the next
        // frame still waits for its own time), and the re-runs get all the time there is; the estimate only decides
        // the "capped" count (a frame that probably ran over).
        double pull_ms = max_pull || need_ms > left_ms - 0.2 ? left_ms - 0.2 : need_ms;
        if (left_ms <= 0.2) ++g_pull.no_wait;
        if (need_ms > left_ms - 0.2) ++g_pull.capped;
        if (pull_ms > 0) {
          pulled = static_cast<uint64_t>(pull_ms / tick_ms);
          last -= pulled;
          ++g_pull.pulled;
          g_pull.pulled_ms = g_pull.pulled_ms.load() + pull_ms;
        }
        g_pull.asked_ms = g_pull.asked_ms.load() + need_ms;
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      pulled = 0;
    }
    return pulled;
}
// Puts the ticks pulled earlier back on the stored timestamp, so the next frame waits for the original cadence. Without
// this every pull shifted all later frames earlier for good (~62-63 fps during rollback play, run of 2026-12-18).
// Done at the next call, and never past the current time: the limiter doesn't wait at all for a timestamp in the
// future (its loop needs last < now). Until 2026-12-20 the ticks went on right after the call, so when the re-runs were done
// before the repaid time the wait was skipped and the time lost: the PC with the faster re-runs ran at up to 62.8 fps, ahead
// of the other one, and did nearly all the rollbacks (runs 27, 28). What doesn't fit stays owed.
uint64_t g_owed = 0;        // ticks
uintptr_t g_owed_obj = 0;   // the limiter's state they belong to
std::atomic<uint64_t> g_owed_early{0};
void settle_limiter(uintptr_t* job) {
  if (!g_owed) return;
  __try {
    const uintptr_t obj = job[0xc] ? *reinterpret_cast<const uintptr_t*>(job[0xc] + 0x20) : 0;
    if (!obj || obj != g_owed_obj) {
      g_owed = 0;
      return;
    }
    auto& last = *reinterpret_cast<uint64_t*>(obj);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const uint64_t n = static_cast<uint64_t>(now.QuadPart);
    const uint64_t room = n > last + 1 ? n - last - 1 : 0;
    const uint64_t give = g_owed < room ? g_owed : room;
    if (give < g_owed) ++g_owed_early;
    last += give;
    g_owed -= give;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_owed = 0;
  }
}
void owe_limiter(uintptr_t* job, uint64_t ticks) {
  __try {
    const uintptr_t obj = job[0xc] ? *reinterpret_cast<const uintptr_t*>(job[0xc] + 0x20) : 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const uint64_t most = static_cast<uint64_t>(f.QuadPart) / 60;  // never owe more than a frame
    g_owed = g_owed + ticks < most ? g_owed + ticks : most;
    g_owed_obj = obj;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_owed = 0;
  }
}
// How far past its slot (the stored timestamp + one frame) the limiter is entered: > 0 means it won't wait, and the
// frame starts late by that much. After settle_limiter (the slot of the original cadence), before a pull. -1: unknown.
double limiter_late_ms(uintptr_t* job) {
  __try {
    const uintptr_t clk = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaClockGlobal));
    const uintptr_t obj = job[0xc] ? *reinterpret_cast<const uintptr_t*>(job[0xc] + 0x20) : 0;
    if (!clk || !obj || !*reinterpret_cast<const uint8_t*>(clk + 0x12)) return -1;
    const uint64_t freq = *reinterpret_cast<const uint64_t*>(clk + 0x18);
    const int rate_raw = *reinterpret_cast<const int*>(obj + 0x30);
    if (!freq) return -1;
    const uint64_t interval = freq / (rate_raw > 0 ? static_cast<uint64_t>(rate_raw) : 1);
    const uint64_t last = *reinterpret_cast<const uint64_t*>(obj);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const uint64_t n = static_cast<uint64_t>(now.QuadPart);
    return n > last + interval ? static_cast<double>(n - last - interval) * 1000.0 / static_cast<double>(freq) : 0.0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return -1;
  }
}
void __fastcall hook_limiter(uintptr_t* job, uintptr_t ctx) {
  static const bool on = config::get_int(L"debug", L"rb_pull_limiter", 1) != 0;
  static const bool max_pull = config::get_int(L"debug", L"rb_pull_max", 1) != 0;
  const double want = sync_test::pending_rerun_ms();
  uint64_t pulled = 0;
  settle_limiter(job);
  const double late = limiter_late_ms(job);
  if (on && want > 0) {
    ++g_pull.frames;
    if (g_in_task1.load()) ++g_pull.during_task1;  // would mean the limiter doesn't follow task 1
    pulled = pull_limiter(job, want, max_pull);
  }
  g_orig_limiter(job, ctx);
  if (pulled) owe_limiter(job, pulled);
  sync_test::note_release(late);
}

// Frame budget experiment (ini [debug] task1_spin_test=1): a busy wait at the end of task 1, a different length
// every 10 s report window, to see whether the idle time before task 2 (~12 ms in battle) absorbs extra work.
constexpr double kSpinSteps[] = {0, 3, 6, 9, 11, 13};
int g_spin_idx = -1;  // -1: off
void budget_next_spin() {
  static const bool on = config::get_int(L"debug", L"task1_spin_test", 0) != 0;
  if (!on) return;
  g_spin_idx = (g_spin_idx + 1) % static_cast<int>(std::size(kSpinSteps));
  RB_LOG("[budget] task 1 busy wait %.0f ms per frame for the next report window", kSpinSteps[g_spin_idx]);
}
void budget_spin() {
  if (g_spin_idx <= 0 || sync_test::net_on() || sync_test::active()) return;
  const double end = perf::now_ms() + kSpinSteps[g_spin_idx];
  while (perf::now_ms() < end) YieldProcessor();
}

// What runs in the gap before task 2 (ini [debug] task1_gap_probe=1): on a few battle frames, every thread's stack
// at a set time after task 1 started, taken from a helper thread.
constexpr struct {
  uint64_t frame;
  double at_ms;
} kGapProbes[] = {{300, 3}, {400, 6}, {500, 9}, {600, 11}, {700, 6}, {800, 9}};
HANDLE g_probe_event = nullptr;
std::atomic<double> g_probe_due{0};
std::atomic<DWORD> g_probe_t1_tid{0}, g_probe_t2_tid{0};
std::atomic<int> g_probe_idx{-1};
std::atomic<bool> g_probe_want_t2{false};  // the probed frame's task 2 hasn't run yet
DWORD WINAPI probe_thread(void*) {
  for (;;) {
    WaitForSingleObject(g_probe_event, INFINITE);
    const double due = g_probe_due.load();
    while (perf::now_ms() < due) YieldProcessor();
    const int i = g_probe_idx.load();
    RB_LOG("[budget] gap probe %d: every thread at t+%.1f ms (task 1 ran on thread %lu)", i, kGapProbes[i].at_ms,
           g_probe_t1_tid.load());
    threads::log_stacks();
  }
}
void gap_probe(double t_start) {
  static const bool on = config::get_int(L"debug", L"task1_gap_probe", 0) != 0;
  static uint64_t battle_frames = 0;
  if (!on || sync_test::net_on() || sync_test::active() || !battle_input::fighter(0)) return;
  if (const DWORD t2 = g_probe_t2_tid.exchange(0))
    RB_LOG("[budget] gap probe %d: task 2 of that frame ran on thread %lu", g_probe_idx.load(), t2);
  ++battle_frames;
  for (int i = 0; i < static_cast<int>(std::size(kGapProbes)); ++i) {
    if (kGapProbes[i].frame != battle_frames) continue;
    if (!g_probe_event) {
      g_probe_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (HANDLE th = CreateThread(nullptr, 0, probe_thread, nullptr, 0, nullptr)) CloseHandle(th);
    }
    g_probe_idx = i;
    g_probe_t1_tid = GetCurrentThreadId();
    g_probe_t2_tid = 0;
    g_probe_want_t2 = true;
    g_probe_due = t_start + kGapProbes[i].at_ms;
    SetEvent(g_probe_event);
  }
}

void __fastcall hook_step_job(uintptr_t app, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  trace("step job start");
  g_args_job[0] = app, g_args_job[1] = a2, g_args_job[2] = a3, g_args_job[3] = a4;
  {
    SimScope scope;
    tl_mark(perf::kTlJobStart);
    const double t0 = perf::now_ms();
    g_orig_step_job(app, a2, a3, a4);
    const double ms = perf::now_ms() - t0;
    tl_mark(perf::kTlJobEnd);
    perf::add(perf::kStepJob, ms);
    add_sim(ms);
  }
  trace("step job end");
  if (g_await_job.exchange(false)) {
    perf::Scope ps(perf::kAfter);
    sync_test::after(g_sync_steps.load());
  }
  if (const double t0 = g_t_frame_start.exchange(0); t0 > 0) {  // the frame's sim chain ends here
    const double t_end = perf::now_ms();
    const bool rb = sync_test::frame_rolled_back();
    perf::add(rb ? perf::kChainRb : perf::kChain, t_end - t0);
    g_last_rb = rb;
    present::note_sim_end(t_end);
  }
  if (const int k = g_extra.exchange(0); k > 0) {
    if (sync_test::active() || g_frozen_flag())
      RB_LOG("[step] extra steps skipped (sync test on or frozen)");
    else
      run_extra(k, app, a2, a3, a4);
  }
}
std::atomic<int> g_overlaps_logged{0};

void log_overlap(const char* what) {
  if (g_overlaps_logged.fetch_add(1) < 6)
    RB_LOG("[step] OVERLAP: %s (thread %lu, sync test %s)", what, GetCurrentThreadId(),
           sync_test::active() ? "on" : "off");
}

void __fastcall hook_task2(uintptr_t app, uintptr_t a2, uintptr_t a3) {
  const bool overlapping = g_in_task1.load();
  if (g_order_logged < 3) {
    ++g_order_logged;
    RB_LOG("[step] frame task 2 on thread %lu: %s", GetCurrentThreadId(),
           overlapping ? "WHILE task 1 runs (overlap)" : "after task 1");
  } else if (overlapping) {
    log_overlap("frame task 2 started while task 1 runs");
  }
  trace("task 2 start");
  g_args2[0] = app, g_args2[1] = a2, g_args2[2] = a3;
  g_in_task2 = true;
  {
    SimScope scope;
    tl_mark(perf::kTlT2Start);
    if (g_probe_want_t2.exchange(false)) g_probe_t2_tid = GetCurrentThreadId();
    const double t0 = perf::now_ms();
    net_probe::task2_begin();
    g_orig_task2(app, a2, a3);
    net_probe::task2_end();
    const double ms = perf::now_ms() - t0;
    tl_mark(perf::kTlT2End);
    perf::add(perf::kTask2, ms);
    add_sim(ms);
  }
  g_in_task2 = false;
  trace("task 2 end");
  if (g_await_task2.exchange(false)) {
    if (g_step_job_hooked) {
      g_await_job = true;
    } else {
      perf::Scope ps(perf::kAfter);
      sync_test::after(g_sync_steps.load());
    }
  }
}

std::atomic<bool> g_frozen{false};
bool g_frozen_flag() { return g_frozen.load(); }
std::atomic<bool> g_step{false};
std::atomic<uint64_t> g_steps_done{0};

// Re-run test (Shift+F7): after this frame's step job, k more whole steps (task 1 -> task 2 -> step job,
// 1 step each) on this thread with this frame's arguments. Rollback will re-simulate frames this way:
// the game runs only one world update per frame whatever its step count (03-sim-tick.md).
void run_extra(int k, uintptr_t app, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  const uint64_t w0 = world_update::world_calls(), s0 = world_update::scene_calls(), r0 = battle_input::reads();
  double ms[8] = {};
  int done = 0;
  for (; done < k && done < 8; ++done) {
    const double t0 = perf::now_ms();
    SimScope scope;
    const float speed = field<float>(app, kOffDtSource);
    field<float>(app, kOffDtSource) = 1.0f;
    field<float>(app, kOffAccumulator) = 0.0f;
    g_orig(g_args1[0], g_args1[1], g_args1[2], g_args1[3]);
    if (field<float>(app, kOffDtSource) == 1.0f) field<float>(app, kOffDtSource) = speed;
    const int32_t n = field<int32_t>(app, kOffSteps);
    if (n != 1) {
      RB_LOG("[step] extra step %d: task 1 computed %d steps (pause 0x%x); stopping", done + 1, n,
             field<uint32_t>(app, kOffPauseApplied));
      break;
    }
    if (g_orig_task2) g_orig_task2(g_args2[0], g_args2[1], g_args2[2]);
    g_orig_step_job(app, a2, a3, a4);
    ms[done] = perf::now_ms() - t0;
    g_steps_done += 1;
  }
  g_fx_report = 30;  // fx_draw stats half a second later
  char buf[160];
  int len = 0;
  buf[0] = 0;
  for (int i = 0; i < done; ++i) len += sprintf_s(buf + len, sizeof(buf) - len, " %.2f", ms[i]);
  RB_LOG("[step] %d extra steps after the frame (thread %lu): world updates %llu, scene updates %llu, fighter input "
         "reads %llu; ms per step:%s | args task 1 %llx %llx %llx %llx, task 2 %llx %llx %llx, job %llx %llx %llx %llx",
         done, GetCurrentThreadId(), (unsigned long long)(world_update::world_calls() - w0),
         (unsigned long long)(world_update::scene_calls() - s0), (unsigned long long)(battle_input::reads() - r0), buf,
         (unsigned long long)g_args1[0], (unsigned long long)g_args1[1], (unsigned long long)g_args1[2],
         (unsigned long long)g_args1[3], (unsigned long long)g_args2[0], (unsigned long long)g_args2[1],
         (unsigned long long)g_args2[2], (unsigned long long)app, (unsigned long long)a2, (unsigned long long)a3,
         (unsigned long long)a4);
}

struct Stats {
  ULONGLONG window_start = 0;
  uint64_t calls = 0, steps = 0, frozen_calls = 0;
  uint32_t hist[4] = {};  // steps per call: 0, 1, 2, 3+
  float last_dt_src = 0, last_acc = 0;
  uint32_t last_pause = 0;
  bool global_matches = false;
} g_stats;

void __fastcall hook_frame_update(uintptr_t app, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  {
    static double s_prev = 0;  // task 1 runs one frame at a time
    const double t = perf::now_ms();
    if (s_prev > 0) perf::add(g_last_rb.exchange(false) ? perf::kIntervalRb : perf::kInterval, t - s_prev);
    s_prev = t;
    g_t_frame_start = t;
    g_tl_start = t;
    present::note_frame_start(t);
  }
  net_probe::frame_start();
  g_serial_batch = false;  // the last displayed frame's animation batch has run (it runs before task 1)
  ++g_disp_frame;
  // The previous frame's game sim time (its task 2 and step job have run by now).
  {
    const double ms = g_frame_sim_ms.exchange(0);
    const int32_t n = g_frame_steps.exchange(0);
    if (n > 0) {
      perf::add(perf::kFrameSim, ms);
      perf::add(perf::kStepSim, ms / n);
    }
    if (perf::tick()) budget_next_spin();
  }
  if (g_fx_report.load() > 0 && g_fx_report.fetch_sub(1) == 1) fx_draw::log_stats();
  snapshot::on_frame();  // pending save/load, between sim steps
  state_dump::on_frame();
  stage_info::on_frame();  // logs the stage area id when it changes
  // The sync test doesn't force steps: it runs frames at the game's own speed and restores the
  // timing fields for its replay frame, so slow motion behaves as in normal play.
  if (g_await_task2.exchange(false) | g_await_job.exchange(false)) {  // task 2 or the step job never came
    static bool logged = false;
    if (!logged) RB_LOG("[step] sync: frame task 2 didn't run after a test frame; finishing it here");
    logged = true;
    sync_test::after(g_sync_steps.load());
  }
  if (g_in_task2.load()) log_overlap("frame task 1 started while task 2 runs");
  trace("task 1 start");
  g_args1[0] = app, g_args1[1] = a2, g_args1[2] = a3, g_args1[3] = a4;
  g_in_task1 = true;
  g_task1_calls.fetch_add(1, std::memory_order_relaxed);
  voice_chat::tick();
  sync_test::poll_online();
  const bool sync = !g_frozen && sync_test::active() && sync_test::before();
  const float saved_dt_src = field<float>(app, kOffDtSource);
  bool overridden = false;
  float forced = 0.0f;
  if (!sync && g_frozen) {
    overridden = true;
    if (g_step.exchange(false)) {
      forced = 1.0f;                              // exactly one step...
      field<float>(app, kOffAccumulator) = 0.0f;  // ...with no leftover fraction
    }
    field<float>(app, kOffDtSource) = forced;
  }

  {
    SimScope scope;
    const double t0 = perf::now_ms();
    g_orig(app, a2, a3, a4);
    const double ms = perf::now_ms() - t0;
    const int32_t n = field<int32_t>(app, kOffSteps);
    if (n > 0) {
      budget_spin();
      gap_probe(g_tl_start.load());
    }
    tl_mark(perf::kTlT1End);
    if (n > 0) perf::add(perf::kTask1, ms);
    add_sim(ms);
    g_frame_steps = n > 0 ? n : 0;
  }

  // Don't leave our value behind, unless the step itself set a new speed (slow motion starting
  // or ending): then the game's value is the real one.
  if (overridden && field<float>(app, kOffDtSource) == forced) field<float>(app, kOffDtSource) = saved_dt_src;
  g_in_task1 = false;
  trace("task 1 end");
  if (sync) {
    g_sync_steps = field<int32_t>(app, kOffSteps);
    if (g_task2_hooked)
      g_await_task2 = true;  // the step's second half runs in task 2
    else
      sync_test::after(g_sync_steps.load());
  }
  input_probe::sample();
  net_probe::frame_end(app);

  auto& s = g_stats;
  const int32_t steps = field<int32_t>(app, kOffSteps);
  ++s.calls;
  s.steps += steps > 0 ? steps : 0;
  if (steps > 0) g_steps_done += steps;
  ++s.hist[steps <= 0 ? 0 : steps >= 3 ? 3 : steps];
  if (overridden) ++s.frozen_calls;
  s.last_dt_src = saved_dt_src;
  s.last_acc = field<float>(app, kOffAccumulator);
  s.last_pause = field<uint32_t>(app, kOffPauseApplied);
  s.global_matches = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal)) == app;

  const ULONGLONG now = GetTickCount64();
  if (!s.window_start) s.window_start = now;
  if (now - s.window_start >= 5000) {
    const double secs = (now - s.window_start) / 1000.0;
    RB_LOG("[step] %.1f calls/s, %.1f steps/s | steps/call 0:%u 1:%u 2:%u 3+:%u | dt_src %.3f acc %.3f "
           "pause 0x%x | app==global:%s%s",
           s.calls / secs, s.steps / secs, s.hist[0], s.hist[1], s.hist[2], s.hist[3], s.last_dt_src,
           s.last_acc, s.last_pause, s.global_matches ? "yes" : "NO", g_frozen ? " | FROZEN" : "");
    s = Stats{};
    s.window_start = now;
  }
}

bool build_matches() {
  return build::supported() &&
         build::prologue_matches(kRvaFrameUpdate, kFrameUpdatePrologue, sizeof(kFrameUpdatePrologue), "frame update");
}
}  // namespace

bool on_sim_thread() { return t_sim_depth > 0; }

namespace {
// UI draw lists (2026-12-16): task 2 appends the UI scene (*(*(+0x5db6078)+0x1b0))[2] to two layer objects' per-frame
// lists through vtable +8 = FUN_140faa7a0(list, item) -> FUN_140faa830 (spin lock list+0x24; items list+8,
// count list+0x1c, capacity +0x18; the item's refcount +1). A re-run frame runs task 2 again in the same displayed
// frame, so the scene was listed (and drawn) once per run: semi-transparent UI drawn over itself turned opaque on
// the deep test's pass B frame. In a re-run frame, an append of an item already in the list is dropped.
// Confirmed by the user with the diagnostic skip of these two appends (rerun_skip=3072, 18:5x).
constexpr uintptr_t kRvaListPush = 0xfaa7a0;
constexpr uint8_t kListPushPrologue[] = {0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
                                         0xD9, 0x48, 0x8D, 0x0D, 0xEF, 0x23, 0x75, 0x07, 0xE8, 0x5F, 0xAD, 0xB6};
constexpr uintptr_t kRvaSpinLock = 0xf04b60;  // FUN_140f04b60(int* lock)
using ListPush_t = void(__fastcall*)(uintptr_t list, uintptr_t item);
ListPush_t g_orig_list_push = nullptr;
thread_local bool t_rerun = false;  // inside rerun_frame
std::atomic<int> g_in_rerun{0};    // any thread inside rerun_frame (for logs)
std::atomic<uint64_t> g_list_dupes{0};

void __fastcall hook_list_push(uintptr_t list, uintptr_t item) {
  if (t_rerun && list && item) {
    using Lock_t = void(__fastcall*)(uintptr_t);
    reinterpret_cast<Lock_t>(mem::rva(kRvaSpinLock))(list + 0x24);
    const auto* items = *reinterpret_cast<uintptr_t* const*>(list + 8);
    const uint32_t n = *reinterpret_cast<const uint32_t*>(list + 0x1c);
    bool dup = false;
    for (uint32_t i = 0; items && i < n && !dup; ++i) dup = items[i] == item;
    InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(list + 0x24), 0, 1);  // its unlock
    if (dup) {
      if (g_list_dupes++ < 4)
        RB_LOG("[step] re-run frame: dropped a repeat append of %llx to draw list %llx (%u items)", (unsigned long long)item,
               (unsigned long long)list, n);
      return;
    }
  }
  g_orig_list_push(list, item);
}
}  // namespace

namespace {
// Animation / cloth jobs vs. loads (2026-12-16): heap +0x1530 got corrupted in the depth-6 sync test (a free of a
// block with a nonsense size at +0xfa92e5 from the cloth code's 64 KB scope buffer, FUN_142d89aa0 -> +0x9f31bc;
// earlier a free-list cycle and NULLs). Hypothesis: these jobs still run on workers while a load or a re-run
// rewrites the objects they use. Count calls in flight and log when a save, load or re-run starts during one.
constexpr uintptr_t kRvaAnimJob = 0x302dde0;   // FUN_14302dde0 (animation evaluation, scratch from heap +0x1530)
constexpr uint8_t kAnimJobPro[] = {0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x40, 0x18, 0x55, 0x56, 0x57, 0x41, 0x57,
                                   0x48, 0x81, 0xEC, 0x48, 0x01, 0x00, 0x00, 0x83, 0x79, 0x20, 0x00, 0x4D};
constexpr uintptr_t kRvaClothJob = 0x2d89aa0;  // FUN_142d89aa0 (cloth/secondary motion, 64 KB scope buffer)
constexpr uint8_t kClothJobPro[] = {0x40, 0x55, 0x53, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24,
                                    0x90, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x70, 0x02, 0x00, 0x00, 0x44};
using Job8_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
// The cloth step's 4th argument is a float (dt, XMM3: +0x2d89ace MOVAPS XMM7,XMM3). With an integer type there
// the hook never set XMM3 before calling on, and the game read whatever our code left in it (2026-12-17 freezes:
// garbage dt -> dt*60 solver substeps in FUN_141052810, three cloth threads busy for seconds).
using ClothJob_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, float, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Job8_t g_orig_anim = nullptr;
ClothJob_t g_orig_cloth = nullptr;
std::atomic<int> g_in_anim{0}, g_in_cloth{0};
std::atomic<DWORD> g_anim_tid{0}, g_cloth_tid{0};

// Per-object serialization (2026-12-16, depth-6 sync test): the heap +0x1530 free guard caught a double free of
// the cloth code's 64 KB scope buffer. FUN_142d89aa0 swaps the cloth object's scope record (obj+8, via
// FUN_140fef6b0) for one on its own stack and swaps it back at the end; a second thread running it on the SAME
// object released the first one's stack record at its setup (+0x2d89b32, freeing that thread's buffer), and the
// first freed it again at its end (+0x2d8ac01). Two simulations of one cloth at once also stretch its vertices.
// So calls on one object (arg 1) are serialized here, for cloth and animation; waits are counted and logged.
struct ObjLock {
  std::atomic<DWORD> owner{0};
  int depth = 0;
};
constexpr size_t kObjLocks = 64;
ObjLock g_cloth_locks[kObjLocks], g_anim_locks[kObjLocks];
std::atomic<uint64_t> g_obj_calls[2]{}, g_obj_waits[2][2]{};  // [cloth, anim][sync test off, on]
std::atomic<int> g_obj_wait_logged{0};
ObjLock& obj_lock(ObjLock* table, uintptr_t obj) { return table[((obj >> 4) ^ (obj >> 12)) % kObjLocks]; }
void lock_obj(ObjLock& l, int kind, uintptr_t obj) {
  const DWORD me = GetCurrentThreadId();
  ++g_obj_calls[kind];
  if (l.owner.load() == me) {  // nested call on this thread (or a stripe collision with one): no wait
    ++l.depth;
    return;
  }
  DWORD z = 0;
  if (!l.owner.compare_exchange_strong(z, me)) {
    const DWORD other = z;
    const bool on = sync_test::active();
    ++g_obj_waits[kind][on ? 1 : 0];
    const DWORD t0 = GetTickCount();
    bool long_logged = false;
    for (int spin = 0;; ++spin) {
      z = 0;
      if (l.owner.compare_exchange_weak(z, me)) break;
      if ((spin & 0xfff) == 0 && spin && GetTickCount() - t0 > 2000 && !long_logged) {
        long_logged = true;
        RB_LOG("[step] %s object %llx: thread %lu has waited %lu ms for it, held by thread %lu (depth %d)",
               kind ? "animation" : "cloth", (unsigned long long)obj, me, GetTickCount() - t0, l.owner.load(), l.depth);
      }
      if (spin < 64)
        YieldProcessor();
      else
        SwitchToThread();
    }
    if (g_obj_wait_logged.fetch_add(1) < 16)
      RB_LOG("[step] %s object %llx busy on thread %lu: thread %lu waited %lu ms (sync test %s, re-run %d)",
             kind ? "animation" : "cloth", (unsigned long long)obj, other, me, GetTickCount() - t0, on ? "on" : "off",
             g_in_rerun.load() ? 1 : 0);
  }
  l.depth = 1;
}
void unlock_obj(ObjLock& l) {
  if (--l.depth == 0) l.owner.store(0);
}

// Stack arguments 5..8 are passed through as-is (both take up to 8 arguments).
// Heap +0x1530 checked around each call while the sync test runs: the first call after which it's broken is logged.
std::atomic<bool> g_1530_broken{false};
void check_around(const char* what, bool ok_before, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
  if (g_1530_broken.load() || !ok_before) {
    if (!ok_before && !g_1530_broken.exchange(true))
      RB_LOG("[step] heap +0x1530 already broken when a %s call started (thread %lu): broken elsewhere", what, GetCurrentThreadId());
    return;
  }
  if (battle_heap::slot_ok(0x1530)) return;
  if (g_1530_broken.exchange(true)) return;
  RB_LOG("[step] heap +0x1530 BROKEN by a %s call on thread %lu: args %llx %llx %llx %llx; in step %d, in world %d",
         what, GetCurrentThreadId(), (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d,
         sync_test::in_step() ? 1 : 0, world_update::in_world() ? 1 : 0);
  battle_heap::check_slot(0x1530, "right after that call");
}

// Same for whole animation jobs (2026-12-16: one cloth step per object after re-run frames didn't stop the
// stretching; the 6 animation jobs per character still evaluated poses in parallel from different frames' records).
// A record's character: its first component's object (record +0x10 component array, +0x20 count; component +0x20
// = the object whose vtable +0x30 is the cloth step). ini [debug] catchup_anim: 1 (default) = one animation job per
// character in a displayed frame after re-run frames; 2 = all.
uintptr_t anim_key(uintptr_t rec) {
  __try {
    if (!*reinterpret_cast<uint32_t*>(rec + 0x20)) return 0;
    const uintptr_t arr = *reinterpret_cast<uintptr_t*>(rec + 0x10);
    const uintptr_t comp = arr ? *reinterpret_cast<uintptr_t*>(arr) : 0;
    return comp ? *reinterpret_cast<uintptr_t*>(comp + 0x20) : 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}
struct AnimOnce {
  std::mutex m;
  uintptr_t key = 0;
  uint32_t frame = 0;
};
AnimOnce g_anim_once[kObjLocks];
std::atomic<uint64_t> g_anim_skipped{0}, g_anim_catchup_run{0};
bool skip_catchup_anim(uintptr_t rec) {
  static const int mode = config::get_int(L"debug", L"catchup_anim", 1);
  if (mode == 2 || !g_serial_batch.load()) return false;
  const uintptr_t key = anim_key(rec);
  if (!key) return false;
  AnimOnce& o = g_anim_once[((key >> 4) ^ (key >> 12)) % kObjLocks];
  const uint32_t fr = g_disp_frame.load();
  std::lock_guard lock(o.m);
  if (o.key == key && o.frame == fr) return true;
  o.key = key;
  o.frame = fr;
  return false;
}

uintptr_t __fastcall hook_anim(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h) {
  const bool watch = sync_test::active() && !g_1530_broken.load();
  const bool ok = watch ? battle_heap::slot_ok(0x1530) : true;
  if (skip_catchup_anim(a)) {
    ++g_anim_skipped;
    trace_job("animation SKIPPED (after re-run frames)", a, g_in_rerun.load(), t_rerun);
    return 0;
  }
  if (g_serial_batch.load()) ++g_anim_catchup_run;
  ObjLock& lk = obj_lock(g_anim_locks, a);
  lock_obj(lk, 1, a);
  ++g_in_anim;
  g_anim_tid = GetCurrentThreadId();
  trace_job("animation start", a, g_in_rerun.load(), t_rerun);
  const uintptr_t r = g_orig_anim(a, b, c, d, e, f, g, h);
  trace_job("animation end", a, g_in_rerun.load(), t_rerun);
  --g_in_anim;
  unlock_obj(lk);
  if (watch) check_around("animation", ok, a, b, c, d);
  return r;
}
// Where a pointer lives, for the cloth log: battle heap, a tracked heap block, or the exe.
void describe(uintptr_t p, char* out, size_t cap) {
  uintptr_t lo = 0, hi = 0, w = 0;
  const uintptr_t base = mem::image_base();
  alloc_track::Block b;
  if (!p)
    sprintf_s(out, cap, "null");
  else if (battle_heap::region(lo, hi, w) && p >= lo && p < hi)
    sprintf_s(out, cap, "%llx (battle heap, rolled back)", (unsigned long long)p);
  else if (p - base < 0x9000000)
    sprintf_s(out, cap, "%llx (exe +0x%llx)", (unsigned long long)p, (unsigned long long)(p - base));
  else if (alloc_track::try_find(p, b))
    sprintf_s(out, cap, "%llx (heap +0x%x block %llx size 0x%zx caller +0x%x%s)", (unsigned long long)p,
              alloc_track::heap_offset(b.heap), (unsigned long long)b.base, b.size, b.caller[0],
              page_cow::restores(p) ? ", page_cow rolls it back" : "");
  else
    sprintf_s(out, cap, "%llx (untracked%s)", (unsigned long long)p, page_cow::restores(p) ? ", page_cow rolls it back" : "");
}
std::mutex g_cloth_m;
uintptr_t g_cloth_seen[16];
int g_cloth_n = 0;
void log_cloth_object(uintptr_t obj, uintptr_t ctx) {
  {
    std::lock_guard lock(g_cloth_m);
    for (int i = 0; i < g_cloth_n; ++i)
      if (g_cloth_seen[i] == obj) return;
    if (g_cloth_n >= 16) return;
    g_cloth_seen[g_cloth_n++] = obj;
  }
  char o[200], hd[200], al[200], bf[200];
  describe(obj, o, sizeof(o));
  const uintptr_t holder = obj ? *reinterpret_cast<uintptr_t*>(obj + 8) : 0;
  describe(holder, hd, sizeof(hd));
  const uintptr_t alloc = holder ? *reinterpret_cast<uintptr_t*>(holder) : 0;
  const uintptr_t buf = holder ? *reinterpret_cast<uintptr_t*>(holder + 8) : 0;
  describe(alloc, al, sizeof(al));
  describe(buf, bf, sizeof(bf));
  RB_LOG("[step] cloth object %s | holder (obj+8) %s | holder allocator %s | holder buffer %s", o, hd, al, bf);
  // The 64 KB scope buffer comes from *(ctx+0x20) (arg 3): the scratch allocator (vtable +0x4c57458, FUN_140d42050:
  // +0x18 fallback heap, +0x20 2 MB arena, page records from +0x278).
  char cx[200], sa[200], fb[200], ar[200];
  describe(ctx, cx, sizeof(cx));
  const uintptr_t scr = ctx ? *reinterpret_cast<uintptr_t*>(ctx + 0x20) : 0;
  describe(scr, sa, sizeof(sa));
  const uintptr_t vt = scr ? *reinterpret_cast<uintptr_t*>(scr) : 0;
  const uintptr_t fallback = scr ? *reinterpret_cast<uintptr_t*>(scr + 0x18) : 0;
  const uintptr_t arena = scr ? *reinterpret_cast<uintptr_t*>(scr + 0x20) : 0;
  describe(fallback, fb, sizeof(fb));
  describe(arena, ar, sizeof(ar));
  RB_LOG("[step]   context (arg 3) %s | scratch allocator (ctx+0x20) %s vtable +0x%llx | fallback heap %s (slot +0x%x) | arena %s", cx, sa,
         (unsigned long long)(vt ? vt - mem::image_base() : 0), fb, alloc_track::heap_offset(fallback), ar);
}

// Cloth after re-run frames (2026-12-16): the batch after them holds every re-run frame's animation records, so each
// cloth would be stepped once per re-run frame (6 at depth 6) in one displayed frame, in any order. ini [debug]
// catchup_cloth: 1 (default) = one cloth step per cloth object in such a frame, the rest skipped; 0 = none;
// 2 = all (the game's own behaviour).
struct ClothOnce {
  std::atomic<uintptr_t> obj{0};
  std::atomic<uint32_t> frame{0};
};
ClothOnce g_cloth_once[kObjLocks];
std::atomic<uint64_t> g_cloth_skipped{0}, g_cloth_catchup_run{0}, g_bad_dt{0};
bool skip_catchup_cloth(uintptr_t obj) {
  static const int mode = config::get_int(L"debug", L"catchup_cloth", 1);
  if (mode == 2 || !g_serial_batch.load()) return false;
  if (mode == 0) return true;
  ClothOnce& o = g_cloth_once[((obj >> 4) ^ (obj >> 12)) % kObjLocks];
  const uint32_t fr = g_disp_frame.load();
  // Under the object's lock (hook_cloth takes it first), so check-and-set doesn't race for one object.
  if (o.obj.load() == obj && o.frame.load() == fr) return true;
  o.obj = obj;
  o.frame = fr;
  return false;
}

uintptr_t __fastcall hook_cloth(uintptr_t a, uintptr_t b, uintptr_t c, float dt, uintptr_t e, uintptr_t f, uintptr_t g, uintptr_t h) {
  if (sync_test::active()) log_cloth_object(a, c);
  const bool watch = sync_test::active() && !g_1530_broken.load();
  const bool ok = watch ? battle_heap::slot_ok(0x1530) : true;
  ObjLock& lk = obj_lock(g_cloth_locks, a);
  lock_obj(lk, 0, a);
  if (skip_catchup_cloth(a)) {
    ++g_cloth_skipped;
    trace_job("cloth SKIPPED (after re-run frames)", a, g_in_rerun.load(), t_rerun);
    unlock_obj(lk);
    if (watch) check_around("cloth", ok, a, b, c, 0);
    return 0;
  }
  if (g_serial_batch.load()) ++g_cloth_catchup_run;
  ++g_in_cloth;
  g_cloth_tid = GetCurrentThreadId();
  trace_job("cloth start", a, g_in_rerun.load(), t_rerun);
  if (!(dt >= 0.0f && dt <= 0.5f) && g_bad_dt++ < 20)
    RB_LOG("[step] cloth %llx called with dt %g (thread %lu)", (unsigned long long)a, dt, GetCurrentThreadId());
  const uintptr_t r = g_orig_cloth(a, b, c, dt, e, f, g, h);
  trace_job("cloth end", a, g_in_rerun.load(), t_rerun);
  --g_in_cloth;
  unlock_obj(lk);
  if (watch) check_around("cloth", ok, a, b, c, 0);
  return r;
}
struct JobOverlap {
  std::atomic<uint64_t> checks{0}, hits{0};
};
JobOverlap g_overlap[3];  // save, load, re-run
const char* const kOverlapNames[3] = {"save", "load", "re-run frame"};
}  // namespace

void note_jobs(int where) {
  if (where < 0 || where > 2) return;
  if (where < 2) trace(where ? "LOAD" : "save");
  ++g_overlap[where].checks;
  const int a = g_in_anim.load(), c = g_in_cloth.load();
  if (!a && !c) return;
  if (g_overlap[where].hits++ < 20)
    RB_LOG("[step] %s starts with jobs running: %d animation (last thread %lu), %d cloth (last thread %lu); this thread %lu",
           kOverlapNames[where], a, g_anim_tid.load(), c, g_cloth_tid.load(), GetCurrentThreadId());
}

void log_limiter_stats() {
  if (const uint64_t f = g_pull.frames.load())
    RB_LOG("[step] frame limiter on rollback frames: %llu frames, %llu pulled earlier (avg %.2f ms of %.2f ms wanted), "
           "%llu capped by the wait left, %llu with no wait left, %llu entered while task 1 ran, %llu came back before the repaid time",
           (unsigned long long)f, (unsigned long long)g_pull.pulled.load(),
           g_pull.pulled.load() ? g_pull.pulled_ms.load() / g_pull.pulled.load() : 0.0, g_pull.asked_ms.load() / f,
           (unsigned long long)g_pull.capped.load(), (unsigned long long)g_pull.no_wait.load(),
           (unsigned long long)g_pull.during_task1.load(), (unsigned long long)g_owed_early.load());
}

void log_job_overlap() {
  for (int i = 0; i < 3; ++i)
    if (g_overlap[i].checks)
      RB_LOG("[step] %s: %llu of %llu started while animation/cloth jobs ran", kOverlapNames[i],
             (unsigned long long)g_overlap[i].hits.load(), (unsigned long long)g_overlap[i].checks.load());
  RB_LOG("[step] animation after re-run frames: %llu jobs run, %llu skipped", (unsigned long long)g_anim_catchup_run.load(),
         (unsigned long long)g_anim_skipped.load());
  RB_LOG("[step] cloth after re-run frames: %llu steps run, %llu skipped", (unsigned long long)g_cloth_catchup_run.load(),
         (unsigned long long)g_cloth_skipped.load());
  RB_LOG("[step] same-object waits: cloth %llu of %llu calls (sync off %llu / on %llu), animation %llu of %llu (off %llu / on %llu)",
         (unsigned long long)(g_obj_waits[0][0] + g_obj_waits[0][1]), (unsigned long long)g_obj_calls[0].load(),
         (unsigned long long)g_obj_waits[0][0].load(), (unsigned long long)g_obj_waits[0][1].load(),
         (unsigned long long)(g_obj_waits[1][0] + g_obj_waits[1][1]), (unsigned long long)g_obj_calls[1].load(),
         (unsigned long long)g_obj_waits[1][0].load(), (unsigned long long)g_obj_waits[1][1].load());
}

bool install() {
  if (!build_matches()) return false;
  void* target = reinterpret_cast<void*>(mem::rva(kRvaFrameUpdate));
  const bool ok = MH_CreateHook(target, reinterpret_cast<void*>(hook_frame_update),
                                reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(target) == MH_OK;
  RB_LOG("[step] frame update hook %s (F6 = freeze/unfreeze, F7 = single step while frozen)",
         ok ? "ok" : "FAILED");
  if (ok && build::prologue_matches(kRvaFrameTask2, kFrameTask2Prologue, sizeof(kFrameTask2Prologue), "frame task 2")) {
    void* t2 = reinterpret_cast<void*>(mem::rva(kRvaFrameTask2));
    g_task2_hooked = MH_CreateHook(t2, reinterpret_cast<void*>(hook_task2), reinterpret_cast<void**>(&g_orig_task2)) ==
                         MH_OK &&
                     rb::hooking::enable(t2) == MH_OK;
    RB_LOG("[step] frame task 2 hook %s", g_task2_hooked ? "ok" : "FAILED");
  }
  if (ok && build::prologue_matches(kRvaAnimJob, kAnimJobPro, sizeof(kAnimJobPro), "animation job")) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaAnimJob));
    const bool h = MH_CreateHook(t, reinterpret_cast<void*>(hook_anim), reinterpret_cast<void**>(&g_orig_anim)) == MH_OK &&
                   rb::hooking::enable(t) == MH_OK;
    RB_LOG("[step] animation job hook %s", h ? "ok" : "FAILED");
  }
  if (ok && build::prologue_matches(kRvaClothJob, kClothJobPro, sizeof(kClothJobPro), "cloth job")) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaClothJob));
    const bool h = MH_CreateHook(t, reinterpret_cast<void*>(hook_cloth), reinterpret_cast<void**>(&g_orig_cloth)) == MH_OK &&
                   rb::hooking::enable(t) == MH_OK;
    RB_LOG("[step] cloth job hook %s", h ? "ok" : "FAILED");
  }
  if (ok && build::prologue_matches(kRvaListPush, kListPushPrologue, sizeof(kListPushPrologue), "draw list append")) {
    void* lp = reinterpret_cast<void*>(mem::rva(kRvaListPush));
    const bool lp_ok = MH_CreateHook(lp, reinterpret_cast<void*>(hook_list_push), reinterpret_cast<void**>(&g_orig_list_push)) ==
                           MH_OK &&
                       rb::hooking::enable(lp) == MH_OK;
    RB_LOG("[step] draw list append hook %s (repeats dropped in re-run frames)", lp_ok ? "ok" : "FAILED");
  }
  if (ok && build::prologue_matches(kRvaLimiter, kLimiterPrologue, sizeof(kLimiterPrologue), "frame limiter")) {
    void* lt = reinterpret_cast<void*>(mem::rva(kRvaLimiter));
    const bool lt_ok = MH_CreateHook(lt, reinterpret_cast<void*>(hook_limiter), reinterpret_cast<void**>(&g_orig_limiter)) ==
                           MH_OK &&
                       rb::hooking::enable(lt) == MH_OK;
    RB_LOG("[step] frame limiter hook %s", lt_ok ? "ok" : "FAILED");
  }
  if (ok && build::prologue_matches(kRvaStepJob, kStepJobPrologue, sizeof(kStepJobPrologue), "step job")) {
    void* sj = reinterpret_cast<void*>(mem::rva(kRvaStepJob));
    const bool sj_ok = MH_CreateHook(sj, reinterpret_cast<void*>(hook_step_job), reinterpret_cast<void**>(&g_orig_step_job)) ==
                           MH_OK &&
                       rb::hooking::enable(sj) == MH_OK;
    g_step_job_hooked = sj_ok;
    RB_LOG("[step] step job hook %s", sj_ok ? "ok" : "FAILED");
  }
  return ok;
}

void toggle_freeze() {
  const bool now = !g_frozen.load();
  g_frozen = now;
  RB_LOG("[step] %s", now ? "FROZEN" : "running");
}

void set_frozen(bool frozen) { g_frozen = frozen; }
bool frozen() { return g_frozen; }
uint64_t steps_done() { return g_steps_done; }
uint64_t task1_calls() { return g_task1_calls.load(std::memory_order_relaxed); }
void log_obj_locks() {
  char line[600];
  int len = 0;
  line[0] = 0;
  for (int kind = 0; kind < 2; ++kind) {
    const ObjLock* t = kind ? g_anim_locks : g_cloth_locks;
    for (size_t i = 0; i < kObjLocks && len < 560; ++i)
      if (const DWORD o = t[i].owner.load())
        len += std::snprintf(line + len, sizeof line - len, " %s stripe %zu: thread %lu depth %d;", kind ? "anim" : "cloth", i, o,
                             t[i].depth);
  }
  RB_LOG("[step] object locks held:%s", len ? line : " none");
}

bool get_timing(Timing& t) {
  const uintptr_t app = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal));
  if (!app) return false;
  t.speed = field<float>(app, kOffDtSource);
  t.acc = field<float>(app, kOffAccumulator);
  return true;
}

bool set_timing(const Timing& t) {
  const uintptr_t app = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal));
  if (!app) return false;
  field<float>(app, kOffDtSource) = t.speed;
  field<float>(app, kOffAccumulator) = t.acc;
  return true;
}

bool hold_requested() {
  const uintptr_t app = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal));
  return app && (field<uint32_t>(app, kOffPauseRequested) & 0x100);
}
bool hold_applied() {
  const uintptr_t app = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal));
  return app && (field<uint32_t>(app, kOffPauseApplied) & 0x100);
}
void request_hold(bool on) {
  const uintptr_t app = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal));
  if (!app) return;
  uint32_t& bits = field<uint32_t>(app, kOffPauseRequested);
  bits = on ? bits | 0x100u : bits & ~0x100u;
}

void request_step(bool quiet) {
  if (!g_frozen) {
    RB_LOG("[step] F7 ignored: not frozen (F6 first)");
    return;
  }
  g_step = true;
  if (!quiet) RB_LOG("[step] single step");
}
// One whole frame again, as the game ran it: task 1 (turns the timing into a step count and runs the
// frame's pre-step work), task 2, the step job (the world update). The originals, so our hooks on these
// three don't run (sync_test::before/after aren't re-entered); every hook inside them does.
namespace {
// Systems task 2 (FUN_1437358b0) updates after the scene update (2026-12-16 decompile). Diagnostic (ini [debug]
// rerun_skip = decimal bit mask): in a re-run frame, the chosen systems' update returns at once when task 2
// calls it directly (not from inside the scene update). Looking for the one behind the UI losing its
// transparency in the deep test's pass B frame (task 2 running again in one displayed frame; rerun_task2=0
// made it go away). The first version nulled the global pointers around task 2: the scene update reads one of
// them (crash at +0x37deb86, 18:38). This build has no RTTI, so the systems are logged by vtable/function RVA.
uintptr_t rd(uintptr_t a) {
  MEMORY_BASIC_INFORMATION mbi{};
  if (!a || VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return 0;
  return *reinterpret_cast<uintptr_t*>(a);
}
uintptr_t g(uintptr_t rva) { return rd(mem::rva(rva)); }
struct Task2System {
  uintptr_t global;      // global holding the object (or the guard, for direct calls)
  uintptr_t fn_rva;      // direct call target; 0 = the object's vtable +8
  uintptr_t (*obj)();    // object found another way (global unused)
};
constexpr Task2System kTask2Systems[] = {
    {0x5dc45d8, 0, nullptr},          // bit 0 (FUN_14376e460 object, id 1)
    {0x5d5ee68, 0, nullptr},          // bit 1 (static object +0x5d5ede0)
    {0x5db2d48, 0, nullptr},          // bit 2 (FUN_14376e460 object, id 0x19)
    {0x5dc39e8, 0, nullptr},          // bit 3 (FUN_14376e460 object, id 0x28)
    {0x5d5d458, 0, nullptr},          // bit 4
    {0x5e13ae8, 0x37e5e50, nullptr},  // bit 5 FUN_1437e5e50(obj, ctx)
    {0x5dae348, 0x3747bd0, nullptr},  // bit 6 FUN_143747bd0(x, ctx) (guard only)
    {0x5d515e0, 0x379d4f0, nullptr},  // bit 7 FUN_14379d4f0() (guard only)
    {0x5db2018, 0, nullptr},          // bit 8 (called without a null check)
    {0x5db6078, 0x165eb00, nullptr},  // bit 9 FUN_14165eb00(players, dt) (guard only)
    {0x5e1ea68, 0x3808b60, nullptr},  // bit 10 FUN_143808b60(obj) (also when the block is off)
    // (The UI layers' list appends, vtable +8 = +0xfaa7a0, were bits 10/11: now always deduplicated, see
    // hook_list_push. Skipping bits 9 and 10 together froze the game, 18:49.)
};
constexpr size_t kNSys = std::size(kTask2Systems);
thread_local bool t_rerun_task2 = false;  // inside task 2 of a re-run frame
using SysFn = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
struct SysHook {
  uintptr_t fn = 0;
  SysFn orig = nullptr;
  bool any = false;              // direct function: skip every direct call from task 2
  uintptr_t objs[kNSys] = {};    // vtable function: skip only for these objects
  size_t n = 0;
  std::atomic<uint64_t> skipped{0};
};
SysHook g_sys[kNSys];
size_t g_nsys = 0;

template <int H>
uintptr_t __fastcall sys_detour(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
  SysHook& h = g_sys[H];
  if (t_rerun_task2 && !world_update::in_world()) {
    bool skip = h.any;
    for (size_t i = 0; i < h.n && !skip; ++i) skip = h.objs[i] == a1;
    if (skip) {
      ++h.skipped;
      return 0;
    }
  }
  return h.orig(a1, a2, a3, a4);
}
template <size_t... I>
constexpr std::array<void*, sizeof...(I)> make_detours(std::index_sequence<I...>) {
  return {reinterpret_cast<void*>(&sys_detour<static_cast<int>(I)>)...};
}
const auto kDetours = make_detours(std::make_index_sequence<kNSys>{});

void install_task2_skips(uint32_t mask) {
  const uintptr_t base = mem::image_base();
  for (size_t i = 0; i < kNSys; ++i) {
    const auto& sy = kTask2Systems[i];
    const uintptr_t obj = sy.obj ? sy.obj() : g(sy.global);
    uintptr_t fn = sy.fn_rva ? mem::rva(sy.fn_rva) : 0;
    if (!sy.fn_rva && obj) fn = rd(rd(obj) + 8);
    if (fn && fn - base >= 0x9000000) fn = 0;  // not code in the exe: don't read or hook it
    const uint8_t* b = reinterpret_cast<const uint8_t*>(fn);
    RB_LOG("[step] task 2 system bit %zu: *+0x%llx = %llx, update +0x%llx (%s)%s | %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
           i, (unsigned long long)sy.global, (unsigned long long)obj, (unsigned long long)(fn ? fn - base : 0),
           sy.fn_rva ? "direct" : "vtable +8", (mask >> i) & 1 ? ", SKIPPED in re-run frames" : "", fn ? b[0] : 0,
           fn ? b[1] : 0, fn ? b[2] : 0, fn ? b[3] : 0, fn ? b[4] : 0, fn ? b[5] : 0, fn ? b[6] : 0, fn ? b[7] : 0,
           fn ? b[8] : 0, fn ? b[9] : 0, fn ? b[10] : 0, fn ? b[11] : 0);
    if (!((mask >> i) & 1) || !fn || fn - base >= 0x9000000) continue;
    size_t h = 0;
    while (h < g_nsys && g_sys[h].fn != fn) ++h;
    if (h == g_nsys) {
      void* t = reinterpret_cast<void*>(fn);
      if (MH_CreateHook(t, kDetours[g_nsys], reinterpret_cast<void**>(&g_sys[g_nsys].orig)) != MH_OK ||
          rb::hooking::enable(t) != MH_OK) {
        RB_LOG("[step]   hook on +0x%llx FAILED", (unsigned long long)(fn - base));
        continue;
      }
      g_sys[g_nsys++].fn = fn;
    }
    if (sy.fn_rva)
      g_sys[h].any = true;
    else
      g_sys[h].objs[g_sys[h].n++] = obj;
  }
}
}  // namespace

void log_task2_skips() {
  RB_LOG("[step] re-run frames: %llu repeat draw list appends dropped", (unsigned long long)g_list_dupes.load());
  for (size_t h = 0; h < g_nsys; ++h)
    RB_LOG("[step] task 2 system update +0x%llx: %llu calls skipped in re-run frames",
           (unsigned long long)(g_sys[h].fn - mem::image_base()), (unsigned long long)g_sys[h].skipped.load());
}


int rerun_frame(const Timing& t) {
  if (!g_args1[0] || !g_args_job[0] || !g_orig || !g_orig_step_job) return -1;
  const uintptr_t app = g_args1[0];
  field<float>(app, kOffDtSource) = t.speed;
  field<float>(app, kOffAccumulator) = t.acc;
  note_jobs(2);
  g_serial_batch = true;
  trace("re-run frame start");
  SimScope scope;
  struct RerunFlag {
    RerunFlag() { t_rerun = true; ++g_in_rerun; sampler::begin(); }
    ~RerunFlag() { sampler::end(); t_rerun = false; --g_in_rerun; }
  } rerun_flag;
  g_orig(g_args1[0], g_args1[1], g_args1[2], g_args1[3]);
  watch_stream::rerun_task2();
  const int32_t n = field<int32_t>(app, kOffSteps);
  // Diagnostic (ini [debug] rerun_task2=0): leave task 2 out of re-run frames, to see whether the UI losing its
  // transparency in the deep test's pass B frame (2026-12-16) comes from task 2 running again. Breaks the compare.
  static const bool s_task2 = config::get_int(L"debug", L"rerun_task2", 1) != 0;
  static bool s_logged = false;
  if (!s_task2 && !s_logged) {
    s_logged = true;
    RB_LOG("[step] re-run frames skip task 2 (ini rerun_task2=0; diagnostic, the sync compare will differ)");
  }
  static const uint32_t s_skip = static_cast<uint32_t>(config::get_int(L"debug", L"rerun_skip", 0));
  static bool s_listed = false;
  if (!s_listed) {
    s_listed = true;
    install_task2_skips(s_skip);
  }
  t_rerun_task2 = true;
  if (g_orig_task2 && s_task2) g_orig_task2(g_args2[0], g_args2[1], g_args2[2]);
  t_rerun_task2 = false;
  g_orig_step_job(g_args_job[0], g_args_job[1], g_args_job[2], g_args_job[3]);
  trace("re-run frame end");
  if (n > 0) g_steps_done += n;
  return n;
}

bool in_rerun_frame() { return t_rerun; }

void request_extra(int n) {
  g_extra = n;
  RB_LOG("[step] next frame: %d extra steps after it", n);
}
}  // namespace rb::frame_step
