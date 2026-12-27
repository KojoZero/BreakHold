#pragma once

namespace rb::axis_map {
// Fighter axis tracking (fighter+0xa1: a dash re-aims at the opponent). Stage sequences turn it off
// with FUN_143a03ec0(mgr, player, ...), which keeps the old value in a std::map<uint8_t, uint8_t> at
// mgr+0xb0 (nodes in heap +0x630); the sequence end FUN_143a03fb0(mgr) writes the saved values back
// and clears the map. The map lives outside the battle heap: pass A's end emptied it, the load
// rolled +0xa1 back to 0, and pass B's end found nothing to restore, so tracking stayed off
// (Unforgettable sandbag/tank/railings). We copy the map (head node, tree nodes, size) at each save
// and write it back at the load. Call save()/load() with the other sync-test save/load hooks.
bool install();
void save();
void load();
void close();
}  // namespace rb::axis_map
