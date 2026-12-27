#include "core/battle_heap.h"

#include <windows.h>

#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/write_watch.h"
#include "core/perf.h"
#include "core/sync_test.h"
#include "hooks/alloc_track.h"

namespace rb::battle_heap {
namespace {
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;   // global: memory manager pointer
constexpr uintptr_t kOffBattleHeap = 0x9f0;       // manager slot: wrapper object of the battle heap
constexpr uintptr_t kRvaInnerVtable = 0x4ca3820;  // inner boundary-tag allocator class
constexpr uintptr_t kRvaMtxLock = 0x35f6790;      // _Mtx_lock
constexpr uintptr_t kRvaMtxUnlock = 0x35f680c;    // _Mtx_unlock

// Inner allocator fields (init +0x18eae30, alloc +0x18eb300).
constexpr size_t kFieldsBegin = 0x08, kFieldsEnd = 0x60;  // +0x60 is the mutex: never copied
constexpr size_t kOffHeaderSize = 0x18;  // i64: block header size (0x20)
constexpr size_t kOffFirst = 0x28;       // ptr: first block header
constexpr size_t kOffEnd = 0x30;         // ptr: end of the region
constexpr size_t kOffBins = 0x38;        // ptr: bin table = region base
constexpr size_t kOffMutex = 0x60;

using MtxFn = int(__cdecl*)(void*);

constexpr size_t kRegionSize = 0x1e00000;  // whole heap region (manager constructor)

std::vector<uint8_t> g_fields, g_region;
// Write-watch mode for the region (the arena is write-watched, src/core/write_watch.cpp; ini [debug]
// bheap_watch=1): g_shadow holds region[0, g_shadow_extent) as of the last save. A save copies only the pages
// written since the previous save (plus any growth of the used part); a load puts back only the pages
// written since the save. Instead of copying ~3.5 MB both ways every cycle.
bool g_ww = false;
uintptr_t g_ww_base = 0;
std::vector<uint8_t> g_shadow;
size_t g_shadow_extent = 0, g_saved_used = 0;
std::vector<uintptr_t> g_wbuf;
// Region bytes the save and load ask Windows about: the shadow's extent (only grows), page aligned.
size_t watched_len();
struct WwStats {
  uint64_t saves = 0, loads = 0, save_pages = 0, load_pages = 0, rearms = 0;
} g_wws;
uintptr_t g_inner = 0, g_base = 0;
size_t g_blocks = 0;
std::vector<uintptr_t> g_used;  // in-use block headers at save time (sorted)

// Exe writable sections, saved whole; on load only qwords that point into the heap (saved or
// current value) are written back: the boundary pointers (global list heads, caches...).
struct ExeSection {
  uintptr_t addr;
  size_t size;
};
std::vector<ExeSection> g_exe_secs;
std::vector<uint8_t> g_exe_saved;

// Rollback window (08-rollback-window.md): one slot per saved frame, frame % kSlots. The globals above stay the
// working state of the latest save (or of the frame a load went back to). Each slot keeps what that save
// needs to come back: allocator fields, used extent, block list, the partial .data pages, and the **undo
// record**: the shadow pages this save overwrote (their state at the previous save). Loading frame j < latest
// k: shadow over the pages dirty since k, then undo records k, k-1, ..., j+1 into memory and shadow.
constexpr size_t kSlots = ring::kSlots;
struct Slot {
  bool valid = false;
  uint64_t frame = 0;
  uint64_t prev = 0;  // the save before (frame - 1, or older when the coordinator skipped saves: ring::skip_save)
  std::vector<uint8_t> fields;
  size_t saved_used = 0, blocks = 0;
  std::vector<uintptr_t> used;
  std::vector<uint32_t> undo_off;  // region offsets of the pages in undo_bytes (0x1000 each)
  std::vector<uint8_t> undo_bytes;
  bool partial = false;            // .data: pages in `check`, bytes in exe_pages (compact, same order)
  std::vector<uint32_t> check;
  std::vector<uint8_t> exe_pages;
};
Slot g_slots[kSlots];
uint64_t g_latest = 0;      // frame of the save the globals describe (0: none)
bool g_ring = false;        // the latest save is in the ring (write-watch mode, partial .data)
struct RingStats {
  uint64_t deep_loads = 0, frames_undone = 0, undo_pages = 0, refused = 0;
} g_rs;
void ring_invalidate() {
  for (Slot& sl : g_slots) sl.valid = false;
}

size_t watched_len() { return std::min(kRegionSize, (g_shadow_extent + 0xfff) & ~size_t{0xfff}); }

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}

uintptr_t inner() {
  const uintptr_t mgr = at<uintptr_t>(mem::rva(kRvaMemManager));
  if (!mgr) return 0;
  const uintptr_t wrapper = at<uintptr_t>(mgr + kOffBattleHeap);
  if (!wrapper) return 0;
  const uintptr_t in = wrapper + 8;
  return at<uintptr_t>(in) == mem::rva(kRvaInnerVtable) ? in : 0;
}

struct Lock {
  uintptr_t mtx;
  explicit Lock(uintptr_t in) : mtx(in + kOffMutex) {
    reinterpret_cast<MtxFn>(mem::rva(kRvaMtxLock))(reinterpret_cast<void*>(mtx));
  }
  ~Lock() { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxUnlock))(reinterpret_cast<void*>(mtx)); }
};

// End of the last block's header (the tail block is usually a big free block reaching the region
// end; its body holds nothing). 0 on a malformed chain.
uintptr_t used_end(uintptr_t in, size_t& blocks) {
  const int64_t hdr = at<int64_t>(in + kOffHeaderSize);
  const uintptr_t end = at<uintptr_t>(in + kOffEnd);
  uintptr_t b = at<uintptr_t>(in + kOffFirst);
  blocks = 0;
  if (hdr <= 0 || hdr > 0x100 || !b || b >= end) return 0;
  for (;;) {
    const int64_t size = at<int64_t>(b + 8);
    const uint64_t len = static_cast<uint64_t>(size < 0 ? -size : size);
    ++blocks;
    const uintptr_t next = b + hdr + len;
    if ((len & 0xf) || next <= b) return 0;
    if (next >= end) return b + hdr;
    b = next;
    if (blocks > 50'000'000) return 0;
  }
}
// used_end() and collect_used() in one pass over the chain (the save's walk; ~0.1 ms each).
uintptr_t used_end_collect(uintptr_t in, size_t& blocks, std::vector<uintptr_t>& out) {
  out.clear();
  const int64_t hdr = at<int64_t>(in + kOffHeaderSize);
  const uintptr_t end = at<uintptr_t>(in + kOffEnd);
  uintptr_t b = at<uintptr_t>(in + kOffFirst);
  blocks = 0;
  if (hdr <= 0 || hdr > 0x100 || !b || b >= end) return 0;
  for (;;) {
    const int64_t size = at<int64_t>(b + 8);
    if (size < 0) out.push_back(b);
    const uint64_t len = static_cast<uint64_t>(size < 0 ? -size : size);
    ++blocks;
    const uintptr_t next = b + hdr + len;
    if ((len & 0xf) || next <= b) return 0;
    if (next >= end) return b + hdr;
    b = next;
    if (blocks > 50'000'000) return 0;
  }
}
void collect_used(uintptr_t in, std::vector<uintptr_t>& out) {
  out.clear();
  const int64_t hdr = at<int64_t>(in + kOffHeaderSize);
  const uintptr_t end = at<uintptr_t>(in + kOffEnd);
  for (uintptr_t b = at<uintptr_t>(in + kOffFirst); b && b < end;) {
    const int64_t size = at<int64_t>(b + 8);
    if (size < 0) out.push_back(b);
    const uint64_t len = static_cast<uint64_t>(size < 0 ? -size : size);
    if (!len || (len & 0xf)) break;
    b += hdr + len;
  }
}

// Exe global windows that sim steps write (union of 9 F10 scans, padded to 0x40, app object
// excluded; 05-state.md). They hold containers whose storage is in the battle heap (deques,
// vectors, list heads) plus counters, so they're restored whole. `sim` = seen changing only across
// steps in some scan; the others also change while frozen (ini bheap_exe_mixed=1 adds them).
// Windows restored whenever they changed, pointers or not (camera state: only floats).
struct WholeWindow {
  uintptr_t rva;
  size_t size;
};
constexpr WholeWindow kExeWhole[] = {
    {0x5d6fb40, 0x140},  // sim-only floats (a matrix + 3x4 table rebuilt from an object rotation; not the camera)
    // Battle camera system (static object; *+0x5e6c030 points to it). Pose at +0x30..+0x6c (copy +0x70),
    // watch camera ptr +0xc20, free-camera flag +0xc10, +0xd31. Updated each step by +0x3978870.
    {0x5e6b290, 0xda0},
    // Move-camera tracker (static, *+0x5e82e20; built by +0x39d46d0): per player (stride 0x50) the move
    // the camera last saw (+0x20) and the current one (+0x42). The camera update (+0x39d0db0) switches to
    // a move's camera (mode 1: camsys+0x160) when they differ. Plain numbers, so the heap-pointer rule
    // never restored it: pass B saw the change already consumed (Miyabi cutscene camera).
    {0x5e82d50, 0xd0},
    // Area list flags used by +0x39e14c0 (per-step area visibility update, list object *+0x5e86318):
    // +0x5d515f1/f2/f3 (list +0x28 built for this area, ...), +0x5d556a4 (sequence visibility mode),
    // +0x5d556a8 (area the list was built for), +0x5d02b8d/b8e (visibility update on; cleared when a
    // sequence starts). Plain bytes, so never restored: pass B skipped what pass A did (Miyabi second
    // cutscene: grass shows for half a second, then disappears).
    {0x5d515f0, 0x8},
    {0x5d556a0, 0x10},
    {0x5d02b88, 0x8},
    // Static object of the fighter code (0x180 bytes, *+0x5ec4bf0; zeroed at round setup by +0x3a6c940). Its chunks
    // holding battle-heap pointers were put back, its plain numbers in the other chunks weren't (2026-12-19).
    {0x5ec4a70, 0x178},
};
// Exe words restored exactly (pointers included) whenever they changed, as one unit with their
// neighbours. Battle-flow state (KO, 2026-12-15): the static object at +0x5e5e0c0 holds a std::variant at
// +0x378 (object pointer, heap +0x190) / +0x380 (type index). FUN_14288ad90 (+0x288ad90) switches it at the
// KO to a new 0x30 object (FUN_1428860e0) that links itself into the global lists +0x7eff0d0 (obj+8) and
// +0x7eff0c0 (obj+0x18), and destroys the old one. The pointer's 0x40 chunk was restored (it holds a
// battle-heap pointer) but the index starts the next chunk, so pass B destroyed the old block as the new
// type (vtable 0) and crashed. The old object comes back via aux_heap's held +0x190 frees; pass A's new
// object is dropped (0x30 bytes per rollback across the switch).
struct ExactRange {
  uintptr_t rva;
  size_t size;
};
constexpr ExactRange kExeExact[] = {
    {0x5e5e438, 0x10},  // battle-flow variant: pointer + index
    {0x7eff0c0, 0x8},   // list head (obj+0x18 links)
    {0x7eff0d0, 0x8},   // list head (obj+8 links)
    // Holder +0x220..+0x378 (the variant at +0x378 is above): the round clock bytes (+0x222 seconds,
    // +0x223 hundredths), +0x228, +0x290, the round-switch flag +0x348 (read by +0x3960cf0) and +0x350;
    // +0x388 and +0x3c0.. below. Pass A changed them at the KO -> next round switch and the load left them, so
    // pass B didn't switch (fighters kept the last round's places, then a double free of the KO state
    // object at +0x18eba6b; holder diagnostic, 2026-12-16).
    {0x5e5e2e0, 0x158},
    // +0x388 (step result) alone, then from +0x3c0: +0x390..+0x3c0 are the world's two deferred-callback
    // queues (holder = world +0x940, world static at +0x5e5d780: queues at world+0xcd0 / +0xce8, mutex
    // world+0x8e8). Restoring their headers here fought world_queue (which rebuilds them) and froze the
    // fade-in after the round switch (2026-12-16). +0x3e0..+0xda0 is a random generator's state (624
    // 32-bit words, like an MT19937, plus its index at +0xda0): the round switch draws from it and
    // refills all of it, so it's restored whole.
    {0x5e5e448, 0x8},
    {0x5e5e480, 0x9e8},
    // The match-flow manager: a static object at +0x5e64040 (0x510 bytes, built in place by +0x3968240;
    // the pointer to it, +0x5e64550, follows it). +0x4c8 is its phase, +0x458 / +0x470 / +0x488 / +0x4b0
    // drive the round end (+0x3961800). Only its chunks holding heap pointers were put back, so at the
    // KO -> next round switch pass B started with A's phase ints and took another path (flicker between
    // rounds, then a crash). Its +0 vtable and +8 global list link are left alone. Its containers live
    // in heap +0x930, which page_cow now rolls back whole.
    {0x5e64050, 0x508},
    // Slow-motion requests (world static +0x5e5d780, read by the world update +0x2836300): flag world+0x47b4,
    // a std::map head at +0x47b8 (heap +0x190 block from +0x2840def, rolled back by flow_objs) and its count at
    // +0x47c0. Each step the world update calls the last request (FUN_142834170 +0x2834170), which counts down
    // a delay (+0x47d8) and then a duration (+0x47d4, by +0x47d0, the speed) and writes the game speed. These are
    // plain numbers, so they were never put back: pass B counted the delay down a second time and started
    // slow motion (0.04) one step before pass A; when B's request ended and was erased, the load put the head
    // back but left the count, and the next step called the empty map's head as a request (exec 0x3310,
    // 2026-12-16). +0x47c8/+0x47cc are set from the frame context each frame and left alone.
    {0x5e61f34, 0x14},
    {0x5e61f50, 0x10},
    // Plain numbers of the fighter code (2026-12-19, run 16's desync; written only by +0x3988fe0, +0x39895f0 and
    // +0x3a3b2d0..+0x3ac0600). Plain numbers are only put back with a battle-heap pointer in their 0x40 chunk.
    // +0x5ed850c is the fighters' phase: 1 waiting until both are ready (+0x3a4bc90), 2 ready (intro), 3 left by every
    // fight step (+0x3a4ca20). The intro's update (+0x3a4bb70) sets the round up again when it finds 0 or 3, so a
    // rollback across 2 -> 3 at a fight's start must put the 2 back.
    {0x5ed850c, 0x4},
    {0x5ed844b, 0x1},   // set while a step handles the fighters: ends the loop early
    // Timed choice in a fight (+0x3a9d000, +0x3a9d5a0): counts down every step and draws random numbers.
    {0x5d556ba, 0x1},
    {0x5d556c8, 0x18},
    {0x5eb73e5, 0x2},   // its fighters
    {0x5eb8b68, 0x1},
    {0x5eaa750, 0x2},   // fighter index of +0x3a3b2d0; +0x5eaa751: camera side kept by +0x3a3d200
    {0x5ea914c, 0x4},   // +0x3a3b2d0: angle (copy below) and its current offset
    {0x5ea9de8, 0x8},
    {0x5d559a8, 0x20},  // per-slot tables set at round setup by +0x3a39f90, changed by +0x3abfff0, +0x3ac0600
    {0x5d559d0, 0xa0},
    {0x5d55a70, 0x20},
    {0x5ec3db8, 0x10},  // static object behind *+0x5ec3dc8 (two counters, a flag word, an index)
};
uint64_t g_exact_restores = 0;
bool in_whole_window(uintptr_t rva) {
  for (const auto& w : kExeWhole)
    if (rva >= w.rva && rva < w.rva + w.size) return true;
  return false;
}
// A pointer into committed memory outside the exe image (a heap object we don't roll back). Int pairs
// (0x000000bc00000000), float pairs and pointers into the exe's own statics don't count.
bool looks_heap_ptr(uint64_t v) {
  if ((v >> 32) < 1 || (v >> 32) > 0x7fff || (v & 7) != 0 || (v & 0xffffffffull) == 0) return false;
  const uintptr_t base = mem::image_base();
  if (v >= base && v < base + 0x9000000) return false;
  // The memory manager's arena is committed whole at startup. VirtualQuery on it walks the region's page tables
  // (it reports how far the same attributes extend: 4.2 GB, write-watched): ~0.3 ms a call, 20-30 ms per load
  // on the camera window +0x5e6b000 (2026-12-17).
  if (write_watch::covers(v, 8)) return true;
  MEMORY_BASIC_INFORMATION mbi{};
  return VirtualQuery(reinterpret_cast<const void*>(v), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT;
}

struct ExeWindow {
  uintptr_t rva;
  size_t size;
  bool sim;
};
constexpr ExeWindow kExeState[] = {
    {0x5cffb40, 0x80, false},
    {0x5d02d80, 0x40, false},
    {0x5d12780, 0xc0, false},
    {0x5d15580, 0x40, false},
    {0x5d1b100, 0xc0, false},
    {0x5d1b240, 0x40, false},
    {0x5d1b5c0, 0x180, true},
    {0x5d503c0, 0x40, true},
    {0x5d504c0, 0x40, false},
    {0x5d50580, 0x80, true},
    {0x5d50780, 0x40, true},
    {0x5d50880, 0x40, true},
    {0x5d50900, 0x40, false},
    {0x5d515c0, 0x40, true},
    {0x5d59300, 0x80, false},
    {0x5d59440, 0x40, false},
    {0x5d59580, 0x80, false},
    {0x5d596c0, 0x40, false},
    {0x5d59780, 0x80, true},
    {0x5d59880, 0x40, false},
    {0x5d59dc0, 0x80, true},
    {0x5d5a300, 0x40, true},
    {0x5d5a840, 0x40, true},
    {0x5d5a900, 0x40, false},
    {0x5d5aa80, 0x40, false},
    {0x5d5b980, 0x40, true},
    {0x5d6f400, 0x40, false},
    {0x5d6f480, 0x40, true},
    {0x5d6f580, 0x40, true},
    {0x5d6fb40, 0x140, true},  // sim-only floats, up to +0x5d6fc60 (A.P.O. scan)
    {0x5d6ff80, 0x80, false},
    {0x5e0de80, 0x40, false},
    {0x5e0edc0, 0x40, false},
    {0x5e18c80, 0x40, false},
    {0x5e212c0, 0x80, true},
    {0x5e61f40, 0x40, false},
    {0x5e6b240, 0x40, true},
    {0x5e6b2c0, 0x100, false},
    {0x5e6b940, 0x180, true},
    {0x5e6bb00, 0x40, false},
    {0x5e6bf40, 0xc0, true},
    {0x5e757c0, 0xc0, true},
    {0x5e82d40, 0x100, true},
    // Ends at +0x5e86280: the area list object (static +0x5e86280, 0x98 bytes, *+0x5e86318; built by
    // +0x39e0e70) starts there. Its vector at +0x10 is cleared at an area change (+0x39e0830); left out
    // as "mixed", pass B saw it empty and left A's path (Miyabi). Discovery restores it with the rest.
    {0x5e86180, 0x100, false},
    {0x5e86d80, 0x80, true},
    {0x5e92140, 0x40, true},
    {0x5eaf3c0, 0x40, false},
    {0x7efa280, 0x80, true},
    {0x81a2180, 0x240, false},
    {0x81a2400, 0x280, true},
};

bool known_boundary(uintptr_t addr) {
  const uintptr_t rva = addr - mem::image_base();
  for (const auto& k : kExeState)
    if (rva >= k.rva && rva < k.rva + k.size) return true;
  return false;
}

bool g_full_scan = false, g_with_mixed = false, g_exe_all = false, g_discover = false;

// Discovery mode (default): the whole .data section is saved and any changed 0x40 chunk holding a
// battle-heap pointer is restored, so containers the known list misses (stage objects differ per
// stage) are covered too. Per-chunk class, built once:
enum ChunkClass : uint8_t { kUnlisted, kListedSim, kListedMixed, kAppObject };
constexpr uintptr_t kRvaAppGlobal = 0x5dad680;
constexpr size_t kAppObjectSize = 0x600;
std::vector<uint8_t> g_chunk_class;
int g_whole_ptr_logged = 0;
std::vector<uint8_t> g_chunk_whole;  // 1: restore whenever changed (kExeWhole)
uintptr_t g_data_addr = 0;
size_t g_data_size = 0;
std::unordered_set<uintptr_t> g_discovered;  // unlisted chunks restored at least once (RVA)

// Partial .data (ini [debug] bheap_data_slice = pages per cycle, default 64 (320 until 2026-12-17: 0.21 ms per
// live save; 64 still sweeps the whole section every ~2.5 s at 60 fps); 0 = whole .data every save,
// 38 MB: ~4 ms per save and ~5 ms per load). Each save copies the "hot" pages (every listed window, whole
// window, exact range, and every page where an unlisted chunk was ever restored) plus the next slice of
// the rest, and the load checks only those pages: the whole section is still covered every ~30 cycles.
// A page seen holding a battle-heap pointer becomes hot (mark_hot_if_heap_ptr). A changed chunk found in a slice too, and is appended to pbh_rollback\bheap_hot_<build>.txt, which
// later sessions load. Only chunks that can be restored matter (the rest are left alone anyway).
constexpr size_t kDataPage = 0x1000;
size_t g_slice_pages = 64;
// Verify (ini [debug] bheap_data_verify, default 0 since 2026-12-16: two sessions with it on, 0 missed): the whole .data is still saved and checked; restores
// outside the partial set are done anyway and logged as MISSED (the page becomes hot, and is written to the
// hot file). Same behaviour as the full copy, but it shows what the partial set alone would miss.
bool g_verify = false;
uint64_t g_missed = 0;
std::vector<uint8_t> g_hot;         // per .data page
std::vector<uint32_t> g_hot_list;
std::vector<uint32_t> g_check;      // pages saved at the last save
size_t g_slice_next = 0;
uint64_t g_hot_found = 0;           // pages made hot by a slice this session
bool g_partial = false;             // the last save was partial

uint64_t g_hot_seen = 0;            // pages made hot because they hold a battle-heap pointer, this session

// Chunks the offline sessions found (the hot file of the PC they ran on), built in since 2026-12-19: a fresh
// install has no hot file, so a page outside the listed windows was only covered when a slice happened to pass
// it. Run 14's other PC crashed that way at +0x39dd8ec: the list header at +0x5e8fb68 (chunk +0x5e8fb40) changed
// for the first time between a save and its load, and the load put back the list's storage but not the header.
constexpr uintptr_t kExeHotChunks[] = {
    0x5d55680, 0x5d59d00, 0x5e13a80, 0x5e5e400, 0x5e6a480, 0x5e6a4c0, 0x5e6a500, 0x5e6a540, 0x5e85d40, 0x5e86280,
    0x5e862c0, 0x5e8fb40, 0x5e90600, 0x5e92100, 0x5e92180, 0x5eae740, 0x5eaf600, 0x5ec4a40, 0x5ec4a80, 0x7eff080,
};

std::filesystem::path hot_file() { return config::data_dir() / L"bheap_hot_6b064024.txt"; }
void mark_hot(uintptr_t addr, size_t size) {
  for (uintptr_t a = addr & ~(kDataPage - 1); a < addr + size; a += kDataPage) {
    if (a < g_data_addr || a >= g_data_addr + g_data_size) continue;
    const size_t p = (a - g_data_addr) / kDataPage;
    if (!g_hot[p]) {
      g_hot[p] = 1;
      g_hot_list.push_back(static_cast<uint32_t>(p));
    }
  }
}

struct Timing {
  double save_ms = 0, load_ms = 0, save_max = 0, load_max = 0;
  uint64_t saves = 0, loads = 0;
} g_time;

bool find_data_section() {
  if (g_data_addr) return true;
  const uintptr_t base = mem::image_base();
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto* sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    if (std::memcmp(sec[i].Name, ".data\0", 6) == 0) {
      g_data_addr = base + sec[i].VirtualAddress;
      g_data_size = (sec[i].Misc.VirtualSize + 0x3f) & ~size_t{0x3f};  // pages are mapped past it
      break;
    }
  if (!g_data_addr) return false;
  g_chunk_class.assign(g_data_size / 0x40, kUnlisted);
  const auto mark = [](uintptr_t addr, size_t size, uint8_t cls) {
    if (addr + size <= g_data_addr || addr >= g_data_addr + g_data_size) return;
    for (uintptr_t a = addr & ~uintptr_t{0x3f}; a < addr + size; a += 0x40)
      if (a >= g_data_addr && a < g_data_addr + g_data_size) g_chunk_class[(a - g_data_addr) / 0x40] = cls;
  };
  for (const auto& k : kExeState) mark(mem::rva(k.rva), k.size, k.sim ? kListedSim : kListedMixed);
  g_chunk_whole.assign(g_chunk_class.size(), 0);
  for (const auto& w : kExeWhole)
    for (uintptr_t a = mem::rva(w.rva) & ~uintptr_t{0x3f}; a < mem::rva(w.rva) + w.size; a += 0x40)
      if (a >= g_data_addr && a < g_data_addr + g_data_size) g_chunk_whole[(a - g_data_addr) / 0x40] = 1;
  mark(at<uintptr_t>(mem::rva(kRvaAppGlobal)), kAppObjectSize, kAppObject);
  g_slice_pages = static_cast<size_t>(config::get_int(L"debug", L"bheap_data_slice", 64));
  g_verify = config::get_int(L"debug", L"bheap_data_verify", 0) != 0;
  g_hot.assign((g_data_size + kDataPage - 1) / kDataPage, 0);
  g_hot_list.clear();
  for (const auto& k : kExeState) mark_hot(mem::rva(k.rva), k.size);
  for (const auto& w : kExeWhole) mark_hot(mem::rva(w.rva), w.size);
  for (const auto& e : kExeExact) mark_hot(mem::rva(e.rva), e.size);
  for (uintptr_t c : kExeHotChunks) mark_hot(mem::rva(c), 0x40);
  // Debug mode only: the log is the only file an install has, and a list found on one PC must not make the two PCs
  // roll back different memory.
  size_t from_file = 0;
  if (config::debug()) {
    std::ifstream in(hot_file());
    std::string line;
    while (std::getline(in, line)) {
      const unsigned long long rva = std::strtoull(line.c_str(), nullptr, 16);
      if (rva) {
        mark_hot(mem::rva(rva), 0x40);
        ++from_file;
      }
    }
  }
  if (g_slice_pages)
    RB_LOG("[bheap] exe discovery: .data %.1f MB; %zu hot pages (%zu chunks built in, %zu from the hot file) + %zu pages per save "
           "(whole section every %zu saves)",
           g_data_size / 1048576.0, g_hot_list.size(), std::size(kExeHotChunks), from_file, g_slice_pages, g_hot.size() / g_slice_pages + 1);
  if (g_slice_pages && g_verify) RB_LOG("[bheap] .data verify on: the whole section is still saved and checked");
  else
    RB_LOG("[bheap] exe discovery: .data %.1f MB saved per save, %zu chunks", g_data_size / 1048576.0,
           g_chunk_class.size());
  return true;
}

void find_exe_sections() {
  const bool full = config::get_int(L"debug", L"bheap_exe_scan", 0) != 0;
  const bool mixed = config::get_int(L"debug", L"bheap_exe_mixed", 0) != 0;
  g_exe_secs.clear();
  g_full_scan = full;
  g_with_mixed = mixed;
  g_exe_all = config::get_int(L"debug", L"bheap_exe_all", 0) != 0;  // v8 behaviour: restore every window
  g_discover = !full && !g_exe_all && config::get_int(L"debug", L"bheap_exe_discover", 1) != 0 && find_data_section();
  if (g_discover) {
    g_exe_secs.push_back({g_data_addr, g_data_size});
    return;
  }
  if (!full) {
    for (const auto& k : kExeState)
      if (k.sim || mixed) g_exe_secs.push_back({mem::rva(k.rva), k.size});
    return;
  }
  const uintptr_t base = mem::image_base();
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto* sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    if ((sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) && !(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE))
      g_exe_secs.push_back({base + sec[i].VirtualAddress, (std::max<size_t>(sec[i].Misc.VirtualSize, 8) + 7) & ~size_t{7}});
}

bool in_heap(uint64_t v) { return v >= g_base && v < g_base + kRegionSize; }

// A .data page that holds a battle-heap pointer in a chunk a load may put back is saved every frame from now on,
// before that pointer first changes: waiting for a slice to see a change leaves the first change uncovered.
// Few pages qualify (about 30 of 9391 hold any heap pointer in a runtime dump).
void mark_hot_if_heap_ptr(size_t page) {
  if (g_hot[page]) return;
  const size_t o = page * kDataPage;
  const size_t len = std::min(kDataPage, g_data_size - o);
  const auto* q = reinterpret_cast<const uint64_t*>(g_data_addr + o);
  for (size_t i = 0; i < len / 8; ++i) {
    if (!in_heap(q[i])) continue;
    const uint8_t cls = g_chunk_class[(o + i * 8) / 0x40];
    if (cls == kAppObject || (cls == kListedMixed && !g_with_mixed)) continue;
    const uintptr_t a = g_data_addr + o + i * 8;
    mark_hot(a, 8);
    if (++g_hot_seen <= 64)
      RB_LOG("[bheap] .data page of +0x%llx is hot from now on (holds a battle-heap pointer)",
             static_cast<unsigned long long>(a - mem::image_base()));
    return;
  }
}
long long g_last_load_pages = 0;
int g_slow_loads = 0;
}  // namespace

namespace {
// keep_exe's words.
uintptr_t g_keep[16];
size_t g_keep_n = 0, g_keep_len = 0;
struct KeepRange {
  uintptr_t addr;
  size_t len;
};
KeepRange g_ranges[8];
size_t g_ranges_n = 0;
}  // namespace

bool save(bool quiet, bool slice) {
  if (!build::supported()) return false;
  const uintptr_t in = inner();
  if (!in) {
    RB_LOG("[bheap] battle heap not found (manager +0x9f0, inner vtable mismatch)");
    return false;
  }
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  {
    Lock lock(in);
    const uintptr_t base = at<uintptr_t>(in + kOffBins);
    size_t blocks = 0;
    double tm = perf::now_ms();
    static std::vector<uintptr_t> s_used;  // becomes g_used if the save goes ahead
    const uintptr_t hi = used_end_collect(in, blocks, s_used);
    sync_test::mod_time("s bheap: block walk", perf::now_ms() - tm);
    if (!hi || hi <= base) {
      RB_LOG("[bheap] block chain looks malformed; not saving");
      return false;
    }
    g_fields.assign(reinterpret_cast<uint8_t*>(in + kFieldsBegin), reinterpret_cast<uint8_t*>(in + kFieldsEnd));
    static const bool want_ww = config::get_int(L"debug", L"bheap_watch", 1) != 0;
    const size_t used = hi - base;
    if (want_ww && write_watch::covers(base, kRegionSize)) {
      constexpr size_t kPg = 0x1000;
      if (g_wbuf.empty()) g_wbuf.resize(kRegionSize / kPg + 16);
      bool rearm = !g_ww || g_ww_base != base;
      Slot& slot = g_slots[ring::save_slot()];
      slot.valid = false;
      slot.undo_off.clear();
      slot.undo_bytes.clear();
      if (!rearm) {
        tm = perf::now_ms();
        // Only up to the shadow's extent (~3.5 MB of the 30 MB region; GetWriteWatch costs ~2.3 us per MB):
        // pages past it are copied whole when the used part grows into them (below), and their dirty bits,
        // never reset, just make the next save copy them once more.
        const long long n = write_watch::dirty_pages(base, watched_len(), g_wbuf.data(), g_wbuf.size(), true);
        sync_test::mod_time("s bheap: write watch", perf::now_ms() - tm);
        tm = perf::now_ms();
        if (n < 0 || static_cast<size_t>(n) >= g_wbuf.size()) {
          rearm = true;
        } else {
          slot.undo_off.reserve(static_cast<size_t>(n));
          slot.undo_bytes.reserve(static_cast<size_t>(n) * kPg);
          for (long long i = 0; i < n; ++i) {
            const size_t off = g_wbuf[i] - base;
            if (off >= g_shadow_extent) continue;
            const size_t len = std::min(kPg, kRegionSize - off);
            // Undo record: this page as of the previous save, before the shadow takes the new contents.
            slot.undo_off.push_back(static_cast<uint32_t>(off));
            slot.undo_bytes.insert(slot.undo_bytes.end(), &g_shadow[off], &g_shadow[off] + kPg);
            memcpy(&g_shadow[off], reinterpret_cast<void*>(g_wbuf[i]), len);
          }
          g_wws.save_pages += static_cast<uint64_t>(n);
          if (used > g_shadow_extent) {  // grown: the new part may not be marked (not written since the reset)
            memcpy(&g_shadow[g_shadow_extent], reinterpret_cast<void*>(base + g_shadow_extent), used - g_shadow_extent);
            g_shadow_extent = used;
          }
          sync_test::mod_time("s bheap: page copies", perf::now_ms() - tm);
        }
      }
      if (rearm) {  // reset first, then copy: a write during the copy shows up at the next save
        ++g_wws.rearms;
        ring_invalidate();  // no undo record across a full copy
        write_watch::reset(base, kRegionSize);
        g_shadow.resize(kRegionSize);
        memcpy(g_shadow.data(), reinterpret_cast<void*>(base), used);
        g_shadow_extent = used;
        g_ww_base = base;
      }
      g_ww = true;
      g_saved_used = used;
      ++g_wws.saves;
      g_region.clear();
    } else {
      ring_invalidate();
      g_ww = false;
      g_region.resize(used);
      memcpy(g_region.data(), reinterpret_cast<void*>(base), used);
      g_saved_used = used;
    }
    g_inner = in;
    g_base = base;
    g_blocks = blocks;
    g_used.swap(s_used);
  }
  const double t_exe = perf::now_ms();
  find_exe_sections();
  size_t total = 0;
  for (const auto& s : g_exe_secs) total += s.size;
  g_exe_saved.resize(total);
  g_partial = g_discover && g_slice_pages > 0;
  if (g_partial) {
    g_check = g_hot_list;
    const size_t npages = g_hot.size();
    if (slice || g_verify) {
      for (size_t k = 0; k < g_slice_pages && k < npages; ++k) {
        const size_t p = (g_slice_next + k) % npages;
        if (g_hot[p]) continue;
        g_check.push_back(static_cast<uint32_t>(p));
        mark_hot_if_heap_ptr(p);  // in g_check through the slice now, through the hot list from the next save
      }
      g_slice_next = (g_slice_next + g_slice_pages) % npages;
    }
    if (g_verify) {
      memcpy(g_exe_saved.data(), reinterpret_cast<void*>(g_data_addr), g_data_size);
    } else {
      // Into the frame's slot, compact (the load scatters them into g_exe_saved).
      Slot& slot = g_slots[ring::save_slot()];
      slot.exe_pages.resize(g_check.size() * kDataPage);
      for (size_t i = 0; i < g_check.size(); ++i) {
        const size_t o = g_check[i] * kDataPage;
        memcpy(&slot.exe_pages[i * kDataPage], reinterpret_cast<void*>(g_data_addr + o), std::min(kDataPage, g_data_size - o));
      }
    }
  } else {
    size_t off = 0;
    for (const auto& s : g_exe_secs) {
      memcpy(&g_exe_saved[off], reinterpret_cast<void*>(s.addr), s.size);
      off += s.size;
    }
  }
  sync_test::mod_time(slice ? "s bheap: .data (hot + slice)" : "s bheap: .data (hot only)", perf::now_ms() - t_exe);
  {
    // The frame's slot. Each undo record holds the pages as of the save before, so records chain across skipped
    // frame numbers (ring::skip_save) too; only going back, or a gap past the ring, breaks the chain.
    const uint64_t frame = ring::latest();  // the coordinator's numbering (ring::begin_save before this)
    Slot& slot = g_slots[frame % kSlots];
    if (g_latest && (frame <= g_latest || frame - g_latest >= kSlots)) ring_invalidate();
    slot.prev = g_latest;
    g_ring = g_ww && g_partial && !g_verify;
    if (g_ring) {
      slot.fields = g_fields;
      slot.saved_used = g_saved_used;
      slot.blocks = g_blocks;
      slot.used = g_used;
      slot.partial = true;
      slot.check = g_check;
      slot.frame = frame;
      slot.valid = true;
    } else {
      ring_invalidate();
    }
    g_latest = frame;
  }
  QueryPerformanceCounter(&t1);
  {
    const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
    g_time.save_ms += ms;
    g_time.save_max = std::max(g_time.save_max, ms);
    ++g_time.saves;
  }
  if (!quiet)
    RB_LOG("[bheap] saved %zu blocks, %.1f KB region (base 0x%llx) in %.3f ms", g_blocks, g_saved_used / 1024.0,
         static_cast<unsigned long long>(g_base), (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
  return true;
}

bool load(bool quiet) { return load_frame(0, quiet); }

uint64_t latest_frame() { return g_latest; }

bool can_load(uint64_t frame) {
  if (!frame || frame == g_latest) return g_latest != 0;
  if (!g_ring || frame > g_latest || g_latest - frame >= kSlots) return false;
  // Saved frames latest .. frame, through each slot's save before (skipped frame numbers have none).
  for (uint64_t m = g_latest;;) {
    const Slot& sl = g_slots[m % kSlots];
    if (!sl.valid || sl.frame != m) return false;
    if (m == frame) return true;
    if (sl.prev < frame) return false;  // `frame` wasn't saved
    m = sl.prev;
  }
}

bool load_frame(uint64_t target, bool quiet) {
  const uintptr_t in = inner();
  if (!in || in != g_inner || (g_ww ? g_saved_used == 0 : g_region.empty())) {
    RB_LOG("[bheap] nothing to load (or the heap moved)");
    return false;
  }
  if (!target) target = g_latest;
  if (!can_load(target)) {
    if (g_rs.refused++ < 20)
      RB_LOG("[bheap] can't load frame %llu (latest %llu, ring %s)", (unsigned long long)target,
             (unsigned long long)g_latest, g_ring ? "on" : "off");
    return false;
  }
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  size_t blocks_now = 0;
  std::vector<uintptr_t> used_now, created;
  size_t exe_fixed = 0;
  struct Fix {
    uintptr_t addr;
    uint64_t saved, cur;
  };
  std::vector<Fix> fixes;
  // Phase times (2026-12-17: 1 load in 20 took ~30 ms against a median of ~1 ms): logged when a load is slow.
  LARGE_INTEGER ph[6] = {};
  struct SlowPage {
    double ms;
    uint32_t page;
    size_t fixed;
    bool hot;
  } slow_pages[3] = {};
  {
    Lock lock(in);
    QueryPerformanceCounter(&ph[0]);  // lock held
    used_end_collect(in, blocks_now, used_now);
    for (uintptr_t b : used_now)
      if (!std::binary_search(g_used.begin(), g_used.end(), b)) created.push_back(b);
    if (g_ring) {  // the target frame's fields (the latest's when it's the latest)
      const Slot& sl = g_slots[target % kSlots];
      g_fields = sl.fields;
    }
    memcpy(reinterpret_cast<void*>(in + kFieldsBegin), g_fields.data(), g_fields.size());
    QueryPerformanceCounter(&ph[1]);  // block lists
    if (g_ww) {
      constexpr size_t kPg = 0x1000;
      // All of the shadow, not only the latest save's used part: an older target may use more. A page past the
      // latest's used part that wasn't written between the two saves is in no undo record, so it was skipped
      // and kept what a dropped frame wrote: the last free block's list links (crash +0x18eba6b, 2026-12-20).
      const long long n = write_watch::dirty_pages(g_base, watched_len(), g_wbuf.data(), g_wbuf.size(), false);
      g_last_load_pages = n;
      if (n < 0 || static_cast<size_t>(n) >= g_wbuf.size()) {
        memcpy(reinterpret_cast<void*>(g_base), g_shadow.data(), g_shadow_extent);
      } else {
        // The pages written back keep their dirty bit, so the next save copies them again (same contents).
        for (long long i = 0; i < n; ++i) {
          const size_t off = g_wbuf[i] - g_base;
          if (off < g_shadow_extent) memcpy(reinterpret_cast<void*>(g_wbuf[i]), &g_shadow[off], std::min(kPg, g_shadow_extent - off));
        }
        g_wws.load_pages += static_cast<uint64_t>(n);
      }
      ++g_wws.loads;
      // Older frame: undo records newest first, into memory and shadow (both then hold that frame's state).
      if (target != g_latest) {
        ++g_rs.deep_loads;
        for (uint64_t m = g_latest; m > target; m = g_slots[m % kSlots].prev) {
          Slot& sl = g_slots[m % kSlots];
          for (size_t i = 0; i < sl.undo_off.size(); ++i) {
            const size_t off = sl.undo_off[i];
            const size_t len = std::min(kPg, kRegionSize - off);
            memcpy(reinterpret_cast<void*>(g_base + off), &sl.undo_bytes[i * kPg], len);
            memcpy(&g_shadow[off], &sl.undo_bytes[i * kPg], len);
          }
          g_rs.undo_pages += sl.undo_off.size();
          ++g_rs.frames_undone;
          sl.valid = false;
        }
        const Slot& sl = g_slots[target % kSlots];
        g_saved_used = sl.saved_used;
        g_blocks = sl.blocks;
        g_used = sl.used;
        g_latest = target;
      }
    } else {
      memcpy(reinterpret_cast<void*>(g_base), g_region.data(), g_region.size());
    }
    QueryPerformanceCounter(&ph[2]);  // region pages (+ undo)
    // Partial .data: the target frame's pages, scattered into place for the comparison below.
    if (g_ring) {
      const Slot& sl = g_slots[target % kSlots];
      g_check = sl.check;
      g_partial = true;
      for (size_t i = 0; i < sl.check.size(); ++i) {
        const size_t o = sl.check[i] * kDataPage;
        memcpy(&g_exe_saved[o], &sl.exe_pages[i * kDataPage], std::min(kDataPage, g_data_size - o));
      }
    }
    QueryPerformanceCounter(&ph[3]);  // .data pages scattered
    // Boundary pointers in the exe's globals.
    size_t off = 0;
    for (const auto& s : g_exe_secs) {
      auto* cur = reinterpret_cast<uint64_t*>(s.addr);
      // Kept words (keep_exe): the saved copy takes their current value, so no restore below changes them.
      for (size_t k = 0; k < g_keep_n; ++k) {
        const uintptr_t a = g_keep[k];
        if (a >= s.addr && a + g_keep_len <= s.addr + s.size)
          std::memcpy(&g_exe_saved[off + (a - s.addr)], reinterpret_cast<const void*>(a), g_keep_len);
      }
      for (size_t k = 0; k < g_ranges_n; ++k) {
        const KeepRange& r = g_ranges[k];
        if (r.addr >= s.addr && r.addr + r.len <= s.addr + s.size)
          std::memcpy(&g_exe_saved[off + (r.addr - s.addr)], reinterpret_cast<const void*>(r.addr), r.len);
      }
      const auto* old = reinterpret_cast<const uint64_t*>(&g_exe_saved[off]);
      if (g_discover) {
        // Chunk c (qword index, multiple of 8) of .data.
        const auto chunk = [&](size_t c, bool outside_set) {
          if (std::memcmp(&cur[c], &old[c], 0x40) == 0) return;
          const uint8_t cls = g_chunk_class[c / 8];
          // Whole windows go first: the camera's pose (+0x5e6b2c0) is also a listed mixed window.
          if (cls == kAppObject || (cls == kListedMixed && !g_with_mixed && !g_chunk_whole[c / 8])) return;
          // Whole-state windows (the camera at +0x5d6fb40 is only floats) always; the rest only when
          // they hold battle-heap pointers (restoring every listed sim chunk hung the game: some hold
          // counters other threads wait on).
          if (g_chunk_whole[c / 8]) {
            // Word by word inside the window; pointers outside the battle heap (the watch camera
            // object) are left as they are, so a load can't bring back a freed one.
            bool any = false;
            for (size_t i = c; i < c + 8; ++i) {
              if (cur[i] == old[i]) continue;
              const uintptr_t wr = s.addr + i * 8 - mem::image_base();
              const bool in_win = in_whole_window(wr);
              const bool heap = in_heap(cur[i]) || in_heap(old[i]);
              // A saved null is always put back (nothing to revive): Miyabi's cutscene sets camsys+0x550 in
              // pass A; keeping it made pass B skip the switch to the cutscene camera.
              if (!heap && (!in_win || (old[i] != 0 && (looks_heap_ptr(cur[i]) || looks_heap_ptr(old[i]))))) {
                if (in_win && g_whole_ptr_logged++ < 16)
                  RB_LOG("[bheap] whole window +0x%llx: kept pointer %016llx (saved %016llx)", static_cast<unsigned long long>(wr),
                         static_cast<unsigned long long>(cur[i]), static_cast<unsigned long long>(old[i]));
                continue;
              }
              cur[i] = old[i];
              any = true;
            }
            if (any) {
              exe_fixed += 8;
              if (fixes.size() < 64) fixes.push_back({reinterpret_cast<uintptr_t>(&cur[c]), 0, 0});
            }
            return;
          }
          bool heap_ref = false;
          for (size_t i = c; i < c + 8 && !heap_ref; ++i) heap_ref = in_heap(cur[i]) || in_heap(old[i]);
          if (!heap_ref) return;
          std::memcpy(&cur[c], &old[c], 0x40);
          exe_fixed += 8;
          if (fixes.size() < 64) fixes.push_back({reinterpret_cast<uintptr_t>(&cur[c]), 0, 0});
          const uintptr_t rva = s.addr + c * 8 - mem::image_base();
          if (cls == kUnlisted && g_discovered.insert(rva).second)
            RB_LOG("[bheap] exe chunk +0x%llx restored (not in the known list): %016llx %016llx %016llx %016llx",
                   static_cast<unsigned long long>(rva), static_cast<unsigned long long>(old[c]),
                   static_cast<unsigned long long>(old[c + 1]), static_cast<unsigned long long>(old[c + 2]),
                   static_cast<unsigned long long>(old[c + 3]));
          // Found by a slice (or missed by the partial set, in verify mode): checked every cycle from now on,
          // and in later sessions.
          const size_t page = c * 8 / kDataPage;
          if (g_partial && !g_hot[page]) {
            mark_hot(s.addr + c * 8, 0x40);
            ++g_hot_found;
            if (outside_set) ++g_missed;
            if (config::debug()) std::ofstream(hot_file(), std::ios::app) << std::hex << rva << "\n";
            RB_LOG("[bheap] .data page of +0x%llx is hot from now on (%s)", static_cast<unsigned long long>(rva),
                   outside_set ? "MISSED by the partial set: restored by verify" : "found by a slice");
          }
        };
        if (g_partial) {
          static std::vector<uint8_t> in_set;
          if (g_verify) in_set.assign(g_hot.size(), 0);
          for (uint32_t p : g_check) {
            if (g_verify) in_set[p] = 1;
            LARGE_INTEGER pa, pb;
            QueryPerformanceCounter(&pa);
            const size_t fixed0 = exe_fixed;
            for (size_t c = p * (kDataPage / 8); c < (p + 1) * (kDataPage / 8) && c + 8 <= s.size / 8; c += 8) chunk(c, false);
            QueryPerformanceCounter(&pb);
            const double pms = (pb.QuadPart - pa.QuadPart) * 1000.0 / f.QuadPart;
            if (pms > slow_pages[2].ms) {  // the 3 slowest pages of this load, slowest first
              slow_pages[2] = {pms, p, exe_fixed - fixed0, g_hot[p] != 0};
              std::sort(std::begin(slow_pages), std::end(slow_pages), [](const SlowPage& a, const SlowPage& b) { return a.ms > b.ms; });
            }
          }
          if (g_verify)
            for (size_t c = 0; c + 8 <= s.size / 8; c += 8)
              if (!in_set[c * 8 / kDataPage]) chunk(c, true);
        } else {
          for (size_t c = 0; c < s.size / 8; c += 8) chunk(c, false);
        }
        // Exact ranges (see kExeExact), after the chunks so a chunk can't half-undo them.
        for (const auto& e : kExeExact) {
          const uintptr_t a = mem::rva(e.rva);
          if (a < s.addr || a + e.size > s.addr + s.size) continue;
          const auto* src = reinterpret_cast<const uint8_t*>(old) + (a - s.addr);
          if (std::memcmp(reinterpret_cast<const void*>(a), src, e.size) == 0) continue;
          // Which 4-byte words differ (A's value -> the saved one), for the log.
          char buf[600];
          int len = 0, n = 0;
          buf[0] = 0;
          for (size_t o = 0; o + 4 <= e.size; o += 4) {
            uint32_t now, was;
            std::memcpy(&now, reinterpret_cast<const void*>(a + o), 4);
            std::memcpy(&was, src + o, 4);
            if (now == was) continue;
            ++n;
            if (len < 520) len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%zx %x->%x", o, now, was);
          }
          if (e.size < 4) {
            n = 1;
            len += sprintf_s(buf + len, sizeof(buf) - len, " byte %x->%x", *reinterpret_cast<const uint8_t*>(a), *src);
          }
          std::memcpy(reinterpret_cast<void*>(a), src, e.size);
          exe_fixed += e.size / 8;
          ++g_exact_restores;
          static int s_logged[std::size(kExeExact)] = {};
          const size_t ei = static_cast<size_t>(&e - kExeExact);
          if (s_logged[ei] < 40) {
            ++s_logged[ei];
            RB_LOG("[bheap] exact exe range +0x%llx (0x%zx) put back, %d words:%s", static_cast<unsigned long long>(e.rva),
                   e.size, n, buf);
          }
        }
      } else if (g_full_scan) {  // discovery: heap pointers only
        for (size_t i = 0; i < s.size / 8; ++i) {
          if (cur[i] != old[i] && (in_heap(cur[i]) || in_heap(old[i]))) {
            if (fixes.size() < 64) fixes.push_back({reinterpret_cast<uintptr_t>(&cur[i]), old[i], cur[i]});
            cur[i] = old[i];
            ++exe_fixed;
          }
        }
      } else {
        // Per 0x40 chunk: restore it whole only if it holds a heap pointer (saved or current):
        // containers whose storage is in the heap. Chunks of plain counters/flags/timers are left
        // alone: restoring all of them froze the game (v8, a lock or sync counter among them).
        for (size_t c = 0; c < s.size / 8; c += 8) {
          bool heap_ref = g_exe_all;
          for (size_t i = c; i < c + 8 && i < s.size / 8 && !heap_ref; ++i) heap_ref = in_heap(cur[i]) || in_heap(old[i]);
          if (!heap_ref) continue;
          bool changed = false;
          for (size_t i = c; i < c + 8 && i < s.size / 8; ++i) {
            if (cur[i] != old[i]) {
              cur[i] = old[i];
              ++exe_fixed;
              changed = true;
            }
          }
          if (changed && fixes.size() < 64) fixes.push_back({reinterpret_cast<uintptr_t>(&cur[c]), 0, 0});
        }
      }
      off += s.size;
    }
  }
  QueryPerformanceCounter(&t1);
  {
    const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
    if (ms > 10.0 && g_slow_loads++ < 30) {
      const auto d = [&](const LARGE_INTEGER& a, const LARGE_INTEGER& b) { return (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart; };
      RB_LOG("[bheap] slow load %.1f ms (frame %llu, latest %llu): lock wait %.2f, block lists %.2f, region %.2f (%lld pages), "
             ".data scatter %.2f, exe compare %.2f, rest %.2f",
             ms, (unsigned long long)target, (unsigned long long)g_latest, d(t0, ph[0]), d(ph[0], ph[1]), d(ph[1], ph[2]),
             g_last_load_pages, d(ph[2], ph[3]), d(ph[3], t1), 0.0);
      for (const auto& sp : slow_pages)
        if (sp.ms > 0)
          RB_LOG("[bheap]   .data page +0x%llx (%s): %.2f ms, %zu qwords restored", 
                 (unsigned long long)(g_data_addr + sp.page * kDataPage - mem::image_base()), sp.hot ? "hot" : "slice", sp.ms,
                 sp.fixed);
    }
    g_time.load_ms += ms;
    g_time.load_max = std::max(g_time.load_max, ms);
    ++g_time.loads;
  }
  if (quiet) return true;
  RB_LOG("[bheap] loaded %.1f KB in %.3f ms (%zu blocks before load, %zu after); %zu blocks created since save; "
         "%zu exe global qwords restored%s",
         g_saved_used / 1024.0, (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, blocks_now, g_blocks,
         created.size(), exe_fixed, g_full_scan ? " (full scan: heap pointers only)" : "");
  for (size_t i = 0; g_full_scan && i < created.size() && i < 40; ++i) {
    alloc_track::Block b;
    const uintptr_t user = created[i] + 0x20;
    if (alloc_track::find(user, b))
      RB_LOG("[bheap]   created: block 0x%llx size 0x%zx from +0x%x < +0x%x < +0x%x",
             static_cast<unsigned long long>(user), b.size, b.caller[0], b.caller[1], b.caller[2]);
    else
      RB_LOG("[bheap]   created: block 0x%llx size 0x%llx (not tracked)", static_cast<unsigned long long>(user),
             static_cast<unsigned long long>(-at<int64_t>(created[i] + 8)));
  }
  if (!g_full_scan && !fixes.empty()) {
    char buf[512];
    int len = 0;
    for (size_t i = 0; i < fixes.size() && len < 440; ++i)
      len += sprintf_s(buf + len, sizeof(buf) - len, " +0x%llx", static_cast<unsigned long long>(fixes[i].addr - mem::image_base()));
    RB_LOG("[bheap]   exe chunks restored:%s", buf);
  }
  if (g_full_scan)
    for (const auto& fx : fixes)
      RB_LOG("[bheap]   exe rva +0x%llx: now 0x%llx -> saved 0x%llx%s",
             static_cast<unsigned long long>(fx.addr - mem::image_base()), static_cast<unsigned long long>(fx.cur),
             static_cast<unsigned long long>(fx.saved), known_boundary(fx.addr) ? "" : "  NEW (not in the known list)");
  return true;
}

size_t saved_bytes() { return g_saved_used; }

void log_stats() {
  RB_LOG("[bheap] %llu saves avg %.2f ms (max %.2f), %llu loads avg %.2f ms (max %.2f); %zu unlisted exe chunks "
         "restored so far%s",
         static_cast<unsigned long long>(g_time.saves), g_time.saves ? g_time.save_ms / g_time.saves : 0.0,
         g_time.save_max, static_cast<unsigned long long>(g_time.loads),
         g_time.loads ? g_time.load_ms / g_time.loads : 0.0, g_time.load_max, g_discovered.size(),
         g_discover ? "" : " (discovery off)");
  if (g_wws.saves)
    RB_LOG("[bheap] region write watch: %llu saves (avg %.1f pages copied), %llu loads (avg %.1f pages written since the "
           "save), %llu full copies",
           static_cast<unsigned long long>(g_wws.saves), double(g_wws.save_pages) / g_wws.saves,
           static_cast<unsigned long long>(g_wws.loads), g_wws.loads ? double(g_wws.load_pages) / g_wws.loads : 0.0,
           static_cast<unsigned long long>(g_wws.rearms));
  g_wws = WwStats{};
  RB_LOG("[bheap] rollback window: %s; %llu loads of an older frame (%llu frames undone, %llu undo pages), %llu refused",
         g_ring ? "on (12 frames)" : "off (needs region write watch and partial .data)",
         (unsigned long long)g_rs.deep_loads, (unsigned long long)g_rs.frames_undone, (unsigned long long)g_rs.undo_pages,
         (unsigned long long)g_rs.refused);
  g_rs = RingStats{};
  if (g_partial)
    RB_LOG("[bheap] partial .data: %zu hot pages, %llu found by a change and %llu by a heap pointer this session (%llu MISSED by the partial set%s)",
           g_hot_list.size(), static_cast<unsigned long long>(g_hot_found), static_cast<unsigned long long>(g_hot_seen), static_cast<unsigned long long>(g_missed),
           g_verify ? ", restored by verify" : "");
  g_time = Timing{};
}

void keep_exe(const uintptr_t* addrs, size_t n, size_t len) {
  g_keep_n = std::min(n, std::size(g_keep));
  for (size_t i = 0; i < g_keep_n; ++i) g_keep[i] = addrs[i];
  g_keep_len = len;
}

void keep_range(uintptr_t addr, size_t len) {
  if (g_ranges_n < std::size(g_ranges)) g_ranges[g_ranges_n++] = KeepRange{addr, len};
}

bool region(uintptr_t& base, uintptr_t& end, uintptr_t& wrapper) {
  const uintptr_t in = inner();
  if (!in) return false;
  base = at<uintptr_t>(in + 0x20);
  end = at<uintptr_t>(in + kOffEnd);
  wrapper = in - 8;
  return base && end > base;
}

bool copy_region(std::vector<uint8_t>& out, uintptr_t& base) {
  const uintptr_t in = inner();
  if (!in) return false;
  Lock lock(in);
  base = at<uintptr_t>(in + kOffBins);
  size_t blocks = 0;
  const uintptr_t hi = used_end(in, blocks);
  if (!hi || hi <= base) return false;
  out.resize(hi - base);
  memcpy(out.data(), reinterpret_cast<void*>(base), hi - base);
  return true;
}

void block_headers(std::vector<uintptr_t>& out) {
  out.clear();
  const uintptr_t in = inner();
  if (!in) return;
  Lock lock(in);
  const int64_t hdr = at<int64_t>(in + kOffHeaderSize);
  const uintptr_t end = at<uintptr_t>(in + kOffEnd);
  for (uintptr_t b = at<uintptr_t>(in + kOffFirst); b && b < end;) {
    out.push_back(b);
    const int64_t size = at<int64_t>(b + 8);
    const uint64_t len = static_cast<uint64_t>(size < 0 ? -size : size);
    if (!len || (len & 0xf)) break;
    b += hdr + len;
  }
}

// Any heap of this allocator class (the battle heap, or e.g. +0x1530 for the freeze check).
bool check_inner(uintptr_t in, const char* name, const char* where, int& reported) {
  char problem[200] = {};
  size_t blocks = 0, free_blocks = 0;
  {
    Lock lock(in);
    const int64_t hdr = at<int64_t>(in + kOffHeaderSize);
    const uintptr_t first = at<uintptr_t>(in + kOffFirst), end = at<uintptr_t>(in + kOffEnd);
    const auto inside = [&](uintptr_t p) { return p >= first && p < end; };
    uintptr_t prev = 0;
    for (uintptr_t b = first; b && b < end && !problem[0];) {
      ++blocks;
      if (prev && at<uintptr_t>(b) != prev)
        sprintf_s(problem, "block 0x%llx: previous-block link 0x%llx, expected 0x%llx", (unsigned long long)b,
                  (unsigned long long)at<uintptr_t>(b), (unsigned long long)prev);
      const int64_t size = at<int64_t>(b + 8);
      const uint64_t len = static_cast<uint64_t>(size < 0 ? -size : size);
      if (!problem[0] && (!len || (len & 0xf)))
        sprintf_s(problem, "block 0x%llx: bad size 0x%llx", (unsigned long long)b, (unsigned long long)size);
      if (!problem[0] && size > 0) {  // free: doubly linked into a bin
        ++free_blocks;
        const uintptr_t pf = at<uintptr_t>(b + 0x10), nf = at<uintptr_t>(b + 0x18);
        if (nf && (!inside(nf) || at<uintptr_t>(nf + 0x10) != b))
          sprintf_s(problem, "free block 0x%llx: next 0x%llx doesn't link back", (unsigned long long)b,
                    (unsigned long long)nf);
        else if (pf && (!inside(pf) || at<uintptr_t>(pf + 0x18) != b))
          sprintf_s(problem, "free block 0x%llx: prev 0x%llx doesn't link forward", (unsigned long long)b,
                    (unsigned long long)pf);
      }
      prev = b;
      b += hdr + len;
    }
    const int bins = at<int32_t>(in + 0x44);
    const uintptr_t table = at<uintptr_t>(in + kOffBins);
    for (int i = 0; i < bins && bins < 0x10000 && !problem[0]; ++i) {
      size_t n = 0;
      for (uintptr_t f = at<uintptr_t>(table + 8 * i); f && !problem[0]; f = at<uintptr_t>(f + 0x18)) {
        if (!inside(f) || at<int64_t>(f + 8) <= 0)
          sprintf_s(problem, "bin %d: node 0x%llx is not a free block (size 0x%llx)", i, (unsigned long long)f,
                    inside(f) ? (unsigned long long)at<int64_t>(f + 8) : 0ull);
        else if (++n > free_blocks)
          sprintf_s(problem, "bin %d: list longer than the %zu free blocks (cycle)", i, free_blocks);
      }
    }
  }
  if (!problem[0]) return true;
  if (reported++ < 8) RB_LOG("[bheap] CORRUPT %s %s: %s (%zu blocks walked)", name, where, problem, blocks);
  return false;
}

bool check(const char* where) {
  const uintptr_t in = inner();
  if (!in) return true;
  static int reported = 0;
  return check_inner(in, "battle heap", where, reported);
}

bool slot_ok(uintptr_t slot) {
  const uintptr_t mgr = at<uintptr_t>(mem::rva(kRvaMemManager));
  if (!mgr) return true;
  const uintptr_t wrapper = at<uintptr_t>(mgr + slot);
  if (!wrapper) return true;
  const uintptr_t in = wrapper + 8;
  const uintptr_t first = at<uintptr_t>(in + kOffFirst), end = at<uintptr_t>(in + kOffEnd);
  if (at<int64_t>(in + kOffHeaderSize) != 0x20 || !first || end <= first || !at<uintptr_t>(in + kOffBins)) return true;
  int quiet = 1 << 30;  // never logs
  return check_inner(in, "", "", quiet);
}

bool check_slot(uintptr_t slot, const char* where) {
  const uintptr_t mgr = at<uintptr_t>(mem::rva(kRvaMemManager));
  if (!mgr) return true;
  const uintptr_t wrapper = at<uintptr_t>(mgr + slot);
  if (!wrapper) return true;
  const uintptr_t in = wrapper + 8;
  // Same field layout as the battle heap's inner allocator (header size 0x20, first < end, bin table set).
  const uintptr_t first = at<uintptr_t>(in + kOffFirst), end = at<uintptr_t>(in + kOffEnd);
  if (at<int64_t>(in + kOffHeaderSize) != 0x20 || !first || end <= first || !at<uintptr_t>(in + kOffBins)) {
    static bool logged = false;
    if (!logged) RB_LOG("[bheap] heap +0x%llx: not the boundary-tag layout; not checked", (unsigned long long)slot);
    logged = true;
    return true;
  }
  static int reported = 0;
  char name[32];
  sprintf_s(name, "heap +0x%llx", (unsigned long long)slot);
  return check_inner(in, name, where, reported);
}

void exe_windows(std::vector<std::pair<uintptr_t, size_t>>& out) {
  out.clear();
  for (const auto& k : kExeState) out.emplace_back(mem::rva(k.rva), k.size);
}
}  // namespace rb::battle_heap
