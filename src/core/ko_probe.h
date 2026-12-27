#pragma once

namespace rb::ko_probe {
// Diagnostic for the crash at the KO under the sync test (2026-12-15): hooks FUN_14288ad90
// (+0x288ad90), which replaces the battle-flow state held in a std::variant at holder+0x378
// (index at +0x380) with a new 0x30-byte object from heap +0x190 (FUN_1428860e0) and destroys the
// old one. Logs, per call: sync phase, the holder and the held object (heap block, caller, vtable),
// the global intrusive list heads the objects link into, and the result. ini [debug] ko_probe=1.
bool install();
}  // namespace rb::ko_probe
