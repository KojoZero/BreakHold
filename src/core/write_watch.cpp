#include "core/write_watch.h"

#include <windows.h>

#include <cstring>

#include "core/log.h"

namespace rb::write_watch {
namespace {
constexpr SIZE_T kArenaSize = 0x1075e0000;  // FUN_143706850's VirtualAlloc size (build 0x6b064024)

using VirtualAlloc_t = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
VirtualAlloc_t g_real = nullptr;
// Written in DllMain / the game's startup thread, read later: plain values are enough.
void** g_iat_slot = nullptr;
int g_patch_state = 0;  // 0 not tried, 1 patched, -1 import not found, -2 protect failed
uintptr_t g_arena = 0;
DWORD g_watch_error = 0;  // GetLastError of a failed MEM_WRITE_WATCH request (0 = ok / not seen)
uint64_t g_calls = 0;

LPVOID WINAPI hook_virtual_alloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
  ++g_calls;
  if (!addr && size == kArenaSize && (type & MEM_COMMIT) && !g_arena) {
    if (LPVOID p = g_real(nullptr, size, type | MEM_RESERVE | MEM_WRITE_WATCH, protect)) {
      g_arena = reinterpret_cast<uintptr_t>(p);
      return p;
    }
    g_watch_error = GetLastError();
    if (!g_watch_error) g_watch_error = ~DWORD{0};
  }
  return g_real(addr, size, type, protect);
}

// The exe's IAT slot for KERNEL32!VirtualAlloc, found by name in its import directory.
void** find_iat_slot() {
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
      if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), "VirtualAlloc") == 0)
        return reinterpret_cast<void**>(&slots[i].u1.Function);
    }
  }
  return nullptr;
}
}  // namespace

void patch_iat_early() {
  if (g_patch_state) return;
  void** slot = find_iat_slot();
  if (!slot) {
    g_patch_state = -1;
    return;
  }
  DWORD old = 0;
  if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
    g_patch_state = -2;
    return;
  }
  g_real = reinterpret_cast<VirtualAlloc_t>(*slot);
  *slot = reinterpret_cast<void*>(&hook_virtual_alloc);
  VirtualProtect(slot, sizeof(void*), old, &old);
  g_iat_slot = slot;
  g_patch_state = 1;
}

void log_status() {
  const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  if (g_patch_state != 1) {
    RB_LOG("[wwatch] import-table redirect %s; no write tracking",
           g_patch_state == -1 ? "FAILED (VirtualAlloc import not found)"
           : g_patch_state == -2 ? "FAILED (protect)" : "not tried");
    return;
  }
  if (g_arena)
    RB_LOG("[wwatch] VirtualAlloc import at +0x%llx redirected (%llu calls so far); heap arena write-watched at 0x%llx",
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_iat_slot) - base),
           static_cast<unsigned long long>(g_calls), static_cast<unsigned long long>(g_arena));
  else
    RB_LOG("[wwatch] VirtualAlloc import at +0x%llx redirected (%llu calls so far); heap arena %s",
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_iat_slot) - base),
           static_cast<unsigned long long>(g_calls),
           g_watch_error ? "NOT write-watched (MEM_WRITE_WATCH request failed; plain allocation used)" : "not allocated yet");
  if (g_watch_error) RB_LOG("[wwatch] MEM_WRITE_WATCH error %lu", g_watch_error);
}

bool covers(uintptr_t p, size_t len) { return g_arena && p >= g_arena && p + len <= g_arena + kArenaSize; }

long long dirty_pages(uintptr_t base, size_t len, uintptr_t* out, size_t cap, bool reset) {
  if (!covers(base, len)) return -1;
  ULONG_PTR n = cap;
  DWORD gran = 0;
  if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, reinterpret_cast<void*>(base), len, reinterpret_cast<PVOID*>(out),
                    &n, &gran) != 0)
    return -1;
  return static_cast<long long>(n);
}

void reset(uintptr_t base, size_t len) {
  if (covers(base, len)) ResetWriteWatch(reinterpret_cast<void*>(base), len);
}
}  // namespace rb::write_watch
