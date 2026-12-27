#pragma once

namespace rb::jmc_off {
// The exe was built with /JMC: nearly every function starts with a call to __CheckForDebuggerJustMyCode
// (+0x3b15518), which only acts when a debugger is attached. It was ~5% of a re-run frame (2026-12-17
// profile). install() makes it return at once. ini [debug] jmc_off: 1 (default) = patched, 0 = left alone.
void install();
}  // namespace rb::jmc_off
