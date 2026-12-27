#include "core/build.h"

#include <windows.h>

#include <cstring>
#include <cwchar>

#include "core/log.h"
#include "core/memory.h"

namespace rb::build {
bool supported() {
  const auto base = mem::image_base();
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  static const bool ok = [nt] {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* name = slash ? slash + 1 : path;
    const bool match = _wcsicmp(name, L"DOA6LR.exe") == 0;
    if (match)
      RB_LOG("[build] exe build 0x%08lx: assumed to have the code of 0x%08x%s", nt->FileHeader.TimeDateStamp,
             kSupportedTimestamp, nt->FileHeader.TimeDateStamp == kSupportedTimestamp ? "" : " (not checked)");
    else
      RB_LOG("[build] exe is %ls, not DOA6LR.exe: game hooks disabled", name);
    return match;
  }();
  return ok;
}

bool prologue_matches(uintptr_t rva, const uint8_t* expected, size_t n, const char* what) {
  if (std::memcmp(reinterpret_cast<const void*>(mem::rva(rva)), expected, n) == 0) return true;
  RB_LOG("[build] %s: bytes at +0x%llx don't match, not hooking", what, static_cast<unsigned long long>(rva));
  return false;
}
}  // namespace rb::build
