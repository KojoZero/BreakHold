#pragma once
#include <cstdint>

namespace rb::input_probe {
// Called once per frame update (from the frame_step hook). Logs whenever the 0x28-byte pad
// state of the devices mapped to battle players 1/2 changes. See docs/notes/04-input.md.
void sample();

// Address of P1's "held buttons" dword (pad + 0x6c + dev * 0x28), or 0 if no P1 device.
uintptr_t p1_press_addr();

// Address of the first raw input sample of P1's device in the input device system
// (*(*(sys + 8 + dev*0x10) + 8)), or 0 if P1 isn't a local device or has no samples.
uintptr_t p1_raw_sample_addr();
}  // namespace rb::input_probe
