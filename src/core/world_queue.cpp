#include "core/world_queue.h"

#include <windows.h>

#include <array>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"

namespace rb::world_queue {
namespace {
constexpr uintptr_t kRvaWorld = 0x5e63390;       // global: world object
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;  // global: memory manager
constexpr uintptr_t kOffHeap = 0x4b0;            // manager slot: heap of the queue's storage
// Queues at world+0xce8 (deferred callbacks, push +0x395f3b0, drained by the scene update +0x2835f70)
// and world+0xcd0 (same entry type and mutex, push +0x395f490: the battle flow uses it at the KO ->
// next round switch, +0x3960cf0). Both under the mutex at world+0x8e8, storage in heap +0x4b0.
// For +0xcd0 every live entry at the load came from the rolled-back step (mark() doesn't apply).
struct QueueDef {
  uintptr_t off;
  bool marked;  // entries pushed after mark() are kept
  const char* name;
};
constexpr QueueDef kQueues[] = {{0xce8, true, "+0xce8"}, {0xcd0, false, "+0xcd0"}};
constexpr size_t kQueueN = std::size(kQueues);
constexpr uintptr_t kOffMutex = 0x8e8;           // world: _Mtx guarding them
constexpr uintptr_t kRvaMtxLock = 0x35f6790;
constexpr uintptr_t kRvaMtxUnlock = 0x35f680c;
constexpr size_t kEntry = 0x28;

using Entry = std::array<uint64_t, 5>;
using MtxFn = int(__cdecl*)(void*);
using AllocFn = uintptr_t(__fastcall*)(uintptr_t heap, size_t size, size_t align, const void* tag);
using FreeFn = void(__fastcall*)(uintptr_t heap, uintptr_t ptr);

struct Tag {
  uint32_t id = 0x35, pad = 0;
  uint64_t zero = 0;
};

// Per rollback-window slot (ring::kSlots): the world and the queues' entries at that frame's save.
uintptr_t g_world[ring::kSlots] = {};
bool g_valid[ring::kSlots] = {};
struct QState {
  std::vector<Entry> saved[ring::kSlots];
  size_t mark = SIZE_MAX;  // live entries [0, mark) belong to rolled-back frames; SIZE_MAX = all
  uintptr_t live[3] = {};
  bool live_valid = false;
};
QState g_q[kQueueN];
struct Stats {
  uint64_t loads = 0, restored = 0, dropped = 0, kept = 0, regrown = 0, saves_nonempty = 0;
} g_st[kQueueN];
int g_logged = 0;

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}

uintptr_t world() { return build::supported() ? at<uintptr_t>(mem::rva(kRvaWorld)) : 0; }

struct Lock {
  uintptr_t m;
  explicit Lock(uintptr_t w) : m(w + kOffMutex) { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxLock))(reinterpret_cast<void*>(m)); }
  ~Lock() { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxUnlock))(reinterpret_cast<void*>(m)); }
};

size_t count(uintptr_t b, uintptr_t e) { return b && e > b ? (e - b) / kEntry : 0; }

void load_one(uintptr_t w, size_t qi, size_t slot) {
  const uintptr_t off = kQueues[qi].off;
  QState& q = g_q[qi];
  const std::vector<Entry>& saved = q.saved[slot];
  Stats& st = g_st[qi];
  // The battle heap's .data restore may have rewound the header: use the live one.
  if (q.live_valid)
    for (int k = 0; k < 3; ++k) at<uintptr_t>(w + off + 8 * k) = q.live[k];
  q.live_valid = false;
  const uintptr_t b = at<uintptr_t>(w + off), e = at<uintptr_t>(w + off + 8), cap = at<uintptr_t>(w + off + 0x10);
  const size_t live = count(b, e);
  const size_t mark = kQueues[qi].marked ? (q.mark > live ? live : q.mark) : live;
  std::vector<Entry> later(live - mark);
  if (!later.empty()) std::memcpy(later.data(), reinterpret_cast<void*>(b + mark * kEntry), later.size() * kEntry);
  const size_t need = saved.size() + later.size();
  uintptr_t nb = b, ncap = cap;
  if (need && (!b || need * kEntry > cap - b)) {
    const uintptr_t heap = at<uintptr_t>(at<uintptr_t>(mem::rva(kRvaMemManager)) + kOffHeap);
    const Tag tag;
    nb = reinterpret_cast<AllocFn>(at<uintptr_t>(at<uintptr_t>(heap) + 0x38))(heap, need * kEntry, 8, &tag);
    if (!nb) {
      RB_LOG("[wqueue] %s: couldn't allocate %zu entries; queue left as is", kQueues[qi].name, need);
      return;
    }
    if (b) reinterpret_cast<FreeFn>(at<uintptr_t>(at<uintptr_t>(heap) + 0x58))(heap, b);  // dropped, not destroyed
    ncap = nb + need * kEntry;
    ++st.regrown;
  }
  if (!saved.empty()) std::memcpy(reinterpret_cast<void*>(nb), saved.data(), saved.size() * kEntry);
  if (!later.empty()) std::memcpy(reinterpret_cast<void*>(nb + saved.size() * kEntry), later.data(), later.size() * kEntry);
  at<uintptr_t>(w + off) = nb;
  at<uintptr_t>(w + off + 8) = nb + need * kEntry;
  at<uintptr_t>(w + off + 0x10) = ncap;
  ++st.loads;
  st.restored += saved.size();
  st.dropped += mark;
  st.kept += later.size();
  if ((mark || !saved.empty() || !later.empty()) && g_logged < 40) {
    ++g_logged;
    RB_LOG("[wqueue] %s load: %zu live entries (%zu from rolled-back frames dropped, %zu pushed after the step kept), "
           "%zu saved restored",
           kQueues[qi].name, live, mark, later.size(), saved.size());
  }
}
}  // namespace

void save() {
  const size_t slot = ring::save_slot();
  g_valid[slot] = false;
  const uintptr_t w = world();
  if (!w) return;
  Lock lock(w);
  for (size_t qi = 0; qi < kQueueN; ++qi) {
    QState& q = g_q[qi];
    q.mark = SIZE_MAX;
    const uintptr_t off = kQueues[qi].off;
    const uintptr_t b = at<uintptr_t>(w + off), e = at<uintptr_t>(w + off + 8);
    const size_t n = count(b, e);
    q.saved[slot].resize(n);
    if (n) std::memcpy(q.saved[slot].data(), reinterpret_cast<void*>(b), n * kEntry);
    if (n) ++g_st[qi].saves_nonempty;
  }
  g_world[slot] = w;
  g_valid[slot] = true;
}

void mark() {
  const size_t slot = ring::save_slot();
  if (!g_valid[slot]) return;
  const uintptr_t w = world();
  if (w != g_world[slot]) return;
  Lock lock(w);
  for (size_t qi = 0; qi < kQueueN; ++qi)
    g_q[qi].mark = count(at<uintptr_t>(w + kQueues[qi].off), at<uintptr_t>(w + kQueues[qi].off + 8));
}

void pre_load() {
  for (QState& q : g_q) q.live_valid = false;
  const size_t slot = ring::load_slot();
  const uintptr_t w = world();
  if (!g_valid[slot] || w != g_world[slot]) return;
  for (size_t qi = 0; qi < kQueueN; ++qi) {
    for (int k = 0; k < 3; ++k) g_q[qi].live[k] = at<uintptr_t>(w + kQueues[qi].off + 8 * k);
    g_q[qi].live_valid = true;
  }
}

void load() {
  const size_t slot = ring::load_slot();
  const uintptr_t w = world();
  if (!g_valid[slot] || w != g_world[slot]) return;
  Lock lock(w);
  for (size_t qi = 0; qi < kQueueN; ++qi) load_one(w, qi, slot);
}

void close() {
  for (bool& v : g_valid) v = false;
  for (QState& q : g_q) {
    for (auto& sv : q.saved) sv.clear();
    q.mark = SIZE_MAX;
    q.live_valid = false;
  }
}

void log_stats() {
  for (size_t qi = 0; qi < kQueueN; ++qi) {
    const Stats& st = g_st[qi];
    RB_LOG("[wqueue] %s: %llu loads: %llu entries restored, %llu dropped, %llu kept; %llu regrown; %llu saves with entries",
           kQueues[qi].name, static_cast<unsigned long long>(st.loads), static_cast<unsigned long long>(st.restored),
           static_cast<unsigned long long>(st.dropped), static_cast<unsigned long long>(st.kept),
           static_cast<unsigned long long>(st.regrown), static_cast<unsigned long long>(st.saves_nonempty));
  }
}
}  // namespace rb::world_queue
