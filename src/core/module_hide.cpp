#include "core/module_hide.h"

#include <windows.h>
#include <psapi.h>

#include <MinHook.h>

#include <algorithm>
#include <cstring>

#include "core/hooking.h"
#include "core/log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace rb::module_hide {
namespace {
using EnumModulesEx_t = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD, DWORD);
EnumModulesEx_t g_orig = nullptr;
HMODULE g_self = nullptr;

bool is_self(HANDLE process) {
  return process == nullptr || process == GetCurrentProcess() ||
         GetProcessId(process) == GetCurrentProcessId();
}

// Faithful to REDELBE main.cpp K32EnumProcessModulesExPatched: run the real call, then remove our own
// module from the returned array and shrink the reported byte count by one HMODULE.
//
// psapi!EnumProcessModulesEx forwards here (to kernel32!K32EnumProcessModulesEx), so hooking this one
// catches both entry points. The non-Ex K32EnumProcessModules is left alone, as in REDELBE; our own
// diagnostics (refresh_modules) uses that one and so still sees every module.
BOOL WINAPI hook_enum_modules_ex(HANDLE process, HMODULE* out, DWORD cb, LPDWORD needed, DWORD filter) {
  const BOOL ret = g_orig(process, out, cb, needed, filter);
  if (ret && out && needed && is_self(process)) {
    // Only the entries that fit in the caller's buffer were written (min of needed and the buffer size);
    // REDELBE read up to *needed, which can run past a buffer smaller than the module count.
    const DWORD have = std::min(*needed, cb) / static_cast<DWORD>(sizeof(HMODULE));
    for (DWORD i = 0; i < have; ++i) {
      if (out[i] == g_self) {
        if (i != have - 1) memmove(&out[i], &out[i + 1], (have - i - 1) * sizeof(HMODULE));
        *needed -= static_cast<DWORD>(sizeof(HMODULE));
        break;
      }
    }
  }
  return ret;
}
}  // namespace

void install() {
  g_self = reinterpret_cast<HMODULE>(&__ImageBase);
  const MH_STATUS init = MH_Initialize();
  if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
    RB_LOG("[module_hide] MH_Initialize failed: %s", MH_StatusToString(init));
    return;
  }
  auto* target =
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EnumProcessModulesEx"));
  if (!target) {
    RB_LOG("[module_hide] Module hide hook FAILED (target not found)");
    return;
  }
  const bool ok = MH_CreateHook(target, reinterpret_cast<void*>(hook_enum_modules_ex),
                                reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  rb::hooking::enable(target) == MH_OK;
  RB_LOG("[module_hide] Module hide hook %s", ok ? "ok" : "FAILED");
}
}  // namespace rb::module_hide
