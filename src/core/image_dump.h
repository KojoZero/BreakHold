#pragma once
#include <filesystem>

namespace rb::dump {
// Entropy of sampled chunks of the main module's .text. On disk it's ~8.0 (SteamStub-encrypted);
// real x64 code sits around 6.
double text_entropy_max();

// True once every sampled chunk of .text looks like code, i.e. the stub has decrypted it.
bool text_looks_decrypted();

// Write the main module's in-memory image as a PE that Ghidra/IDA can load:
// raw offsets = RVAs, ImageBase = the runtime base (pointers in .data stay consistent).
// Unreadable pages are zero-filled. For analysis only: the result is not runnable.
bool write_image(const std::filesystem::path& out);
}  // namespace rb::dump
