#pragma once

namespace rb::perf {
// Phase 4 cost profile: wall time of the game's sim work per frame and per step, and of each part of
// our save/load. Samples are kept per timer and summarised (count, avg, p50, p95, max) every 10 s
// while there are any, and when the sync test stops.
enum Id {
  kTask1,         // game: frame update (+0x3733f90 original): world update for this frame's steps
  kTask2,         // game: frame task 2 (+0x3737d30 original): scene update
  kStepJob,       // game: step job (+0x3734510 original)
  kFrameSim,      // game: task 1 + task 2 + step job of one frame that ran >= 1 step
  kStepSim,       // game: kFrameSim / steps (cost of one sim step)
  kSave,          // ours: everything the sync test does before pass A (all modules)
  kSaveBheap,     //   battle_heap::save (heap copy + .data windows)
  kSaveCow,       //   page_cow::save (re-protect)
  kSaveOther,     //   the rest
  kLoad,          // ours: everything the sync test does before pass B
  kLoadBheap,
  kLoadCow,
  kLoadOther,
  kAfter,         // ours: sync test after() (compare and diagnostics; not needed by real rollback)
  kCowFault,      // ours: one page_cow write fault (copy + unprotect)
  // Frame budget (60 fps = 16.7 ms per frame):
  kChain,         // task 1 start -> step job end (the frame's whole sim chain, our hooks included), no rollback
  kChainRb,       //   the same, frames that rolled back (load + re-run frames + live frame)
  kInterval,      // task 1 start -> next task 1 start, after a frame without rollback
  kIntervalRb,    //   after a rollback frame
  kPresentCall,   // time inside Present (blocked waiting for a free back buffer / vsync)
  kPresentGap,    // Present return -> next Present call (the render thread's own work per frame)
  kSimToPresent,  // step job end -> next Present call
  // Timeline of a frame without rollback, ms after its task 1 started:
  kTlT1End,       // task 1 returned
  kTlT2Start,     // task 2 started
  kTlT2End,       // task 2 returned
  kTlJobStart,    // step job started
  kTlJobEnd,      // step job returned (before our after())
  kTlPresent,     // first Present call after task 1 started
  kCount
};
double now_ms();
void add(Id id, double ms);
struct Scope {
  Id id;
  double t0;
  explicit Scope(Id i) : id(i), t0(now_ms()) {}
  ~Scope() { add(id, now_ms() - t0); }
};
// Logs every 10 s if there are samples (called once per frame from the frame update hook). True if it reported.
bool tick();
void report(const char* why);
}  // namespace rb::perf
