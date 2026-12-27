#include "core/crt_hold.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "core/log.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/frame_step.h"

namespace rb::crt_hold {
namespace {
using HeapAlloc_t = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
using HeapFree_t = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
using HeapReAlloc_t = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
HeapAlloc_t g_alloc = nullptr;
HeapFree_t g_free = nullptr;
HeapReAlloc_t g_realloc = nullptr;

struct Held {
  HANDLE heap;
  void* ptr;
  uint64_t frame;
};
std::mutex g_m;
bool g_window = false;                 // a save exists
std::vector<Held> g_held;              // blocks the sim freed in test steps since the save
std::unordered_set<void*> g_held_set;  // same, for repeat frees
std::unordered_set<void*> g_new;       // blocks the sim allocated in test steps since the save / load
std::atomic<bool> g_armed{false};      // g_window, readable without the lock
std::atomic<uint64_t> g_total{0}, g_dupes{0}, g_given{0}, g_done{0}, g_new_freed{0}, g_reallocs{0};
std::atomic<int> g_logged{0};

bool sim_step() { return g_armed.load(std::memory_order_relaxed) && sync_test::in_step() && frame_step::on_sim_thread(); }

void note_new(void* p) {
  if (!p) return;
  std::lock_guard lock(g_m);
  if (g_window) g_new.insert(p);
}

// True: the free is held (caller must not free).
bool hold(HANDLE heap, void* p) {
  std::lock_guard lock(g_m);
  if (!g_window) return false;
  if (g_new.erase(p)) {
    ++g_new_freed;
    return false;
  }
  if (!g_held_set.insert(p).second) {
    ++g_dupes;  // freed twice in the window: already held
    return true;
  }
  g_held.push_back({heap, p, ring::latest()});
  if (g_total++ < 8)
    RB_LOG("[crt] holding sim free of CRT heap block %p (heap %p, thread %lu)", p, heap, GetCurrentThreadId());
  return true;
}

LPVOID WINAPI hook_alloc(HANDLE heap, DWORD flags, SIZE_T size) {
  LPVOID p = g_alloc(heap, flags, size);
  if (p && sim_step()) note_new(p);
  return p;
}

BOOL WINAPI hook_free(HANDLE heap, DWORD flags, LPVOID p) {
  if (p && sim_step() && hold(heap, p)) return TRUE;
  return g_free(heap, flags, p);
}

LPVOID WINAPI hook_realloc(HANDLE heap, DWORD flags, LPVOID p, SIZE_T size) {
  if (!p || (flags & HEAP_REALLOC_IN_PLACE_ONLY) || !sim_step()) {
    LPVOID r = g_realloc(heap, flags, p, size);
    if (r && r != p && sim_step()) note_new(r);
    return r;
  }
  {
    std::lock_guard lock(g_m);
    if (!g_window || g_new.count(p)) {  // a block of this window: normal
      LPVOID r = g_realloc(heap, flags, p, size);
      if (r && r != p) {
        g_new.erase(p);
        g_new.insert(r);
      }
      return r;
    }
  }
  // An older block: the old one may be restored by a load, so it must stay. New block, copy, hold the old.
  ++g_reallocs;
  const SIZE_T old = HeapSize(heap, 0, p);
  LPVOID r = g_alloc(heap, flags & ~HEAP_REALLOC_IN_PLACE_ONLY, size);
  if (!r) return nullptr;
  std::memcpy(r, p, old != static_cast<SIZE_T>(-1) && old < size ? old : size);
  note_new(r);
  if (!hold(heap, p)) g_free(heap, 0, p);
  return r;
}

// The exe's KERNEL32 import slot for `name`.
void** iat_slot(const char* name) {
  const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return nullptr;
  for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
    if (_stricmp(reinterpret_cast<const char*>(base + d->Name), "KERNEL32.dll") != 0) continue;
    if (!d->OriginalFirstThunk || !d->FirstThunk) continue;
    const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
    auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
    for (size_t i = 0; names[i].u1.AddressOfData; ++i) {
      if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) continue;
      const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), name) == 0)
        return reinterpret_cast<void**>(&slots[i].u1.Function);
    }
  }
  return nullptr;
}

template <class T>
bool patch(const char* name, void* detour, T& orig) {
  void** slot = iat_slot(name);
  if (!slot) return false;
  DWORD old = 0;
  if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
  orig = reinterpret_cast<T>(*slot);
  InterlockedExchangePointer(slot, detour);
  VirtualProtect(slot, sizeof(void*), old, &old);
  return true;
}

// Frees held in frames older than `before` are the live timeline's for good: do them.
size_t release(uint64_t before) {
  size_t n = 0;
  auto keep = g_held.begin();
  for (auto it = g_held.begin(); it != g_held.end(); ++it) {
    if (it->frame < before) {
      g_held_set.erase(it->ptr);
      g_free(it->heap, 0, it->ptr);
      ++n;
    } else {
      *keep++ = *it;
    }
  }
  g_held.erase(keep, g_held.end());
  return n;
}
}  // namespace

bool install() {
  // Resolve the real functions first, so a hook never runs without them.
  const bool a = patch("HeapAlloc", reinterpret_cast<void*>(&hook_alloc), g_alloc);
  const bool r = a && patch("HeapReAlloc", reinterpret_cast<void*>(&hook_realloc), g_realloc);
  const bool f = r && patch("HeapFree", reinterpret_cast<void*>(&hook_free), g_free);
  RB_LOG("[crt] CRT heap import hooks %s (sim frees in test steps held)", a && r && f ? "ok" : "FAILED");
  return a && r && f;
}

void save() {
  if (!g_free) return;
  std::lock_guard lock(g_m);
  g_done += release(ring::oldest());
  g_new.clear();
  g_window = true;
  g_armed = true;
}

void load() {
  if (!g_free) return;
  std::lock_guard lock(g_m);
  const uint64_t from = ring::loading();
  auto keep = g_held.begin();
  for (auto it = g_held.begin(); it != g_held.end(); ++it) {
    if (it->frame >= from) {  // the restored state owns it again
      g_held_set.erase(it->ptr);
      ++g_given;
    } else {
      *keep++ = *it;
    }
  }
  g_held.erase(keep, g_held.end());
  g_new.clear();  // pass A's blocks still allocated: nothing restored points at them (they stay)
}

void close() {
  if (!g_free) return;
  size_t n;
  {
    std::lock_guard lock(g_m);
    n = release(UINT64_MAX);
    g_done += n;
    g_new.clear();
    g_window = false;
    g_armed = false;
  }
  RB_LOG("[crt] closed: %zu held frees done", n);
}

void log_stats() {
  size_t held;
  {
    std::lock_guard lock(g_m);
    held = g_held.size();
  }
  RB_LOG("[crt] CRT heap: %llu sim frees held (%zu now), %llu given back by loads, %llu done later, %llu repeat frees, "
         "%llu frees of new blocks done at once, %llu reallocs of older blocks moved",
         (unsigned long long)g_total.load(), held, (unsigned long long)g_given.load(), (unsigned long long)g_done.load(),
         (unsigned long long)g_dupes.load(), (unsigned long long)g_new_freed.load(), (unsigned long long)g_reallocs.load());
}
}  // namespace rb::crt_hold
