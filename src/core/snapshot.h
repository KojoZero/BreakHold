#pragma once
#include <cstdint>
#include <vector>

namespace rb::snapshot {
// First save/load experiment (Phase 3). The field list comes from the last state scan (F10):
// every 8-byte-resolution range that changed across a sim step. Save copies those bytes;
// load writes them back. Both run on the game's update thread, at the start of the per-frame
// update (between sim steps), via frame_step.
// What a range is; ini [debug] snapshot_scope is a mask of these, read at each save.
enum Tag : uint32_t {
  kFighters = 1,     // P1/P2 fighter objects, whole
  kExeSim = 2,       // exe globals changed only by steps (8-byte fields)
  kFighterHeap = 4,  // other changed pages in the fighter heap
  kExeMixed = 8,     // exe globals changed by steps and while idle
  // Fighter objects, but on load only 8-byte values that don't look like heap/exe pointers are
  // written back; pointer-like differences are kept as they are and logged (to map the
  // fighter's dynamic sub-object pointers).
  kFighterValues = 16,
  // The whole battle heap (manager +0x9f0) with its allocator state: battle_heap.h. Default.
  kBattleHeap = 32,
};

struct Range {
  uintptr_t addr;
  uint32_t size;
  uint32_t tag;
};

void set_ranges(std::vector<Range> ranges);  // replaces the candidate list (drops any saved state)
void request_save();                         // F11
void request_load();                         // F9

// Called by frame_step before each per-frame update.
void on_frame();
}  // namespace rb::snapshot
