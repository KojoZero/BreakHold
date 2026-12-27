#pragma once
#include <cstdint>
#include <string_view>

namespace rb::mem {
// Base address of the main game module.
uintptr_t image_base();

// RVA -> absolute address.
inline uintptr_t rva(uintptr_t offset) { return image_base() + offset; }

// IDA-style pattern scan over the main module's executable sections,
// e.g. "48 8B 05 ?? ?? ?? ?? 48 85 C0". Returns 0 when nothing is found.
uintptr_t find_pattern(std::string_view pattern);

// Resolve a RIP-relative operand: `addr` points at the instruction,
// `disp_offset` is the offset of the 32-bit displacement, `insn_len` the instruction length.
uintptr_t resolve_rip(uintptr_t addr, int disp_offset, int insn_len);
}  // namespace rb::mem
