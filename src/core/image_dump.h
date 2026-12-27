#pragma once

namespace rb::dump {
// Entropy of sampled chunks of the main module's .text. On disk it's ~8.0 (SteamStub-encrypted);
// real x64 code sits around 6.
double text_entropy_max();

// True once every sampled chunk of .text looks like code, i.e. the stub has decrypted it.
bool text_looks_decrypted();
}  // namespace rb::dump
