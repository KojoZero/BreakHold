#pragma once

namespace rb::draw_guard {
// Crash at +0x323deb3 on the render thread (runs 26 and 28, docs/notes/09-netcode.md). FUN_14323dd00 (+0x323dd00)
// copies the previous frame's vertex positions of drawn objects into this frame's buffer. The history object it reads
// (+0x30 frame stamps, +0x10 / +0x18 positions) was gone: its stamp table null, its address in no live block. Who
// frees it isn't known yet. The copy only affects the picture, and the function takes no locks, so an access
// violation in it ends that one copy instead of the match. The crash report (core/diagnostics.cpp) is still logged
// first. ini [debug] draw_guard (default 1).
void install();
}  // namespace rb::draw_guard
