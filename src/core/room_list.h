#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// The room's player list (docs/notes/09-netcode.md): lobby data "__online_si_binary_21", base64 of a count, then 15
// bytes per player. No Steam or game calls here.
namespace rb::room_list {
struct Player {
  uint64_t id;    // SteamID (+0, big-endian)
  uint8_t table;  // +8: 0..7, 8 = at none
  uint8_t seat;   // +9: 0 and 1 are the two fighters, 2..15 wait or watch, 0xff = none
  uint8_t flags;  // +14: 0x40 = matched, from both being ready until the match is over
};
constexpr uint8_t kTables = 8, kFighters = 2, kSeats = 16, kMatched = 0x40;

inline std::vector<Player> parse(const std::string& list) {
  std::vector<uint8_t> d;
  uint32_t bits = 0;
  int n = 0;
  for (const char c : list) {
    const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                  : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (v < 0) break;
    bits = bits << 6 | static_cast<uint32_t>(v);
    if ((n += 6) >= 8) d.push_back(static_cast<uint8_t>(bits >> (n -= 8)));
  }
  constexpr size_t kEntry = 15;
  std::vector<Player> out;
  for (size_t i = 0; !d.empty() && i < d[0] && 1 + (i + 1) * kEntry <= d.size(); ++i) {
    const uint8_t* e = &d[1 + i * kEntry];
    uint64_t id = 0;
    for (int b = 0; b < 8; ++b) id = id << 8 | e[b];
    out.push_back({id, e[8], e[9], e[14]});
  }
  return out;
}

struct Opponent {
  bool known = false;    // the list says where we are: at a table, fighting or not. False: it can't tell (yet)
  uint64_t id = 0;       // who sits in the other fighter's seat at our table; 0 = nobody, or we don't fight
  bool matched = false;  // the two of us are matched for a match now
};
// Our opponent according to the list. Never a player who waits, watches or sits at another table.
inline Opponent opponent(const std::vector<Player>& players, uint64_t me) {
  Opponent o;
  const Player* own = nullptr;
  for (const Player& p : players)
    if (me && p.id == me) own = &p;
  if (!own || own->table >= kTables || own->seat >= kSeats) return o;
  o.known = true;
  if (own->seat >= kFighters) return o;
  const Player* other = nullptr;
  for (const Player& p : players) {
    if (&p == own || p.table != own->table || p.seat != 1 - own->seat) continue;
    if (other) return o;  // two players in one seat: no sure opponent
    other = &p;
  }
  if (!other) return o;
  o.id = other->id;
  o.matched = (own->flags & kMatched) && (other->flags & kMatched);
  return o;
}
}  // namespace rb::room_list
