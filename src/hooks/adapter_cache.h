#pragma once

namespace rb::adapter_cache {
// Frame rate fix for online rooms (docs/notes/09-netcode.md, "The network adapter query"): while a session exists the
// game asks Windows for all network adapters twice per frame (+0x37126d0, GetAdaptersAddresses), only to tell a wired
// from a Wi-Fi connection. With many adapters (VPNs, virtual machines) that takes more than a whole frame. The answer
// is kept here and refreshed on a pool thread at most every 5 s.
//   ini [debug] adapter_cache=0: off (the game's own query).
void install();
}  // namespace rb::adapter_cache
