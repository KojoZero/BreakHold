#pragma once

namespace rb::module_hide {
// Hides our own module (dxgi.dll) from a walk of the process's loaded-module list, so the game or an
// anti-cheat that enumerates modules doesn't see it. Ported from REDELBE's main.cpp
// K32EnumProcessModulesExPatched: an inline hook on kernel32!K32EnumProcessModulesEx that runs the real
// call and drops our own entry from the result. Install from init_thread (needs MinHook).
//
// This is the in-process equivalent of the external module_hide.asi (Ultimate ASI Loader plugin): it hides
// only our own module, not winmm.dll.
void install();
}  // namespace rb::module_hide
