#include "hooks/alloc_track.h"

#include <windows.h>
#include <intrin.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "core/config.h"
#include "hooks/frame_step.h"

namespace rb::alloc_track {
namespace {
constexpr uintptr_t kRvaMemManager = 0x5d5ba18;  // global: memory manager pointer
constexpr size_t kManagerScan = 0x2600;           // bytes of the manager holding heap objects

// The manager's heap objects are thin wrappers (inner allocator at self+8) of four classes.
// Their vtable slots (05-state.md, "Allocator"):
//   +0x28 alloc(size, align)        +0x38 alloc(size, align, tag*)
//   +0x48 realloc(ptr, size, tag*)  +0x50 realloc(ptr, size, align, tag*)  +0x58 free(ptr)
// calloc slots (+0x30/+0x40) call +0x28/+0x38 through the vtable, so they're covered.
enum Kind { kAlloc2, kAlloc3, kAlloc48, kRealloc50, kFree, kKinds };
const char* kKindNames[kKinds] = {"alloc+28", "alloc+38", "realloc+48", "realloc+50", "free+58"};
constexpr int kFamilies = 4;
constexpr uintptr_t kSlots[kFamilies][kKinds] = {
    {0xe67fe0, 0xe67f00, 0xe67e20, 0xe67da0, 0xe67d60},  // vtable +0x4ca3cb8 (manager+0x9f0)
    {0xe68b00, 0xe68a20, 0xe68940, 0xe688c0, 0xe68880},  // vtable +0x4ca3190 and others
    {0xe68580, 0xe684a0, 0xe683c0, 0xe68340, 0xe68300},  // vtable +0x4ca2850, +0x4ca3238
    {0xe67a40, 0xe67960, 0xe67880, 0xe67800, 0xe677c0},  // vtable +0x4ca38c8 and others
};

using Fn = uintptr_t(__fastcall*)(void* self, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6);
Fn g_orig[kFamilies][kKinds] = {};

struct Entry {
  size_t size;
  uintptr_t heap;
  uint32_t tag;
  uint32_t caller[3];
};
std::mutex g_mutex;
std::map<uintptr_t, Entry> g_blocks;
// Blocks whose free the policy held (kKeep): still allocated, but the game is done with them. real_free() drops the
// record; given_back() puts the block back in g_blocks when a load returns it to the game.
std::map<uintptr_t, Entry> g_kept;
size_t g_bytes = 0;
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_calls[kKinds] = {};
std::atomic<int> g_logged[kKinds] = {};
uintptr_t g_manager = 0;
std::atomic<Listener> g_listener{nullptr};
std::atomic<Listener> g_listener2{nullptr};  // set_watcher (orphans)
std::atomic<const Policy*> g_policy{nullptr};
thread_local bool t_bypass = false;  // inside real_free: no policy

uint32_t to_rva(void* p) {
  const uintptr_t a = reinterpret_cast<uintptr_t>(p), base = mem::image_base();
  return a >= base && a - base < 0x10000000 ? static_cast<uint32_t>(a - base) : 0;
}

uint32_t read_tag(uintptr_t tag) {
  __try {
    return tag ? *reinterpret_cast<const uint32_t*>(tag) : 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}

// Stack captures cost ~15% of a re-run frame under Ctrl+F4 (2026-12-17 profile: RtlCaptureStackBackTrace on every
// allocation and free). Only caller[0] is used by real logic (policies, listeners); the deeper callers and the free
// history are for logs. ini [debug] net_lean_stacks: 1 (default) = in rollback play only the return address, and frees
// are recorded without a stack, except the first 32 of a frame in heap +0x1470 (the +0x323deb3 crash reads an object
// that seems to have been freed there); 0 = full stacks as in the sync tests.
bool lean() {
  static const bool on = config::get_int(L"debug", L"net_lean_stacks", 1) != 0;
  return on && sync_test::net_on();
}

}  // namespace
bool lean_stacks() { return lean(); }
namespace {

__declspec(noinline) void add(uintptr_t p, size_t size, void* self, uint32_t tag, void* ret) {
  void* frames[3] = {ret, nullptr, nullptr};
  if (!lean()) RtlCaptureStackBackTrace(2, 3, frames, nullptr);  // skip add and the detour: [0] = game code calling the heap
  const Entry e{size, reinterpret_cast<uintptr_t>(self), tag, {to_rva(frames[0]), to_rva(frames[1]), to_rva(frames[2])}};
  {
    std::lock_guard lock(g_mutex);
    auto it = g_blocks.find(p);
    if (it != g_blocks.end()) g_bytes -= it->second.size;  // freed by a path we don't see, then reused
    g_blocks[p] = e;
    g_bytes += size;
  }
  if (const Listener fn = g_listener.load()) fn(Event{false, e.heap, p, size, e.caller[0]});
  if (const Listener fn = g_listener2.load()) fn(Event{false, e.heap, p, size, e.caller[0]});
  if (const Policy* pol = g_policy.load(); pol && pol->on_alloc) pol->on_alloc(e.heap, p);
}

// --- Free history (alloc_track.h) ---
constexpr size_t kFreeHist = 1 << 19;  // ~50 MB
FreeRec g_frees[kFreeHist];
std::atomic<uint64_t> g_free_n{0};
int g_free_mode = -1;  // ini [debug] free_history

__declspec(noinline) void free_rec(uintptr_t p, size_t size, uintptr_t heap, uint32_t caller) {
  if (g_free_mode < 0) g_free_mode = config::get_int(L"debug", L"free_history", 1);
  if (!g_free_mode || (g_free_mode == 1 && !sync_test::active())) return;
  bool stack = !lean();
  if (!stack && heap_offset(heap) == 0x1470) {
    static std::atomic<uint64_t> s_frame{0};
    static std::atomic<int> s_n{0};
    const uint64_t f = ring::latest();
    if (s_frame.exchange(f) != f) s_n = 0;
    stack = s_n.fetch_add(1) < 32;
  }
  FreeRec& r = g_frees[g_free_n.fetch_add(1) & (kFreeHist - 1)];
  r.ptr = 0;  // not matched while half written
  void* fr[16] = {};
  const USHORT n = stack ? RtlCaptureStackBackTrace(2, 16, fr, nullptr) : 0;
  int k = 0;
  for (USHORT i = 0; i < n && k < 8; ++i)
    if (const uint32_t v = to_rva(fr[i])) r.stack[k++] = v;
  for (; k < 8; ++k) r.stack[k] = 0;
  r.heap = heap;
  r.size = size;
  r.alloc_caller = caller;
  r.latest = ring::latest();
  r.loading = ring::loading();
  r.ms = GetTickCount();
  r.tid = GetCurrentThreadId();
  r.flags = static_cast<uint8_t>((sync_test::in_step() ? kFreeInStep : 0) | (sync_test::in_rerun() ? kFreeRerun : 0) |
                                 (frame_step::on_sim_thread() ? kFreeSimThread : 0));
  std::atomic_thread_fence(std::memory_order_release);
  r.ptr = p;
}

void remove(uintptr_t p, void* self, bool kept = false) {
  Event ev{true, reinterpret_cast<uintptr_t>(self), p, 0, 0};
  {
    std::lock_guard lock(g_mutex);
    auto it = g_blocks.find(p);
    if (it != g_blocks.end()) {
      ev.size = it->second.size;
      ev.caller = it->second.caller[0];
      g_bytes -= it->second.size;
      if (kept) g_kept[p] = it->second;
      g_blocks.erase(it);
    }
  }
  if (p) free_rec(p, ev.size, ev.heap, ev.caller);
  if (const Listener fn = g_listener.load()) fn(ev);
  if (const Listener fn = g_listener2.load()) fn(ev);
}

// --- Heap +0x1530 free guard (cloth / animation scratch, 2026-12-16) ----------------------------------------
// Depth-6 sync test: a free in heap +0x1530 from the cloth code (+0x2d8abcc -> scratch free +0x9f31bc) found a
// garbage block size (+0xfa92e5), right after the cloth scratch arena; no heap check had flagged the chain
// before. While the sync test runs, each free there has its block header checked under the heap's mutex
// (allocated, size inside the heap, next block's back link, previous block's extent). A bad one is logged
// with its stack and that address's recent alloc/free history, then skipped (leaked) instead of corrupting
// the heap.
constexpr size_t kGuardSlot = 0x1530;
constexpr uintptr_t kRvaHeapMtxLock = 0x35f6790, kRvaHeapMtxUnlock = 0x35f680c;
using HeapMtx_t = int(__cdecl*)(void*);
std::atomic<uintptr_t> g_guard_heap{0};
struct Hist {
  uintptr_t ptr;
  size_t size;
  uint64_t latest, loading;
  uint32_t ms, tid;
  uint32_t stack[6];
  bool free;
};
constexpr size_t kHist = 1 << 15;
Hist g_hist[kHist];
std::atomic<uint64_t> g_hist_n{0};
std::atomic<uint64_t> g_guard_checked{0}, g_guard_bad{0};
std::atomic<int> g_guard_logged{0};
uintptr_t g_manager_for_guard = 0;  // set in install()

uintptr_t guard_heap() {
  uintptr_t h = g_guard_heap.load(std::memory_order_relaxed);
  if (!h && g_manager_for_guard) {
    h = *reinterpret_cast<uintptr_t*>(g_manager_for_guard + kGuardSlot);
    g_guard_heap = h;
  }
  return h;
}

uint32_t rva_or0(void* p) {
  const uintptr_t a = reinterpret_cast<uintptr_t>(p), base = mem::image_base();
  return a >= base && a - base < 0x10000000 ? static_cast<uint32_t>(a - base) : 0;
}

__declspec(noinline) void hist_add(uintptr_t p, size_t size, bool is_free) {
  Hist& h = g_hist[g_hist_n.fetch_add(1) & (kHist - 1)];
  void* fr[8] = {};
  const USHORT n = RtlCaptureStackBackTrace(2, 8, fr, nullptr);
  h.ptr = 0;  // not matched while half written
  h.size = size;
  h.latest = ring::latest();
  h.loading = ring::loading();
  h.ms = GetTickCount();
  h.tid = GetCurrentThreadId();
  // First six frames inside the exe (skips our own detours)
  int k = 0;
  for (USHORT i = 0; i < n && k < 6; ++i)
    if (const uint32_t r = rva_or0(fr[i])) h.stack[k++] = r;
  for (; k < 6; ++k) h.stack[k] = 0;
  h.free = is_free;
  h.ptr = p;
}

// Header check under the heap mutex. Returns nullptr if fine, else a reason; hdr[] gets the words read.
const char* check_free(uintptr_t heap, uintptr_t p, int64_t hdr[6]) {
  const uintptr_t in = heap + 8;
  const auto lock = reinterpret_cast<HeapMtx_t>(mem::rva(kRvaHeapMtxLock));
  const auto unlock = reinterpret_cast<HeapMtx_t>(mem::rva(kRvaHeapMtxUnlock));
  void* mtx = reinterpret_cast<void*>(in + 0x60);
  const char* why = nullptr;
  lock(mtx);
  __try {
    const auto f = [&](size_t off) { return *reinterpret_cast<const uintptr_t*>(in + off); };
    const uintptr_t hs = f(0x18), first = f(0x28), end = f(0x30);
    const uintptr_t H = p - hs;
    if (H < first || p >= end) {
      why = "pointer outside the heap";
    } else {
      const int64_t* h = reinterpret_cast<const int64_t*>(H);
      hdr[0] = h[0];
      hdr[1] = h[1];
      if (h[1] >= 0) {
        why = "block is already free (double free)";
      } else if (static_cast<uint64_t>(-h[1]) > end - p) {
        why = "block size runs past the heap end";
      } else {
        const uintptr_t next = p + static_cast<uintptr_t>(-h[1]);
        if (next < end) {
          const int64_t* nx = reinterpret_cast<const int64_t*>(next);
          hdr[2] = nx[0];
          hdr[3] = nx[1];
          if (static_cast<uintptr_t>(nx[0]) != H) why = "next block's back link doesn't point here";
        }
        const uintptr_t prev = static_cast<uintptr_t>(h[0]);
        if (!why && prev) {
          if (prev < first || prev >= H) {
            why = "back link outside the heap";
          } else {
            const int64_t* pv = reinterpret_cast<const int64_t*>(prev);
            hdr[4] = pv[0];
            hdr[5] = pv[1];
            const uint64_t plen = static_cast<uint64_t>(pv[1] < 0 ? -pv[1] : pv[1]);
            if (prev + hs + plen != H) why = "previous block doesn't end here";
          }
        }
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    why = "header unreadable";
  }
  unlock(mtx);
  return why;
}

__declspec(noinline) void log_bad_free(uintptr_t, uintptr_t p, const char* why, const int64_t hdr[6]) {
  void* fr[24] = {};
  const USHORT n = RtlCaptureStackBackTrace(1, 24, fr, nullptr);
  char buf[512];
  int len = 0;
  for (USHORT i = 0; i < n && len < 460; ++i) {
    const uint32_t r = rva_or0(fr[i]);
    len += r ? sprintf_s(buf + len, sizeof(buf) - len, " +0x%x", r)
             : sprintf_s(buf + len, sizeof(buf) - len, " %llx", (unsigned long long)reinterpret_cast<uintptr_t>(fr[i]));
  }
  buf[len] = 0;
  RB_LOG("[alloc] BAD FREE in heap +0x%zx: %llx (%s), thread %lu, frame %llu (last load %llu) | header %llx %llx | next %llx %llx | prev %llx %llx |%s",
         kGuardSlot, (unsigned long long)p, why, GetCurrentThreadId(), (unsigned long long)ring::latest(),
         (unsigned long long)ring::loading(), (unsigned long long)hdr[0], (unsigned long long)hdr[1],
         (unsigned long long)hdr[2], (unsigned long long)hdr[3], (unsigned long long)hdr[4], (unsigned long long)hdr[5], buf);
  // Its history (newest first): events at this address, and events of blocks containing it.
  const uint64_t top = g_hist_n.load();
  const uint32_t now = GetTickCount();
  int shown = 0;
  for (uint64_t i = top; i-- > 0 && top - i <= kHist && shown < 12;) {
    const Hist& h = g_hist[i & (kHist - 1)];
    if (!h.ptr || !(p >= h.ptr && p < h.ptr + (h.size ? h.size : 1))) continue;
    ++shown;
    RB_LOG("[alloc]   %s %llx size 0x%zx, %u ms ago, thread %u, frame %llu (last load %llu) | +0x%x +0x%x +0x%x +0x%x +0x%x +0x%x",
           h.free ? "free " : "alloc", (unsigned long long)h.ptr, h.size, now - h.ms, h.tid, (unsigned long long)h.latest,
           (unsigned long long)h.loading, h.stack[0], h.stack[1], h.stack[2], h.stack[3], h.stack[4], h.stack[5]);
  }
  if (!shown) RB_LOG("[alloc]   no alloc/free of it in the last %zu events of the heap", kHist);
}

// True = let the free run.
bool guard_free(uintptr_t heap, uintptr_t p) {
  if (!p || !sync_test::active() || heap != guard_heap()) return true;
  ++g_guard_checked;
  int64_t hdr[6] = {};
  const char* why = check_free(heap, p, hdr);
  if (!why) {
    size_t size = 0;
    {
      std::lock_guard lock(g_mutex);
      auto it = g_blocks.find(p);
      if (it != g_blocks.end()) size = it->second.size;
    }
    hist_add(p, size, true);
    return true;
  }
  ++g_guard_bad;
  if (g_guard_logged.fetch_add(1) < 12) log_bad_free(heap, p, why, hdr);
  return false;
}

template <int F, int K>
uintptr_t __fastcall detour(void* self, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  ++g_calls[K];
  const Policy* pol = t_bypass ? nullptr : g_policy.load();
  const uintptr_t heap = reinterpret_cast<uintptr_t>(self);
  if constexpr (K == kFree) {
    if (pol && a2) {
      const auto act = pol->on_free(heap, a2, false);
      if (act == Policy::kForeign) {
        pol->foreign_free(a2);  // through the owning heap (its detour does the bookkeeping)
        return 0;
      }
      if (act == Policy::kKeep) {
        remove(a2, self, true);
        return 0;
      }
    }
    if (a2 && !guard_free(heap, a2)) {
      remove(a2, self);
      return 0;  // bad free in the guarded heap: skipped (logged)
    }
    if (a2) remove(a2, self);  // before the real free: afterwards another thread may get the same address
    return g_orig[F][K](self, a2, a3, a4, a5, a6);
  } else {
    // Arguments: alloc2(size, align), alloc3(size, align, tag*), realloc48(ptr, size, tag*),
    // realloc50(ptr, size, align, tag*).
    constexpr bool kIsRealloc = K == kAlloc48 || K == kRealloc50;
    const uintptr_t old = kIsRealloc ? a2 : 0;
    const size_t size = kIsRealloc ? a3 : a2;
    const size_t align = K == kAlloc48 ? 16 : K == kRealloc50 ? a4 : a3;
    const uintptr_t tag = K == kAlloc2 ? 0 : K == kAlloc3 ? a4 : K == kAlloc48 ? a4 : a5;
    if (pol) {
      const auto act = old ? pol->on_free(heap, old, true) : Policy::kNormal;
      if (!old || act != Policy::kNormal) {
        uintptr_t n = pol->redirect_alloc(heap, size, align, tag);
        if (!n && old) {  // old block can't be moved in place: new block in this heap
          n = g_orig[F][K](self, 0, a3, a4, a5, a6);
          if (n) add(n, size, self, read_tag(tag), _ReturnAddress());
        }
        if (old) {
          if (n) {
            size_t old_size = size;
            {
              std::lock_guard lock(g_mutex);
              auto it = g_blocks.find(old);
              if (it != g_blocks.end()) old_size = it->second.size;
            }
            std::memcpy(reinterpret_cast<void*>(n), reinterpret_cast<const void*>(old), old_size < size ? old_size : size);
          }
          if (act == Policy::kForeign) {
            pol->foreign_free(old);
          } else if (act == Policy::kMove) {
            remove(old, self);
            g_orig[F][kFree](self, old, 0, 0, 0, 0);
          } else {  // kKeep
            remove(old, self, true);
          }
          return n;
        }
        if (n) return n;
      }
    }
    const uintptr_t r = g_orig[F][K](self, a2, a3, a4, a5, a6);
    if (g_logged[K] < 2 && (K == kAlloc48 || K == kRealloc50)) {
      ++g_logged[K];
      RB_LOG("[alloc] %s family %d: args 0x%llx 0x%llx 0x%llx 0x%llx -> 0x%llx", kKindNames[K], F,
             static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
             static_cast<unsigned long long>(a4), static_cast<unsigned long long>(a5),
             static_cast<unsigned long long>(r));
    }
    if (!r) {
      // Out of memory in a fixed game heap (2026-12-16: heap +0x190, 32 MB, filled up by held frees
      // that were never done; the game then wrote through null at +0x2c0fa4f).
      static std::atomic<int> s_null_logged{0};
      if (size && s_null_logged.fetch_add(1) < 16) {
        RB_LOG("[alloc] heap +0x%x (%p) returned NULL for size 0x%zx (%s), thread %lu", heap_offset(heap),
               self, size, kKindNames[K], GetCurrentThreadId());
        static std::atomic<uintptr_t> s_dumped{0};  // once, for the first heap that runs out
        uintptr_t none = 0;
        if (s_dumped.compare_exchange_strong(none, heap)) log_heap_usage(heap, "first NULL");
      }
      return r;
    }
    if (heap == g_guard_heap.load(std::memory_order_relaxed) && sync_test::active()) {
      if (old && old != r) hist_add(old, 0, true);  // the game's realloc freed it
      hist_add(r, size, false);
    }
    if constexpr (K == kAlloc2) add(r, a2, self, 0, _ReturnAddress());
    if constexpr (K == kAlloc3) add(r, a2, self, read_tag(a4), _ReturnAddress());
    if constexpr (K == kAlloc48) {  // realloc(ptr, size, tag*) (runtime: ptr 0 -> new; 0x600 block grown to 0x800)
      if (a2 && a2 != r) remove(a2, self);
      add(r, a3, self, read_tag(a4), _ReturnAddress());
    }
    if constexpr (K == kRealloc50) {  // realloc(ptr, size, align, tag*) (runtime: 0x400 -> 0x600 -> 0x800)
      if (a2 && a2 != r) remove(a2, self);
      add(r, a3, self, read_tag(a5), _ReturnAddress());
    }
    return r;
  }
}

template <int F, int K>
bool hook_one() {
  void* target = reinterpret_cast<void*>(mem::rva(kSlots[F][K]));
  return MH_CreateHook(target, reinterpret_cast<void*>(&detour<F, K>), reinterpret_cast<void**>(&g_orig[F][K])) == MH_OK &&
         rb::hooking::enable(target) == MH_OK;
}

template <int F>
int hook_family() {
  return hook_one<F, kAlloc2>() + hook_one<F, kAlloc3>() + hook_one<F, kAlloc48>() + hook_one<F, kRealloc50>() +
         hook_one<F, kFree>();
}

uintptr_t read_ptr(uintptr_t a) { return a ? *reinterpret_cast<uintptr_t*>(a) : 0; }

bool in_exe(uintptr_t a) {
  const uintptr_t base = mem::image_base();
  return a >= base && a - base < 0x10000000;
}
// Core allocation of the boundary-tag heaps (FUN_140fa8c90(inner, size, tag*), called under the heap mutex by
// +0xe69440 for every wrapper entry, plain or calloc). Heap +0x1530 (200 MB) went from 2 MB used to full within
// 2 s of the depth-6 sync test with no tracked block: one ~198 MB block (2026-12-16 19:34). Requests over 16 MB
// are logged with their stack.
constexpr uintptr_t kRvaCoreAlloc = 0xfa8c90;
constexpr uint8_t kCoreAllocPro[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89,
                                     0x74, 0x24, 0x20, 0x57, 0x41, 0x54, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x20};
using CoreAlloc_t = uintptr_t(__fastcall*)(uintptr_t inner, uintptr_t size, uintptr_t tag);
CoreAlloc_t g_orig_core = nullptr;
std::atomic<int> g_big_logged{0};

uintptr_t __fastcall hook_core_alloc(uintptr_t inner, uintptr_t size, uintptr_t tag) {
  const uintptr_t r = g_orig_core(inner, size, tag);
  if (size > (16u << 20) && g_big_logged.fetch_add(1) < 24) {
    void* frames[20] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 20, frames, nullptr);
    char buf[400];
    int len = 0;
    const uintptr_t base = mem::image_base();
    for (USHORT i = 0; i < n && len < 360; ++i) {
      const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
      len += a - base < 0x9000000 ? sprintf_s(buf + len, sizeof(buf) - len, " +0x%llx", (unsigned long long)(a - base))
                                  : sprintf_s(buf + len, sizeof(buf) - len, " %llx", (unsigned long long)a);
    }
    buf[len] = 0;
    uint32_t tag0 = 0;
    if (tag) tag0 = *reinterpret_cast<const uint32_t*>(tag);
    RB_LOG("[alloc] BIG request in heap +0x%x: 0x%llx bytes (%.1f MB), tag 0x%x -> %llx, thread %lu |%s", heap_offset(inner - 8),
           (unsigned long long)size, size / 1048576.0, tag0, (unsigned long long)r, GetCurrentThreadId(), buf);
  }
  return r;
}

}  // namespace

bool install() {
  if (!build::supported()) return false;
  for (int i = 0; i < 600 && !g_manager; ++i) {
    g_manager = read_ptr(mem::rva(kRvaMemManager));
    if (!g_manager) Sleep(100);
  }
  if (!g_manager) {
    RB_LOG("[alloc] memory manager not found after 60 s; not tracking");
    return false;
  }
  // Sanity: every heap object's alloc slot must be one of the four families we hook.
  int heaps = 0, unknown = 0;
  for (size_t off = 0; off < kManagerScan; off += 8) {
    const uintptr_t obj = read_ptr(g_manager + off);
    if (obj < g_manager || obj >= g_manager + kManagerScan + 0x100) continue;  // heap objects are inline
    const uintptr_t v = read_ptr(obj);
    if (!in_exe(v)) continue;
    const uint32_t a = to_rva(reinterpret_cast<void*>(read_ptr(v + 0x38)));
    bool known = false;
    for (const auto& fam : kSlots) known |= fam[kAlloc3] == a;
    ++heaps;
    if (!known) {
      ++unknown;
      RB_LOG("[alloc]   manager+0x%zx: alloc +0x%x is not a hooked family", off, a);
    }
  }
  g_manager_for_guard = g_manager;
  const int hooked = hook_family<0>() + hook_family<1>() + hook_family<2>() + hook_family<3>();
  if (build::prologue_matches(kRvaCoreAlloc, kCoreAllocPro, sizeof(kCoreAllocPro), "core heap alloc")) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaCoreAlloc));
    const bool ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_core_alloc), reinterpret_cast<void**>(&g_orig_core)) == MH_OK &&
                    rb::hooking::enable(t) == MH_OK;
    RB_LOG("[alloc] core alloc hook %s (requests over 16 MB logged)", ok ? "ok" : "FAILED");
  }
  g_active = hooked == kFamilies * kKinds;
  RB_LOG("[alloc] manager 0x%llx: %d heap objects (%d of unknown class); %d/%d hooks %s",
         static_cast<unsigned long long>(g_manager), heaps, unknown, hooked, kFamilies * kKinds,
         g_active ? "ok, tracking on" : "FAILED");
  return g_active;
}

bool active() { return g_active; }

bool find(uintptr_t addr, Block& out) {
  if (!g_active) return false;
  std::lock_guard lock(g_mutex);
  auto it = g_blocks.upper_bound(addr);
  if (it == g_blocks.begin()) return false;
  --it;
  if (addr >= it->first + it->second.size) return false;
  out.base = it->first;
  out.size = it->second.size;
  out.heap = it->second.heap;
  out.tag = it->second.tag;
  for (int i = 0; i < 3; ++i) out.caller[i] = it->second.caller[i];
  return true;
}

bool try_find(uintptr_t addr, Block& out) {
  if (!g_active) return false;
  std::unique_lock lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock()) return false;
  auto it = g_blocks.upper_bound(addr);
  if (it == g_blocks.begin()) return false;
  --it;
  if (addr >= it->first + it->second.size) return false;
  out.base = it->first;
  out.size = it->second.size;
  out.heap = it->second.heap;
  out.tag = it->second.tag;
  for (int i = 0; i < 3; ++i) out.caller[i] = it->second.caller[i];
  return true;
}

bool last_free(uintptr_t addr, FreeRec& out, uint64_t& age) {
  const uint64_t n = g_free_n.load();
  const uint64_t span = n < kFreeHist ? n : kFreeHist;
  for (uint64_t i = 1; i <= span; ++i) {
    const FreeRec& r = g_frees[(n - i) & (kFreeHist - 1)];
    const uintptr_t p = r.ptr;
    if (!p || addr < p || addr >= p + (r.size ? r.size : 1)) continue;
    out = r;
    if (out.ptr != p) continue;  // overwritten while copying
    age = i - 1;
    return true;
  }
  return false;
}

void free_history_span(uint64_t& total, uint32_t& oldest_ms) {
  total = g_free_n.load();
  oldest_ms = total ? g_frees[(total < kFreeHist ? 0 : total) & (kFreeHist - 1)].ms : 0;
}

void set_listener(Listener fn) { g_listener = fn; }
void set_watcher(Listener fn) { g_listener2 = fn; }

void set_policy(const Policy* p) { g_policy = p; }

void real_free(uintptr_t heap, uintptr_t ptr) {
  if (!heap || !ptr) return;
  {
    std::lock_guard lock(g_mutex);
    g_kept.erase(ptr);
  }
  using Free = void(__fastcall*)(uintptr_t self, uintptr_t p);
  const Free fn = *reinterpret_cast<Free*>(*reinterpret_cast<uintptr_t*>(heap) + 0x58);
  t_bypass = true;
  fn(heap, ptr);  // goes through our detour (map bookkeeping), minus the policy
  t_bypass = false;
}

bool given_back(uintptr_t ptr) {
  std::lock_guard lock(g_mutex);
  auto it = g_kept.find(ptr);
  if (it == g_kept.end()) return false;
  const Entry e = it->second;
  g_kept.erase(it);
  if (!g_blocks.emplace(ptr, e).second) return false;
  g_bytes += e.size;
  return true;
}

size_t live_exact(const uintptr_t* addrs, size_t n, size_t size, bool* out) {
  size_t live = 0;
  if (!g_active) {
    for (size_t i = 0; i < n; ++i) out[i] = false;
    return 0;
  }
  std::lock_guard lock(g_mutex);
  for (size_t i = 0; i < n; ++i) {
    const auto it = g_blocks.find(addrs[i]);
    out[i] = it != g_blocks.end() && it->second.size == size;
    live += out[i];
  }
  return live;
}

void for_each_block(uintptr_t heap, BlockFn fn, void* ctx) {
  std::lock_guard lock(g_mutex);
  for (const auto& [addr, e] : g_blocks)
    if (e.heap == heap) fn(ctx, addr, e.size, e.caller[0], e.caller[1]);
}

void log_heap_usage(uintptr_t heap, const char* why) {
  if (!heap) return;
  struct Bucket {
    uint32_t caller0, caller1;
    size_t n, bytes;
  };
  constexpr size_t kMax = 48;
  Bucket b[kMax] = {};
  size_t nb = 0, blocks = 0, bytes = 0, other_n = 0, other_bytes = 0;
  {
    std::lock_guard lock(g_mutex);
    for (const auto& [addr, e] : g_blocks) {
      if (e.heap != heap) continue;
      ++blocks;
      bytes += e.size;
      size_t i = 0;
      while (i < nb && (b[i].caller0 != e.caller[0] || b[i].caller1 != e.caller[1])) ++i;
      if (i == nb) {
        if (nb == kMax) {
          ++other_n;
          other_bytes += e.size;
          continue;
        }
        b[nb++] = {e.caller[0], e.caller[1], 0, 0};
      }
      ++b[i].n;
      b[i].bytes += e.size;
    }
  }
  std::sort(b, b + nb, [](const Bucket& x, const Bucket& y) { return x.bytes > y.bytes; });
  const uintptr_t in = heap + 8;
  const auto f = [&](size_t off) { return *reinterpret_cast<const uint64_t*>(in + off); };
  const uint64_t first = f(0x28), end = f(0x30), peak = f(0x50), used = f(0x58);
  RB_LOG("[alloc] heap +0x%x (%s): %zu tracked blocks, %.1f KB; allocator used %.1f KB, peak %.1f KB, capacity %.1f KB",
         heap_offset(heap), why, blocks, bytes / 1024.0, used / 1024.0, peak / 1024.0,
         end > first ? (end - first) / 1024.0 : 0.0);
  for (size_t i = 0; i < nb && i < 12; ++i)
    RB_LOG("[alloc]   %zu blocks, %.1f KB from +0x%x < +0x%x", b[i].n, b[i].bytes / 1024.0, b[i].caller0, b[i].caller1);
  if (other_n) RB_LOG("[alloc]   %zu blocks, %.1f KB from other callers", other_n, other_bytes / 1024.0);
}

void log_slot_usage(size_t slot, const char* why) {
  if (!g_manager || slot >= kManagerScan) return;
  log_heap_usage(*reinterpret_cast<uintptr_t*>(g_manager + slot), why);
}

int heap_offset(uintptr_t heap) {
  if (!g_manager) return -1;
  for (size_t off = 0; off < kManagerScan; off += 8)
    if (read_ptr(g_manager + off) == heap) return static_cast<int>(off);
  return -1;
}

void heap_stats(HeapStat* out, size_t cap, size_t& n) {
  n = 0;
  std::lock_guard lock(g_mutex);
  for (const auto& [addr, e] : g_blocks) {
    size_t i = 0;
    while (i < n && out[i].heap != e.heap) ++i;
    if (i == n) {
      if (n == cap) continue;
      out[n++] = HeapStat{e.heap};
    }
    ++out[i].blocks;
    out[i].bytes += e.size;
    out[i].lo = std::min(out[i].lo, addr);
    out[i].hi = std::max(out[i].hi, addr + e.size);
  }
}

void stats(size_t& blocks, size_t& bytes) {
  std::lock_guard lock(g_mutex);
  blocks = g_blocks.size();
  bytes = g_bytes;
}
}  // namespace rb::alloc_track
