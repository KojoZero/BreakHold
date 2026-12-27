#include "core/memory.h"

#include <windows.h>

#include <optional>
#include <string>
#include <vector>

namespace rb::mem {

uintptr_t image_base() {
  static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  return base;
}

namespace {
std::vector<std::optional<uint8_t>> parse(std::string_view pat) {
  std::vector<std::optional<uint8_t>> out;
  for (size_t i = 0; i < pat.size();) {
    if (pat[i] == ' ') { ++i; continue; }
    if (pat[i] == '?') {
      out.emplace_back(std::nullopt);
      i += (i + 1 < pat.size() && pat[i + 1] == '?') ? 2 : 1;
      continue;
    }
    out.emplace_back(static_cast<uint8_t>(std::stoul(std::string(pat.substr(i, 2)), nullptr, 16)));
    i += 2;
  }
  return out;
}
}  // namespace

uintptr_t find_pattern(std::string_view pattern) {
  const auto bytes = parse(pattern);
  if (bytes.empty()) return 0;

  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image_base());
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(image_base() + dos->e_lfanew);
  auto* sec = IMAGE_FIRST_SECTION(nt);

  for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
    if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
    auto* start = reinterpret_cast<const uint8_t*>(image_base() + sec->VirtualAddress);
    const size_t size = sec->Misc.VirtualSize;
    if (size < bytes.size()) continue;

    for (size_t i = 0; i <= size - bytes.size(); ++i) {
      size_t j = 0;
      for (; j < bytes.size(); ++j)
        if (bytes[j] && start[i + j] != *bytes[j]) break;
      if (j == bytes.size()) return reinterpret_cast<uintptr_t>(start + i);
    }
  }
  return 0;
}

uintptr_t resolve_rip(uintptr_t addr, int disp_offset, int insn_len) {
  const auto disp = *reinterpret_cast<const int32_t*>(addr + disp_offset);
  return addr + insn_len + disp;
}

}  // namespace rb::mem
