#pragma once
#include <cstddef>
#include <cstdint>

namespace rb::build {
// The game exe's build our hardcoded RVAs were found in (PE TimeDateStamp). Sent to the peer as the code layout.
// See docs/notes/00-game-build.md.
constexpr uint32_t kSupportedTimestamp = 0x6b064024;

// True if the running exe is DOA6LR.exe (any build: each is assumed to have the code of kSupportedTimestamp, as game
// updates so far kept it). Logged once. Hooks with a prologue_matches() check still stand down if their bytes changed.
bool supported();

// True if `n` bytes at RVA `rva` equal `expected`. Logs a mismatch with `what`.
bool prologue_matches(uintptr_t rva, const uint8_t* expected, size_t n, const char* what);
}  // namespace rb::build
