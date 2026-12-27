#include "core/ring.h"

#include <atomic>

namespace rb::ring {
namespace {
std::atomic<uint64_t> g_next{1};    // frame number of the next save
std::atomic<uint64_t> g_latest{0};  // the latest save (or the frame a load went back to)
uint64_t g_loading = 0, g_loaded_from = 0;
std::atomic<size_t> g_depth{1};
}  // namespace

void begin_save() { g_latest = g_next++; }
void skip_save() { ++g_next; }

void begin_load(uint64_t frame) {
  const uint64_t latest = g_latest.load();
  if (!frame || frame > latest) frame = latest;
  g_loading = frame;
  g_loaded_from = latest;
  g_latest = frame;
  g_next = frame + 1;
}

uint64_t latest() { return g_latest.load(); }
size_t save_slot() { return slot_of(g_latest.load()); }
size_t next_slot() { return slot_of(g_next.load()); }
size_t load_slot() { return slot_of(g_loading); }
uint64_t loading() { return g_loading; }
uint64_t loaded_from() { return g_loaded_from; }

void set_depth(size_t d) { g_depth = d < 1 ? 1 : d > kSlots - 1 ? kSlots - 1 : d; }
size_t depth() { return g_depth.load(); }
uint64_t oldest() {
  const uint64_t l = g_latest.load(), d = g_depth.load();
  return l >= d ? l - d + 1 : 1;
}
}  // namespace rb::ring
