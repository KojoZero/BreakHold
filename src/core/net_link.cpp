#include "core/net_link.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/diagnostics.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/net_online.h"
#include "core/perf.h"
#include "core/stage_info.h"
#include "core/steam_probe.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace rb::net_link {
namespace {
constexpr int kChannel = 7;                    // the game reads channels 0 and 1 (docs/notes/09-netcode.md, run 7)
constexpr uint32_t kMagic = 0x4C4E4252;        // "RBNL"
constexpr uint8_t kProto = 9;  // 2: lagged inputs in scenes (net_online's kSceneLag); 4: one input delay for both PCs;
                               // 5: missing inputs asked for (WANT, INPUT); 6: the link is the match opponent's;
                               // 7: the delay can be 0 (protocol 6 refused a DELAY of 0); 8: rollback_mode (0-2) in
                               // PING / PONG, where 7 had one bit for prioritize_fluidity; 9: a delay above 6 is
                               // chosen again for a later round (REDELAY, REDELAY_ANSWER)
// HELLO every 250 ms for the first 5 s of a peer, then every second: about 30 s in all. The ranked match screen says
// "(Checking...)" until the answer (2026-12-25).
constexpr int kMaxHellos = 45;
constexpr double kHelloFastMs = 5000;
constexpr int kSendUnreliable = 0, kSendReliable = 2;  // EP2PSend
enum : uint8_t { kHello = 1, kAck = 2, kPing = 3, kPong = 4, kCheck = 5, kParts = 6, kAhead = 7, kTrip = 8, kDelay = 9, kUsed = 10, kWant = 11, kInput = 12, kRedelay = 13, kRedelayAnswer = 14 };
// REDELAY: seq = frames | (the session start it applies at & 0xff) << 8 | match << 16, extra = the round trip it comes
// from, t_ms = the receiver's stay. REDELAY_ANSWER: seq the same, extra = 1 taken, 0 not.
// CHECK, PARTS: seq = session frame, extra = session counter, t_ms = hash bits / one byte per part (net_online's
// Parts). AHEAD: seq = session frame, extra = session counter, t_ms = frames ahead of the receiver's inputs.
// WANT: seq = the first session frame missing, extra = session counter; the answer, one INPUT per frame the sender has (up
// to 8): seq = session frame, extra = session counter, t_ms = its own input of that frame.
// The input delay, the same on both PCs: one of them leads (the lower Peer::stay, both know both). The other sends its
// typical round trip (TRIP: seq = how many it comes from, t_ms), the leader chooses once from both (DELAY: seq = frames,
// extra = the round trip used, t_ms = the receiver's stay), and both tell the other what their game got (USED: seq).
// Measured from when the room matches the two players, anew for every match. These messages carry the match's number
// since the link in seq's upper half, so one of the match before is never taken for this one's.
constexpr int kTrips = 32;         // round trips kept, the newest
constexpr int kTripsWanted = 48;   // before the choice: ~7 s. The game asks >= ~12 s after the match is made (run 30)
// The typical round trip is the median of the newest kTripsTypical. The leader chooses only once they have settled:
// the 16 before give the same delay, and so does the peer's. Right after a ranked match is made the side channel's
// round trips read ~600 ms for several seconds (probably Steam still setting up the connection) and then ~10 ms: run 37
// chose 16 frames from them. When a game asks first, the choice is made with what there is.
constexpr int kTripsTypical = 16;
constexpr int kTripsAtLeast = 4;   // when a game already asks for its delay
// A delay above this was chosen during a lasting spike (user, 2026-12-25): chosen again for a later round.
constexpr int kRechooseAbove = 6;
constexpr ULONGLONG kRedelayWaitMs = 3000;  // the leader's wait at the round's start for the answer
constexpr ULONGLONG kPingMs = 1000, kPingFastMs = 150;  // fast from the match being made until the choice
// How often arrived messages are read. An answer lies there until then, on both PCs, so this is in every round trip:
// up to twice, on average once (20 ms until 2026-12-20: run 30's PCs measured 147 and 164 for ~105-125).
constexpr DWORD kReadMs = 5, kTickMs = 20;
constexpr uint8_t kStatusWanted = 0x10;  // PING, PONG status: the sender's game is waiting for the delay
constexpr int kStatusModeShift = 5;      // PING, PONG status bits 5-6: the sender's [general] rollback_mode (0-2)

// [general] rollback_mode: 0 = responsiveness first, 1 = standard (default, user 2026-12-23), 2 = fluidity first
// (net_online::delay_for). A match uses the higher of the two PCs' modes. An ini from before it with
// prioritize_fluidity counts as 2 if that is 1, else as the default.
int own_mode() {
  static const int mode = [] {
    const int m = config::get_int(L"general", L"rollback_mode", -1);
    if (m < 0) return config::get_int(L"general", L"prioritize_fluidity", 0) != 0 ? 2 : 1;
    return m > 2 ? 2 : m;
  }();
  return mode;
}

// The mod build: this DLL's link time (logged only; the protocol number decides compatibility). Until 2026-12-19 a
// hash of this file's compile time, which stayed the same when only other files changed.
uint32_t mod_build() {
  const auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
  return reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew)
      ->FileHeader.TimeDateStamp;
}

#pragma pack(push, 1)
struct Msg {
  uint32_t magic;
  uint8_t type;
  uint8_t proto;
  uint16_t extra;  // PING, PONG: net_online::status() | desync checks sent << 8. CHECK: session counter
  uint32_t game_build;
  uint32_t mod_build;
  uint32_t seq;
  double t_ms;  // sender's clock (PING), echoed in PONG. HELLO: the sender's Peer::stay
};
#pragma pack(pop)
static_assert(sizeof(Msg) == 28);

struct Peer {
  int hellos = 0;
  ULONGLONG last_hello = 0;
  bool got_hello = false;  // its HELLO arrived and is compatible
  bool acked = false;      // it acknowledged our HELLO
  bool incompatible = false;
  bool linked = false;
  // One value per stay in the room (sent in our HELLOs): a HELLO with another one means the peer left or restarted and
  // came back while we stayed, so it doesn't know us any more and needs our HELLO again.
  double stay = perf::now_ms(), peer_stay = 0;
  uint32_t seq = 0;
  ULONGLONG last_ping = 0;
  double rtt_sum = 0, rtt_max = 0, rtt_last = -1;
  int rtt_n = 0;
  double trips[kTrips] = {};
  int trips_n = 0;
  double peer_trip = 0;  // its TRIP
  uint32_t peer_trips_n = 0;
  bool unsettled_logged = false;
  bool high_logged = false;  // "settled above kRechooseAbove" logged for this match
  bool wants_delay = false;
  int peer_mode = 0;  // its PING / PONG status's rollback_mode
  bool queued = false;
  uint32_t matches_seen = 0, match = 0;  // counted here; the one the fields above and below are for
  int delay = -1, used = -1;  // chosen; what the peer's game got
  double delay_trip = 0;
};
std::map<uint64_t, Peer> g_peers;  // for the current room
std::map<uint64_t, ULONGLONG> g_not_member;  // last membership check that said no (checked once a second)
uint64_t g_room = 0;
bool g_ranked = false;  // g_room is a ranked lobby
// The match opponent, if linked, else 0. Other linked players in the room (waiting, watching, at another table) only get
// pings: the delay, the checks and the inputs are between the two who fight, and rollback needs this one.
std::atomic<uint64_t> g_linked{0};
uint64_t g_opponent = 0;  // as last logged, linked or not
std::atomic<int> g_netcode{0};  // ranked_netcode()
// A modded opponent answered 0, 1.0, 1.0 and 3.7 s after it was first seen in ranked runs (2026-12-25, HELLO once a
// second then); the match screen's countdown starts at 9 about 1 s after it is seen. A later answer still turns the label
// to rollback.
constexpr double kNetcodeWaitMs = 4000;
std::atomic<double> g_rtt{-1};
std::atomic<uint32_t> g_checks_sent{0}, g_checks_failed{0};
uint32_t g_checks_got = 0;
uint16_t g_peer_extra = 0;  // the linked peer's last PING / PONG
// The linked peer's delay for the game thread (published by the worker), and what our game got.
std::atomic<int> g_delay{-1}, g_used{-1};
std::atomic<double> g_delay_trip{0};
std::atomic<bool> g_wanted{false};
std::atomic<uint32_t> g_choices{0}, g_match{0};
bool g_used_logged = false;
// Time spent reading messages (worker), for the 10 s report.
double g_read_sum = 0, g_read_max = 0;
uint32_t g_reads = 0;
// The delay chosen again within a match (round_start). starts: session starts counted on the game thread this match.
// state: 0 none, 1 proposed by us (waiting for the answer), 2 agreed for the start `at`. A lower delay can replace an
// agreed one until that start (the spike can end after the first proposal, 2026-12-25: 12 -> 11 agreed, then the round
// trip fell to 11 ms); prev_*: the agreed one a pending replacement would replace, kept if the peer refuses it.
std::mutex g_re_m;
struct Re {
  uint32_t choices = 0;  // g_choices it is for
  uint32_t starts = 0;
  int state = 0, delay = -1;
  double trip = 0;
  uint32_t at = 0, asked_at = 0;
  int prev_delay = -1;
  double prev_trip = 0;
} g_re;
// The leader's pending proposal is refused or unanswered: back to the agreed one it was to replace, if any.
void re_fall_back() {
  if (g_re.prev_delay >= 0) {
    g_re.state = 2;
    g_re.delay = g_re.prev_delay;
    g_re.trip = g_re.prev_trip;
  } else {
    g_re.state = 0;
  }
  g_re.prev_delay = -1;
}
bool re_current() { return g_re.choices == g_choices.load(); }  // under g_re_m
uint32_t re_seq(int delay, uint32_t at, uint32_t match) { return static_cast<uint32_t>(delay) | (at & 0xff) << 8 | match << 16; }

void forget_delay() {
  g_delay = -1;
  g_used = -1;
  g_wanted = false;
  g_used_logged = false;
}

using Send_t = bool(__fastcall*)(void*, uint64_t, const void*, uint32_t, int, int);
using Avail_t = bool(__fastcall*)(void*, uint32_t*, int);
using Read_t = bool(__fastcall*)(void*, void*, uint32_t, uint32_t*, uint64_t*, int);

void** vt(void* net) { return *reinterpret_cast<void***>(net); }

// Steam goes away while the process still runs (exit): no calls into it from then on.
std::atomic<bool> g_stop{false};
std::timed_mutex g_tick_m;  // held by the worker while it may be inside Steam
using Shutdown_t = void(__fastcall*)();
Shutdown_t g_orig_shutdown = nullptr;
void __fastcall hook_shutdown() {
  g_stop = true;
  // A worker killed inside a tick would never give it back: don't wait for long.
  const bool got = g_tick_m.try_lock_for(std::chrono::milliseconds(200));
  RB_LOG("[side] the game shuts Steam down: side channel stopped");
  g_orig_shutdown();
  if (got) g_tick_m.unlock();
}

bool send(void* net, uint64_t to, uint8_t type, uint32_t seq, double t, int how, uint16_t extra = 0) {
  if (type == kPing || type == kPong)
    extra = static_cast<uint16_t>(net_online::status() | (g_wanted.load() && to == g_linked.load() ? kStatusWanted : 0) |
                                  (own_mode() << kStatusModeShift) | ((g_checks_sent.load() & 0xff) << 8));
  Msg m{kMagic, type, kProto, extra, build::kSupportedTimestamp, mod_build(), seq, t};
  return reinterpret_cast<Send_t>(vt(net)[0])(net, to, &m, sizeof m, how, kChannel);
}

// A new match with this peer: measure and choose again. The peer's messages can tell us before the room's list does.
void start_match(uint64_t id, Peer& p, uint32_t number) {
  p.match = number;
  p.trips_n = 0;
  p.peer_trips_n = 0;
  p.unsettled_logged = false;
  p.high_logged = false;
  p.peer_trip = 0;
  p.delay = p.used = -1;
  if (g_linked.load() == id) {
    g_match = number;
    g_delay = -1;
    g_used = -1;
    g_used_logged = false;
    ++g_choices;
  }
  RB_LOG("[side] peer %06x: match %u made in the lobby: measuring the round trip for the input delay", steam_probe::hash(id),
         number);
  diag::log_memory("match made");  // growth from match to match (09-netcode.md, fatal error)
  stage_info::log_now("match made");  // the previous match's stage is usually still loaded here
}
bool for_this_match(uint64_t id, Peer& p, uint32_t seq) {
  const uint32_t number = seq >> 16;
  if (number == p.match + 1) start_match(id, p, number);
  return number == p.match;
}

void on_msg(void* net, uint64_t from, const Msg& m) {
  auto it = g_peers.find(from);
  if (it == g_peers.end()) return;  // not a current peer
  Peer& p = it->second;
  const uint32_t h = steam_probe::hash(from);
  const bool opponent = p.linked && g_linked.load() == from;
  if (p.linked && (m.type == kPing || m.type == kPong)) {
    p.wants_delay = (m.extra & kStatusWanted) != 0;
    const int mode = (m.extra >> kStatusModeShift) & 3;
    if (mode != p.peer_mode) RB_LOG("[side] peer %06x: rollback_mode %d", h, mode);
    p.peer_mode = mode;
    if (opponent && ((m.extra ^ g_peer_extra) & 0xf))
      RB_LOG("[side] peer %06x: hooks %s, online match %s, rollback mode %s, predicting %s", h,
             m.extra & 1 ? "ok" : "NOT OK", m.extra & 2 ? "seen" : "not seen", m.extra & 4 ? "ON" : "off",
             m.extra & 8 ? "allowed" : "off");
    if (opponent) g_peer_extra = m.extra;
  }
  switch (m.type) {
    case kHello: {
      const bool ok = m.proto == kProto && m.game_build == build::kSupportedTimestamp;
      if (ok && p.got_hello && m.t_ms != p.peer_stay) {
        RB_LOG("[side] peer %06x: came back to the room: linking again", h);
        Peer fresh;
        fresh.stay = p.stay;  // ours didn't change, so the peer doesn't start over in turn
        fresh.seq = p.seq;
        p = fresh;
        if (opponent) {
          g_linked = 0;
          g_rtt = -1;
          forget_delay();
        }
      }
      if (!p.got_hello && !p.incompatible)
        RB_LOG("[side] peer %06x: HELLO, protocol %u, game build %08x, mod build %08x (ours %08x)%s", h, m.proto,
               m.game_build, m.mod_build, mod_build(), ok ? "" : " -- INCOMPATIBLE, staying stock");
      if (ok) {
        p.got_hello = true;
        p.peer_stay = m.t_ms;
      } else
        p.incompatible = true;
      if (ok) send(net, from, kAck, m.seq, 0, kSendReliable);
      break;
    }
    case kAck:
      p.acked = true;
      break;
    case kPing:
      send(net, from, kPong, m.seq, m.t_ms, kSendUnreliable);
      break;
    case kPong:
      if (p.linked && m.t_ms > 0) {
        const double rtt = perf::now_ms() - m.t_ms;
        if (rtt >= 0 && rtt < 10000) {
          p.rtt_last = rtt;
          p.rtt_sum += rtt;
          ++p.rtt_n;
          if (rtt > p.rtt_max) p.rtt_max = rtt;
          if (opponent) g_rtt = rtt;
          p.trips[p.trips_n++ % kTrips] = rtt;
        }
      }
      break;
    case kCheck:
      if (opponent) {
        uint64_t hash;
        memcpy(&hash, &m.t_ms, sizeof hash);
        ++g_checks_got;
        net_online::on_peer_check(m.seq, hash, static_cast<uint8_t>(m.extra));
      }
      break;
    case kParts:
      if (opponent) {
        uint64_t tags;
        memcpy(&tags, &m.t_ms, sizeof tags);
        net_online::on_peer_parts(m.seq, tags, static_cast<uint8_t>(m.extra));
      }
      break;
    case kAhead:
      if (opponent) net_online::on_peer_ahead(m.seq, m.t_ms, static_cast<uint8_t>(m.extra));
      break;
    case kWant:
      if (opponent) net_online::on_peer_want(m.seq, static_cast<uint8_t>(m.extra));
      break;
    case kInput:
      if (opponent && m.t_ms >= 0 && m.t_ms <= 4294967295.0)
        net_online::on_peer_input(m.seq, static_cast<uint32_t>(m.t_ms), static_cast<uint8_t>(m.extra));
      break;
    case kTrip:
      if (p.got_hello && m.t_ms > 0 && m.t_ms < 10000 && for_this_match(from, p, m.seq)) {
        p.peer_trip = m.t_ms;
        p.peer_trips_n = m.seq & 0xffff;
      }
      break;
    case kDelay:
      // Not one meant for an earlier stay of ours. It can come before we count as linked.
      if (p.got_hello && m.t_ms == p.stay && for_this_match(from, p, m.seq) && p.delay < 0 && (m.seq & 0xffff) <= 24) {
        p.delay = static_cast<int>(m.seq & 0xffff);
        p.delay_trip = m.extra;
        RB_LOG("[side] peer %06x: input delay %d frames for both PCs, chosen by the peer (round trip %u ms)", h, p.delay,
               m.extra);
      }
      break;
    case kUsed:
      if (p.got_hello && for_this_match(from, p, m.seq)) p.used = static_cast<int>(m.seq & 0xffff);
      break;
    case kRedelay:
      if (opponent && m.t_ms == p.stay && for_this_match(from, p, m.seq)) {
        const int d = static_cast<int>(m.seq & 0xff);
        const uint32_t at = (m.seq >> 8) & 0xff;
        bool ok;
        uint32_t ours;
        int replaced;
        {
          std::lock_guard lock(g_re_m);
          // A proposal can come before our first session start of this match (the leader's game got there first,
          // 2026-12-25): the record is then still the last match's, as round_start would find it.
          if (!re_current()) {
            g_re = Re{};
            g_re.choices = g_choices.load();
          }
          const uint32_t starts = ours = g_re.starts;
          // Only for a round we haven't started yet: the leader's next start is our next one, or the one after when
          // its game started this round before ours.
          const uint32_t ahead = (at - starts) & 0xff;
          replaced = g_re.state == 2 && g_re.at == starts + ahead ? g_re.delay : -1;
          ok = (g_re.state == 0 || replaced >= 0) && (ahead == 1 || ahead == 2) && d <= 24;
          if (ok) {
            g_re.state = 2;
            g_re.delay = d;
            g_re.trip = m.extra;
            g_re.at = starts + ahead;
          }
        }
        send(net, from, kRedelayAnswer, m.seq, 0, kSendReliable, ok ? 1 : 0);
        char how[48] = "taken";
        if (ok && replaced >= 0) sprintf_s(how, "taken (instead of %d)", replaced);
        RB_LOG("[side] peer %06x: input delay %d frames proposed from session start %u (round trip %u ms; we had %u): %s", h,
               d, at, m.extra, ours, ok ? how : "REFUSED (not for a session start still to come)");
      }
      break;
    case kRedelayAnswer:
      if (opponent && for_this_match(from, p, m.seq)) {
        std::lock_guard lock(g_re_m);
        if (g_re.state == 1 && re_seq(g_re.delay, g_re.at, p.match) == m.seq) {
          RB_LOG("[side] peer %06x: the peer %s input delay %d from session start %u", h,
                 m.extra == 1 ? "took" : "REFUSED", g_re.delay, g_re.at);
          if (m.extra == 1) {
            g_re.state = 2;
            g_re.prev_delay = -1;
          } else {
            if (g_re.prev_delay >= 0) RB_LOG("[side] peer %06x: input delay %d kept for session start %u", h, g_re.prev_delay, g_re.at);
            re_fall_back();
          }
        }
      }
      break;
    default:
      break;
  }
  if (!p.linked && p.got_hello && p.acked) {
    p.linked = true;  // set_opponent() makes it the match's link if it is the one we fight
    RB_LOG("[side] peer %06x: LINKED (both modded, protocol %u)", h, kProto);
  }
}

void receive(void* net) {
  uint32_t size = 0;
  for (int i = 0; i < 64 && reinterpret_cast<Avail_t>(vt(net)[1])(net, &size, kChannel); ++i) {
    uint8_t buf[256];
    uint32_t got = 0;
    uint64_t from = 0;
    if (!reinterpret_cast<Read_t>(vt(net)[2])(net, buf, sizeof buf, &got, &from, kChannel)) break;
    Msg m;
    if (got != sizeof m) continue;
    memcpy(&m, buf, sizeof m);
    if (m.magic != kMagic) continue;
    on_msg(net, from, m);
  }
}

// The median of `count` round trips, skipping the newest `skip`: single spikes don't count. 0 if there are none.
double median(const Peer& p, int skip, int count) {
  double v[kTrips];
  const int have = std::min(p.trips_n, kTrips);
  const int n = std::min(count, have - skip);
  if (n <= 0) return 0;
  for (int k = 0; k < n; ++k) v[k] = p.trips[(p.trips_n - 1 - skip - k) % kTrips];
  std::sort(v, v + n);
  return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}
double typical(const Peer& p) { return median(p, 0, kTripsTypical); }
// The higher of the two PCs' rollback modes (more delay, shorter rollbacks).
int mode(const Peer& p) { return own_mode() > p.peer_mode ? own_mode() : p.peer_mode; }
// The newest round trips give the same delay as the ones before them, and as the peer's.
bool settled(const Peer& p) {
  if (p.trips_n < 2 * kTripsTypical) return false;
  const int f = mode(p);
  const int now = net_online::delay_for(typical(p), f);
  return now == net_online::delay_for(median(p, kTripsTypical, kTripsTypical), f) &&
         (p.peer_trips_n == 0 || now == net_online::delay_for(p.peer_trip, f));
}

// One choice per match, by the leader. Never changed afterwards: the two games ask at different times, so a change in
// between would give them different delays.
void agree_delay(void* net, uint64_t id, Peer& p) {
  const bool leads = p.stay < p.peer_stay;
  // A game that gave up waiting runs with the fallback: then that is the delay for both.
  if (p.delay < 0) {
    const int own = g_linked.load() == id ? g_used.load() : -1;
    if (p.used >= 0 || own >= 0) {
      p.delay = p.used >= 0 ? p.used : own;
      send(net, id, kDelay, static_cast<uint32_t>(p.delay) | p.match << 16, p.peer_stay, kSendReliable);
      RB_LOG("[side] peer %06x: input delay %d frames for both PCs (one game didn't wait for the choice)",
             steam_probe::hash(id), p.delay);
    }
  }
  if (leads && p.delay < 0 && p.trips_n >= kTripsAtLeast) {
    const bool hurry = (g_wanted.load() && g_linked.load() == id) || p.wants_delay;
    const bool both = p.peer_trips_n > 0;
    // Not matched yet: no choice, unless a game asks (then the room's list wasn't understood).
    const bool enough = p.match && p.trips_n >= kTripsWanted && p.peer_trips_n >= kTripsWanted;
    bool steady = enough && settled(p);
    if (enough && !steady && !p.unsettled_logged) {
      p.unsettled_logged = true;
      RB_LOG("[side] peer %06x: round trips not settled yet (newest %.1f ms, before %.1f, the peer's %.1f): waiting",
             steam_probe::hash(id), typical(p), median(p, kTripsTypical, kTripsTypical), p.peer_trip);
    }
    // Settled above kRechooseAbove while no game asks yet: a spike can last longer than the 32 round trips compared
    // (~5 s at the fast pings; run 2026-12-25 03:00: 1-3 s round trips for ~8 s right after the match was made gave 24
    // frames, 18 s before the games asked, at ~130 ms again by then). Keep measuring; when a game asks, it's chosen.
    if (steady && !hurry) {
      const double t = both ? (typical(p) + p.peer_trip) / 2 : typical(p);
      if (net_online::delay_for(t, mode(p)) > kRechooseAbove) {
        steady = false;
        if (!p.high_logged) {
          p.high_logged = true;
          RB_LOG("[side] peer %06x: round trips settled at %.1f ms (%d frames, above %d): measuring on until a game asks",
                 steam_probe::hash(id), t, net_online::delay_for(t, mode(p)), kRechooseAbove);
        }
      }
    }
    if (hurry || steady) {
      const double own = typical(p);
      p.delay_trip = both ? (own + p.peer_trip) / 2 : own;
      p.delay = net_online::delay_for(p.delay_trip, mode(p));
      // [debug] net_test_delay=N: the match starts with N frames whatever the round trip (to test the choice again).
      static const int test = config::get_int(L"debug", L"net_test_delay", -1);
      if (test >= 0 && test <= 24) {
        RB_LOG("[side] [debug] net_test_delay: %d frames instead of %d", test, p.delay);
        p.delay = test;
      }
      send(net, id, kDelay, static_cast<uint32_t>(p.delay) | p.match << 16, p.peer_stay, kSendReliable,
           static_cast<uint16_t>(std::lround(p.delay_trip)));
      RB_LOG("[side] peer %06x: input delay %d frames for both PCs, chosen here (round trip ours %.1f ms from %d, the "
             "peer's %.1f from %u%s%s %d)",
             steam_probe::hash(id), p.delay, own, p.trips_n, p.peer_trip, p.peer_trips_n,
             steady ? "" : "; the game asked before they settled",
             own_mode() == p.peer_mode ? "; rollback_mode: both" : own_mode() > p.peer_mode ? "; rollback_mode: ours" : "; rollback_mode: the peer's",
             mode(p));
    }
  }
  if (g_linked.load() != id) return;
  if (p.delay >= 0 && g_delay.load() < 0) {
    g_delay_trip = p.delay_trip;
    g_delay = p.delay;
  }
  if (!g_used_logged && g_used.load() >= 0 && p.used >= 0) {
    g_used_logged = true;
    if (g_used.load() == p.used)
      RB_LOG("[side] peer %06x: both games use input delay %d", steam_probe::hash(id), p.used);
    else
      RB_LOG("[side] peer %06x: INPUT DELAYS DIFFER: ours %d, the peer's %d", steam_probe::hash(id), g_used.load(), p.used);
  }
}

// The leader, while the delay both use is above kRechooseAbove and a match runs with rollback: once the newest round
// trips have settled on a lower delay, it is proposed for the next session start; until that start an even lower one
// replaces it.
void rechoose(void* net, uint64_t id, Peer& p) {
  const int used = g_used.load();
  if (p.stay >= p.peer_stay || used <= kRechooseAbove || !net_online::active()) return;
  if (p.trips_n < 2 * kTripsTypical) return;
  const int f = mode(p);
  const double trip = typical(p);
  const int now = net_online::delay_for(trip, f);
  // Only lower: a higher one is chosen inside the spike that made the delay high (9 over 8 at a match start,
  // 2026-12-25), and a round started with it gains nothing.
  if (now >= used || now != net_online::delay_for(median(p, kTripsTypical, kTripsTypical), f)) return;
  std::lock_guard lock(g_re_m);
  if (!re_current() || g_re.starts == 0 || g_re.state == 1) return;
  const bool replace = g_re.state == 2 && g_re.at == g_re.starts + 1;
  if (replace) {
    if (now >= g_re.delay) return;
    g_re.prev_delay = g_re.delay;
    g_re.prev_trip = g_re.trip;
  } else if (g_re.state != 0 || g_re.asked_at == g_re.starts + 1) {
    return;
  }
  g_re.state = 1;
  g_re.delay = now;
  g_re.trip = trip;
  g_re.at = g_re.asked_at = g_re.starts + 1;
  send(net, id, kRedelay, re_seq(now, g_re.at, p.match), p.peer_stay, kSendReliable,
       static_cast<uint16_t>(std::lround(trip)));
  RB_LOG("[side] peer %06x: input delay %d is above %d: proposing %d frames from session start %u (round trip %.1f ms, "
         "settled over the newest %d)%s", steam_probe::hash(id), used, kRechooseAbove, now, g_re.at, trip, 2 * kTripsTypical,
         replace ? ", instead of the one agreed" : "");
}

// Whom we fight, by the room's seats. When they can't tell (nobody seated yet, a list we can't read, a ranked lobby, which
// has none): the other one if we are two; nobody if we are more. `matched`: the two are matched for a match.
uint64_t find_opponent(uint64_t room, bool ranked, bool& matched) {
  matched = false;
  if (!ranked) {
    const room_list::Opponent o = steam_probe::room_opponent(room);
    matched = o.matched;
    if (o.known) return o.id;
  }
  const int n = steam_probe::lobby_members(room);
  if (n > 2) return 0;
  if (n == 2)
    for (const auto& [id, p] : g_peers)
      if (steam_probe::lobby_member(room, id)) {
        matched = ranked;  // a ranked lobby leads to one match: it counts from the link
        return id;
      }
  matched = ranked && g_linked.load();
  return g_linked.load();  // alone, or no answer from Steam: as it was
}

// Makes the opponent's link the match's (none if they have no compatible mod). Not while a match runs with rollback: both
// PCs must stay in the same mode until its end.
void set_opponent(uint64_t id) {
  if (g_linked.load() && net_online::active()) return;
  const auto it = g_peers.find(id);
  const uint64_t link = id && it != g_peers.end() && it->second.linked ? id : 0;
  if (id != g_opponent || link != g_linked.load()) {
    g_opponent = id;
    if (id)
      RB_LOG("[side] opponent: %06x, %s", steam_probe::hash(id), link ? "linked" : "not linked (stock match)");
    else
      RB_LOG("[side] opponent: none");
  }
  if (link == g_linked.load()) return;
  g_linked = 0;
  forget_delay();
  g_rtt = -1;
  g_peer_extra = 0;
  if (!link) return;
  g_match = it->second.match;
  ++g_choices;
  g_linked = link;
}

void tick(void* net) {
  bool ranked = false;
  const uint64_t room = steam_probe::match_lobby(&ranked);
  if (room != g_room) {
    if (g_room) RB_LOG("[side] left %s %06x", g_ranked ? "ranked lobby" : "room", steam_probe::hash(g_room));
    if (room) RB_LOG("[side] in %s %06x", ranked ? "ranked lobby" : "room", steam_probe::hash(room));
    g_ranked = ranked;
    g_room = room;
    g_peers.clear();
    g_not_member.clear();
    g_linked = 0;
    g_opponent = 0;
    g_rtt = -1;
    forget_delay();
  }
  if (!room) {
    g_netcode = 0;
    // Drain our channel anyway (nothing is answered outside a room).
    uint32_t size = 0;
    uint8_t buf[256];
    uint32_t got = 0;
    uint64_t from = 0;
    for (int i = 0; i < 64 && reinterpret_cast<Avail_t>(vt(net)[1])(net, &size, kChannel); ++i)
      if (!reinterpret_cast<Read_t>(vt(net)[2])(net, buf, sizeof buf, &got, &from, kChannel)) break;
    return;
  }
  // Peers: whom the game talks to on channel 0 (last 5 s) and who is in the room.
  const ULONGLONG t_now = GetTickCount64();
  for (uint64_t id : steam_probe::recent_peers(5000)) {
    if (g_peers.count(id)) continue;
    auto nm = g_not_member.find(id);
    if (nm != g_not_member.end() && t_now - nm->second < 1000) continue;
    if (!steam_probe::lobby_member(room, id)) {
      g_not_member[id] = t_now;
      continue;
    }
    g_not_member.erase(id);
    g_peers[id] = Peer{};
    RB_LOG("[side] peer %06x (lobby member the game talks to): sending HELLO", steam_probe::hash(id));
  }
  receive(net);
  bool matched = false;
  const uint64_t opponent = find_opponent(room, ranked, matched);
  set_opponent(opponent);
  {
    int nc = 0;
    const auto it = ranked && opponent ? g_peers.find(opponent) : g_peers.end();
    if (it != g_peers.end()) {
      const Peer& p = it->second;
      nc = p.linked ? 2 : p.incompatible || perf::now_ms() - p.stay >= kNetcodeWaitMs ? 3 : 1;
    }
    if (nc != g_netcode.exchange(nc) && nc)
      RB_LOG("[side] ranked opponent %06x: netcode %s", steam_probe::hash(opponent),
             nc == 1 ? "being checked" : nc == 2 ? "rollback (modded)" : "delay (no answer from a mod we can link with)");
  }
  const ULONGLONG now = GetTickCount64();
  for (auto& [id, p] : g_peers) {
    if (p.incompatible) continue;
    const ULONGLONG every = perf::now_ms() - p.stay < kHelloFastMs ? 250 : 1000;
    if (!p.acked && p.hellos < kMaxHellos && now - p.last_hello >= every) {
      p.last_hello = now;
      ++p.hellos;
      send(net, id, kHello, ++p.seq, p.stay, kSendReliable);
      if (p.hellos == kMaxHellos && !p.got_hello)
        RB_LOG("[side] peer %06x: no answer to %d HELLOs: stock client (or no mod), staying stock",
               steam_probe::hash(id), kMaxHellos);
    }
    if (p.linked) {
      const bool queued = matched && id == opponent;
      if (queued && !p.queued && ++p.matches_seen > p.match) start_match(id, p, p.matches_seen);
      p.queued = queued;
    }
    // Fast pings also while a delay above kRechooseAbove holds: the newest round trips decide a new one.
    const bool remeasure = g_linked.load() == id && g_used.load() > kRechooseAbove;
    if (p.linked && now - p.last_ping >= ((p.match && p.delay < 0) || remeasure ? kPingFastMs : kPingMs)) {
      p.last_ping = now;
      send(net, id, kPing, ++p.seq, perf::now_ms(), kSendUnreliable);
      if (p.delay < 0 && p.trips_n) 
        send(net, id, kTrip, static_cast<uint32_t>(std::min(p.trips_n, 0xffff)) | p.match << 16, typical(p), kSendUnreliable);
    }
    if (p.linked) agree_delay(net, id, p);
    if (p.linked && g_linked.load() == id) rechoose(net, id, p);
  }
}

void read_only(void* net) {
  const double t = perf::now_ms();
  receive(net);
  const double d = perf::now_ms() - t;
  g_read_sum += d;
  g_read_max = std::max(g_read_max, d);
  ++g_reads;
}

bool guarded_tick(void* net, bool full) {
  __try {
    if (full)
      tick(net);
    else
      read_only(net);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

DWORD WINAPI worker(void*) {
  void* net = nullptr;
  while (!(net = steam_probe::networking())) Sleep(500);
  if (void* f = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"steam_api64.dll"), "SteamAPI_Shutdown"))) {
    if (MH_CreateHook(f, reinterpret_cast<void*>(&hook_shutdown), reinterpret_cast<void**>(&g_orig_shutdown)) != MH_OK ||
        hooking::enable(f) != MH_OK)
      RB_LOG("[side] hook on SteamAPI_Shutdown FAILED");
  }
  RB_LOG("[side] side channel ready (Steam P2P channel %d, protocol %u, mod build %08x; rollback_mode %d)", kChannel,
         kProto, mod_build(), own_mode());
  ULONGLONG report = GetTickCount64(), last_full = 0;
  for (;;) {
    const ULONGLONG t0 = GetTickCount64();
    const bool full = t0 - last_full >= kTickMs || !g_room;
    if (full) last_full = t0;
    {
      std::lock_guard lock(g_tick_m);
      if (g_stop.load()) return 0;
      if (!guarded_tick(net, full)) {
        g_stop = true;
        g_linked = 0;
        RB_LOG("[side] a Steam call faulted: side channel stopped");
        return 0;
      }
    }
    const ULONGLONG now = GetTickCount64();
    if (now - report >= 10000) {
      report = now;
      for (auto& [id, p] : g_peers)
        if (p.linked && p.rtt_n) {
          RB_LOG("[side] peer %06x: round trip avg %.1f ms, max %.1f, last %.1f (%d pings)", steam_probe::hash(id),
                 p.rtt_sum / p.rtt_n, p.rtt_max, p.rtt_last, p.rtt_n);
          if (g_linked.load() == id) RB_LOG("[side] desync checks: we sent %u (%u refused by Steam), the peer sent %u (mod 256), %u arrived",
                 g_checks_sent.load(), g_checks_failed.load(), g_peer_extra >> 8, g_checks_got);
          if (g_reads)
            RB_LOG("[side] reading messages: %u times in 10 s, avg %.3f ms, max %.3f", g_reads, g_read_sum / g_reads, g_read_max);
          g_read_sum = g_read_max = 0;
          g_reads = 0;
          p.rtt_sum = 0;
          p.rtt_max = 0;
          p.rtt_n = 0;
        }
    }
    Sleep(g_room ? kReadMs : kTickMs);
  }
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"net_link", 1) || !config::get_int(L"debug", L"steam_probe", 1)) {
    RB_LOG("[side] off (ini net_link=0 or steam_probe=0)");
    return;
  }
  if (HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr)) {
    SetThreadDescription(t, L"rb net_link");
    CloseHandle(t);
  }
}

uint64_t linked_peer() { return g_linked.load(); }
int ranked_netcode() { return g_netcode.load(); }

void send_check(uint32_t frame, uint64_t hash, uint8_t counter) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  if (!to || !net || g_stop.load()) return;
  double t;
  memcpy(&t, &hash, sizeof t);
  if (!send(net, to, kCheck, frame, t, kSendReliable, counter)) ++g_checks_failed;
  ++g_checks_sent;
}
void send_parts(uint32_t frame, uint64_t tags, uint8_t counter) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  if (!to || !net || g_stop.load()) return;
  double t;
  memcpy(&t, &tags, sizeof t);
  send(net, to, kParts, frame, t, kSendReliable, counter);
}
void send_ahead(uint32_t frame, double ahead, uint8_t counter) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  if (!to || !net || g_stop.load()) return;
  send(net, to, kAhead, frame, ahead, kSendUnreliable, counter);
}
void send_want(uint32_t frame, uint8_t counter) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  if (!to || !net || g_stop.load()) return;
  send(net, to, kWant, frame, 0, kSendUnreliable, counter);
}
void send_input(uint32_t frame, uint32_t input, uint8_t counter) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  if (!to || !net || g_stop.load()) return;
  send(net, to, kInput, frame, static_cast<double>(input), kSendUnreliable, counter);
}
uint32_t choice_number() { return g_choices.load(); }
int round_start(double& trip_ms) {
  std::unique_lock lock(g_re_m);
  if (!re_current()) {
    g_re = Re{};
    g_re.choices = g_choices.load();
  }
  const uint32_t n = ++g_re.starts;
  if (g_re.state == 1 && g_re.at == n) {  // our proposal for this start: the answer decides
    const ULONGLONG t0 = GetTickCount64();
    while (g_re.state == 1 && GetTickCount64() - t0 < kRedelayWaitMs && g_linked.load() && !g_stop.load()) {
      lock.unlock();
      Sleep(2);
      lock.lock();
    }
    if (g_re.state == 1) {
      RB_LOG("[side] no answer to the input delay %d proposed for session start %u in %llu ms: %s", g_re.delay, n,
             kRedelayWaitMs, g_re.prev_delay >= 0 ? "the one agreed before kept" : "kept");
      re_fall_back();
    }
  }
  int r = -1;
  if (g_re.state == 2 && g_re.at == n) {
    r = g_re.delay;
    trip_ms = g_re.trip;
  }
  if (g_re.state != 0 && g_re.at <= n) g_re.state = 0;
  return r;
}
double rtt_ms() { return g_rtt.load(); }

int agreed_delay(double& trip_ms, unsigned wait_ms) {
  g_wanted = true;
  const ULONGLONG start = GetTickCount64();
  while (g_linked.load() && !g_stop.load() && g_delay.load() < 0 && GetTickCount64() - start < wait_ms) Sleep(2);
  g_wanted = false;
  trip_ms = g_delay_trip.load();
  return g_delay.load();
}
void send_used(int delay) {
  const uint64_t to = g_linked.load();
  void* net = steam_probe::networking();
  g_used = delay;
  if (!to || !net || g_stop.load()) return;
  send(net, to, kUsed, static_cast<uint32_t>(delay) | g_match.load() << 16, 0, kSendReliable);
}
}  // namespace rb::net_link
