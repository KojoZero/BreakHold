#include "core/steam_probe.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <tuple>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::steam_probe {
namespace {
std::mutex g_mu;
void* g_real_net = nullptr;  // the interfaces behind our proxies
void* g_real_mm = nullptr;
int g_lines = 0;  // lobby data / filter lines logged (capped)
constexpr int kMaxLines = 600;

// SteamIDs as a short hash: enough to tell peers apart and match the two PCs' logs.
uint32_t id_hash(uint64_t id) {
  uint64_t h = 1469598103934665603ull;
  for (int i = 0; i < 8; ++i) {
    h ^= (id >> (i * 8)) & 0xff;
    h *= 1099511628211ull;
  }
  return static_cast<uint32_t>(h & 0xffffff);
}
// Account type nibble and universe of a SteamID (bits 52-55, 56-63): individual = 1, lobby (chat) = 8.
unsigned id_type(uint64_t id) { return static_cast<unsigned>((id >> 52) & 0xf); }

// Copies up to max chars (non-printables as '.'); false if the string can't be read.
bool copy_text(const char* s, char* out, size_t max) {
  size_t i = 0;
  __try {
    for (; s[i] && i < max; ++i) out[i] = s[i] >= 0x20 && s[i] < 0x7f ? s[i] : '.';
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    out[i] = 0;
    return false;
  }
  out[i] = 0;
  return true;
}
std::string text(const char* s, size_t max = 160) {
  if (!s) return "(null)";
  char buf[256];
  if (max > 255) max = 255;
  const bool ok = copy_text(s, buf, max);
  return ok ? std::string(buf) : std::string(buf) + "<bad>";
}

bool line_ok() { return g_lines++ < kMaxLines; }

// ---- Room tracking (docs/notes/09-netcode.md, run 7) ----
// A room lobby: one whose "__online_si_binary_20" (room settings) holds a room name at +2. A ranked lobby (09-netcode.md,
// run 35, 2026-12-20): the same key with no name (note_room). "In" a lobby: we set its
// data (only the owner can: the host) or joined it; left on LeaveLobby.
std::set<uint64_t> g_rooms, g_ranked, g_in;
std::map<uint64_t, ULONGLONG> g_peers;  // channel-0 destinations of the game's P2P sends -> last send (tick)

int b64(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
// The room settings value: base64; byte 0 the kind (0 in a room), byte 2 on the room name (UTF-8, zero padded).
// Returns the bytes decoded (at most 40).
size_t settings(const char* value, uint8_t (&out)[40]) {
  char buf[256];
  if (!value || !copy_text(value, buf, 64)) return 0;
  size_t n = 0;
  uint32_t acc = 0;
  int bits = 0;
  for (const char* c = buf; *c && n < sizeof out; ++c) {
    const int v = b64(*c);
    if (v < 0) break;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[n++] = static_cast<uint8_t>(acc >> bits);
    }
  }
  return n;
}
void note_room(uint64_t lobby, const char* key, const char* value) {
  char k[40];
  if (!key || !copy_text(key, k, 39) || strcmp(k, "__online_si_binary_20") != 0) return;
  uint8_t b[40];
  const size_t n = settings(value, b);
  // Ranked lobbies also come as kind, ?, then 01 10 00 01 and 4 more bytes (11 lobbies in the logs), and with kind 0
  // (00 01 00 ..): every lobby without a room name is ranked (2026-12-25: two ranked lobbies we joined were taken for a
  // room by byte 2, or for neither by byte 0). match_lobby() puts rooms first, should one be both.
  const bool ranked_form = n >= 6 && b[2] == 0x01 && b[3] == 0x10 && b[4] == 0x00 && b[5] == 0x01;
  if (n > 3 && b[2] != 0 && !ranked_form)
    g_rooms.insert(lobby);
  else if (n >= 2 && !g_ranked.count(lobby)) {
    g_ranked.insert(lobby);
    RB_LOG("[steam] lobby %06x: ranked (kind %u)", id_hash(lobby), b[0]);
  }
}

// ---- ISteamNetworking::SendP2PPacket (vtable +0x0) ----
using Send_t = bool(__fastcall*)(void*, uint64_t, const void*, uint32_t, int, int);
Send_t g_send = nullptr;
struct SendKey {
  uint64_t id;
  int type, ch;
  bool operator<(const SendKey& o) const { return std::tie(id, type, ch) < std::tie(o.id, o.type, o.ch); }
};
struct SendStat {
  uint64_t n = 0, bytes = 0, total = 0;
  uint32_t min = UINT32_MAX, max = 0;
};
std::map<SendKey, SendStat> g_sends;
ULONGLONG g_send_report = 0;

bool __fastcall hook_send(void*, uint64_t id, const void* data, uint32_t n, int type, int ch) {
  {
    std::lock_guard lock(g_mu);
    auto [it, fresh] = g_sends.try_emplace(SendKey{id, type, ch});
    SendStat& s = it->second;
    if (ch == 0) g_peers[id] = GetTickCount64();
    ++s.n;
    ++s.total;
    s.bytes += n;
    if (n < s.min) s.min = n;
    if (n > s.max) s.max = n;
    if (fresh)
      RB_LOG("[steam] SendP2PPacket: new peer %06x (account type %u), channel %d, send type %d, %u bytes", id_hash(id),
             id_type(id), ch, type, n);
    const ULONGLONG now = GetTickCount64();
    if (!g_send_report) g_send_report = now;
    if (now - g_send_report >= 10000) {
      g_send_report = now;
      for (auto& [k, v] : g_sends) {
        if (!v.n) continue;
        RB_LOG("[steam] last 10 s: peer %06x channel %d type %d: %llu packets (%llu in all), %llu bytes, %u..%u each",
               id_hash(k.id), k.ch, k.type, (unsigned long long)v.n, (unsigned long long)v.total,
               (unsigned long long)v.bytes, v.min, v.max);
        v.n = v.bytes = 0;
        v.min = UINT32_MAX;
        v.max = 0;
      }
    }
  }
  return g_send(g_real_net, id, data, n, type, ch);
}

// ---- The room step (docs/notes/09-netcode.md, run 17) ----
// In a stalled lobby the joining PC never reads the host's two-player member list. These lines show whether Steam
// delivers it: our own listeners for Steam's lobby callbacks, Steam's copy of the list (read without the game), and
// how often the game reads it. Everything here runs inside the game's SteamAPI_RunCallbacks call, on its thread.
constexpr const char* kMembersKey = "__online_si_binary_21";
struct RoomStep {
  std::string list;          // Steam's copy of the member list, last seen
  int members = -1;          // players in the lobby, as Steam says
  unsigned updates = 0;      // LobbyDataUpdate_t callbacks
  unsigned reads = 0;        // the game's GetLobbyData calls for the list
  ULONGLONG t_update = 0, t_read = 0, t_report = 0;
  std::string read_list;     // the list as the game last read it
  bool own = false;          // we write the list (the host): nothing to read
  ULONGLONG t_behind = 0;    // since when Steam's list differs from read_list (0: it doesn't)
  ULONGLONG t_repeat = 0;    // last repeat_update()
  unsigned repeats = 0;
};
std::atomic<uint64_t> g_me{0};  // our own SteamID
std::map<uint64_t, RoomStep> g_step;  // guarded by g_mu; entries go on LeaveLobby
int g_cb_lines = 0;                   // callback lines in this lobby (capped)
constexpr int kMaxCbLines = 200;

// Steam's copy, into our own buffers (GetLobbyData returns a pointer Steam reuses; the game may be using it).
std::string steam_value(uint64_t lobby, const char* want) {
  using Count_t = int(__fastcall*)(void*, uint64_t);
  using ByIndex_t = bool(__fastcall*)(void*, uint64_t, int, char*, int, char*, int);
  void** vt = *reinterpret_cast<void***>(g_real_mm);
  const int n = reinterpret_cast<Count_t>(vt[0xa8 / 8])(g_real_mm, lobby);
  static char key[256], value[8192];  // k_nMaxLobbyKeyLength 255, k_cubChatMetadataMax 8192; one thread at a time
  for (int i = 0; i < n && i < 256; ++i) {
    key[0] = value[0] = 0;
    if (!reinterpret_cast<ByIndex_t>(vt[0xb0 / 8])(g_real_mm, lobby, i, key, sizeof key, value, sizeof value)) continue;
    if (strcmp(key, want) == 0) return text(value);
  }
  return "";
}
int steam_members(uint64_t lobby) {
  using Num_t = int(__fastcall*)(void*, uint64_t);
  return reinterpret_cast<Num_t>((*reinterpret_cast<void***>(g_real_mm))[0x88 / 8])(g_real_mm, lobby);
}

// The SDK's CCallbackBase (steam_api_common.h): same members in the same order, so the same layout.
class SteamCallbackBase {
 public:
  virtual void Run(void* param) = 0;
  virtual void Run(void* param, bool io_failure, uint64_t call) = 0;
  virtual int GetCallbackSizeBytes() = 0;

 protected:
  uint8_t flags_ = 0;
  int id_ = 0;
};
struct LobbyEnter {  // 504
  uint64_t lobby;
  uint32_t permissions;
  bool locked;
  uint32_t response;  // 1 = success
};
struct LobbyDataUpdate {  // 505
  uint64_t lobby, member;  // member == lobby: the lobby's own data
  uint8_t success;
};
struct LobbyChatUpdate {  // 506
  uint64_t lobby, changed, by;
  uint32_t state;  // 1 entered, 2 left, 4 disconnected, 8 kicked, 16 banned
};
struct P2PConnectFail {  // 1203
  uint64_t id;
  uint8_t error;
};

void on_callback(const LobbyEnter& e) {
  std::lock_guard lock(g_mu);
  g_cb_lines = 0;
  RB_LOG("[steam] callback LobbyEnter %06x: response %u (1 = ok)", id_hash(e.lobby), e.response);
}
void on_callback(const LobbyDataUpdate& e) {
  std::lock_guard lock(g_mu);
  if (!g_in.count(e.lobby)) return;  // also sent for the lobbies of a search
  RoomStep& s = g_step[e.lobby];
  ++s.updates;
  s.t_update = GetTickCount64();
  if (g_cb_lines++ < kMaxCbLines)
    RB_LOG("[steam] callback LobbyDataUpdate %06x: %s%06x, success %u (number %u)", id_hash(e.lobby),
           e.member == e.lobby ? "lobby data " : "data of member ", id_hash(e.member), e.success, s.updates);
}
void on_callback(const LobbyChatUpdate& e) {
  RB_LOG("[steam] callback LobbyChatUpdate %06x: member %06x, change %u (1 entered, 2 left, 4 disconnected)",
         id_hash(e.lobby), id_hash(e.changed), e.state);
}
void on_callback(const P2PConnectFail& e) {
  RB_LOG("[steam] callback P2PSessionConnectFail: peer %06x, error %u", id_hash(e.id), e.error);
}
template <class T>
class Listener final : public SteamCallbackBase {
 public:
  void Run(void* param) override { on_callback(*static_cast<const T*>(param)); }
  void Run(void* param, bool, uint64_t) override { Run(param); }
  int GetCallbackSizeBytes() override { return sizeof(T); }
};
Listener<LobbyEnter> g_on_enter;
Listener<LobbyDataUpdate> g_on_data;
Listener<LobbyChatUpdate> g_on_chat;
Listener<P2PConnectFail> g_on_fail;

// ---- A lost lobby update (docs/notes/09-netcode.md, run 19) ----
// The game's handler for LobbyDataUpdate_t (+0x1f24560, the session class) drops an update that arrives before the join
// is finished (state +0xd48 not 1 or 2) and nothing reads the list again later: the room step then waits forever. In a
// room (g_rooms) whose list the game hasn't read in Steam's current version, we call the handler again once it takes
// updates. It reads Steam's copy itself; we only pass the lobby's ID.
// The sessions come from the handler itself: each join starts with an update for its new session (dropped, normally). The
// constructor +0x1f22700 is never called (inlined in +0x1f2aee0).
constexpr uintptr_t kRvaSessionVtable = 0x4d10890, kRvaSessionDtor = 0x1f22880, kRvaOnLobbyData = 0x1f24560;
using SessionDtor_t = void*(__fastcall*)(void*, uint32_t);
using OnLobbyData_t = void(__fastcall*)(void*, const LobbyDataUpdate*);
SessionDtor_t g_session_dtor = nullptr;
OnLobbyData_t g_on_lobby_data = nullptr;
std::set<void*> g_sessions;  // live session objects that got an update; guarded by g_mu
constexpr unsigned kMaxRepeats = 30;

struct SessionState {
  uint64_t lobby = 0;
  int kind = -1, step = -1;  // +0xd8 (takes updates at 2 and 4), +0xd48 (1 once joined, 2; else the update is dropped)
  bool takes_updates() const { return (kind == 2 || kind == 4) && (step == 1 || step == 2); }
};
SessionState session_state(void* session) {
  SessionState st;
  const auto* p = static_cast<const uint8_t*>(session);
  __try {
    if (*reinterpret_cast<const uintptr_t*>(p) != mem::rva(kRvaSessionVtable)) return st;  // not (or no longer) a session
    st.lobby = *reinterpret_cast<const uint64_t*>(p + 0x1010);
    st.kind = *reinterpret_cast<const uint8_t*>(p + 0xd8);
    st.step = *reinterpret_cast<const int*>(p + 0xd48);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    st.lobby = 0;
    st.kind = st.step = -1;
  }
  return st;
}

void* __fastcall hook_session_dtor(void* session, uint32_t flags) {
  {
    std::lock_guard lock(g_mu);
    g_sessions.erase(session);
  }
  return g_session_dtor(session, flags);
}
void __fastcall hook_on_lobby_data(void* session, const LobbyDataUpdate* e) {
  const SessionState st = session_state(session);
  {
    std::lock_guard lock(g_mu);
    g_sessions.insert(session);
    if (!st.takes_updates() && g_in.count(e->lobby) && g_cb_lines++ < kMaxCbLines)
      RB_LOG("[steam] the game DROPS a data update for lobby %06x: its session isn't ready (kind %d, step %d)",
             id_hash(e->lobby), st.kind, st.step);
  }
  g_on_lobby_data(session, e);
}

// On the game's thread, inside SteamAPI_RunCallbacks, where Steam would call the handler too.
void repeat_update(uint64_t lobby) {
  void* session = nullptr;
  SessionState st;
  {
    std::lock_guard lock(g_mu);
    for (void* x : g_sessions) {
      st = session_state(x);
      if (st.lobby == lobby && st.takes_updates()) {
        session = x;
        break;
      }
    }
    RoomStep& s = g_step[lobby];
    s.t_repeat = GetTickCount64();
    ++s.repeats;
    if (!session) {
      for (void* x : g_sessions) {
        st = session_state(x);
        RB_LOG("[steam] room step %06x: the game missed the player list, but session %p isn't ready (lobby %06x, kind %d, "
               "step %d)",
               id_hash(lobby), x, id_hash(st.lobby), st.kind, st.step);
      }
      if (g_sessions.empty()) RB_LOG("[steam] room step %06x: the game missed the player list; no session object", id_hash(lobby));
      return;
    }
  }
  static LobbyDataUpdate e;
  e = {lobby, lobby, 1};
  g_on_lobby_data(session, &e);
  std::lock_guard lock(g_mu);
  const auto it = g_step.find(lobby);
  if (it == g_step.end()) return;
  const RoomStep& s = it->second;
  RB_LOG("[steam] room step %06x: the game missed the player list; update repeated (number %u, session kind %d, step %d): %s",
         id_hash(lobby), s.repeats, st.kind, st.step, s.read_list == s.list ? "read now" : "still not read");
}

// Every 250 ms per lobby we're in: a line when Steam's copy or the player count changed, and one every 5 s while the
// list still has an "08 ff" entry ("CP8" in base64), i.e. while the room step isn't through.
void watch_room_step() {
  static ULONGLONG last = 0;
  const ULONGLONG now = GetTickCount64();
  if (now - last < 250) return;
  last = now;
  std::vector<uint64_t> lobbies;
  {
    std::lock_guard lock(g_mu);
    lobbies.assign(g_in.begin(), g_in.end());
  }
  std::vector<uint64_t> behind;
  for (uint64_t l : lobbies) {
    const std::string list = steam_value(l, kMembersKey);
    const int members = steam_members(l);
    std::lock_guard lock(g_mu);
    if (!g_in.count(l)) continue;
    RoomStep& s = g_step[l];
    if (s.own || !g_rooms.count(l) || list.empty() || list == s.read_list) {
      s.t_behind = 0;
    } else if (!s.t_behind) {
      s.t_behind = now;
    } else if (now - s.t_behind >= 250 && now - s.t_repeat >= 1000 && s.repeats < kMaxRepeats) {
      behind.push_back(l);
    }
    const bool changed = list != s.list || members != s.members;
    const bool waiting = members > 1 && list.find("CP8") != std::string::npos;
    if (!changed && !(waiting && now - s.t_report >= 5000)) continue;
    s.list = list;
    s.members = members;
    s.t_report = now;
    const long long up = s.t_update ? static_cast<long long>(now - s.t_update) : -1;
    const long long rd = s.t_read ? static_cast<long long>(now - s.t_read) : -1;
    RB_LOG("[steam] room step %06x: %s, Steam has %d players, list \"%s\"; %u data updates (last %lld ms ago), the game "
           "read the list %u times (last %lld ms ago)",
           id_hash(l), changed ? "changed" : "waiting", members, list.c_str(), s.updates, up, s.reads, rd);
  }
  if (g_on_lobby_data)
    for (uint64_t l : behind) repeat_update(l);
}

using RunCallbacks_t = void(__cdecl*)();
using Register_t = void(__cdecl*)(SteamCallbackBase*, int);
using SteamUser_t = int(__cdecl*)();
RunCallbacks_t g_run_callbacks = nullptr;
Register_t g_register = nullptr;
SteamUser_t g_steam_user = nullptr;
std::atomic_flag g_cb_busy = ATOMIC_FLAG_INIT;

void __cdecl hook_run_callbacks() {
  if (!g_cb_busy.test_and_set()) {
    if (g_steam_user()) {  // 0 once Steam is shut down
      static bool registered = false;
      if (!registered) {
        registered = true;
        g_register(&g_on_enter, 504);
        g_register(&g_on_data, 505);
        g_register(&g_on_chat, 506);
        g_register(&g_on_fail, 1203);
        RB_LOG("[steam] room step: listening to Steam's lobby callbacks");
      }
      watch_room_step();
    }
    g_cb_busy.clear();
  }
  g_run_callbacks();
}
template <class T>
bool hook_game(uintptr_t rva, T detour, T* orig) {
  void* target = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(orig)) == MH_OK &&
         hooking::enable(target) == MH_OK;
}
void install_room_step(HMODULE steam) {
  const bool ok = hook_game(kRvaSessionDtor, &hook_session_dtor, &g_session_dtor) &&
                  hook_game(kRvaOnLobbyData, &hook_on_lobby_data, &g_on_lobby_data);
  RB_LOG("[steam] room step: repeating lost lobby updates %s", ok ? "on (rooms only)" : "OFF: a hook FAILED");
  void* run = reinterpret_cast<void*>(GetProcAddress(steam, "SteamAPI_RunCallbacks"));
  g_register = reinterpret_cast<Register_t>(GetProcAddress(steam, "SteamAPI_RegisterCallback"));
  g_steam_user = reinterpret_cast<SteamUser_t>(GetProcAddress(steam, "SteamAPI_GetHSteamUser"));
  if (!run || !g_register || !g_steam_user ||
      MH_CreateHook(run, reinterpret_cast<void*>(&hook_run_callbacks), reinterpret_cast<void**>(&g_run_callbacks)) !=
          MH_OK ||
      hooking::enable(run) != MH_OK)
    RB_LOG("[steam] room step: hook on SteamAPI_RunCallbacks FAILED");
}

// ---- ISteamUser (SteamUser023): voice chat ----
// The game's voice object (state at +0xb8: 1 idle, 2 recording, 3 stopping) calls StartVoiceRecording (+0x1f3fac0),
// GetVoice every poll (+0x1f3fac0: NotRecording in state 3 puts it back to 1), StopVoiceRecording (+0x1f40140,
// +0x1f3f8b0) and DecompressVoice for what others send (+0x1f3fbd0, then played); docs/notes/14-voice-chat.md.
// Two switches: voice chat (LB; off: nothing sent or played) and the microphone (RB; only with voice chat on). The real
// recording runs only with both on and the game recording; GetVoice gives no data otherwise, DecompressVoice no data
// with voice chat off. The game's own start / stop are remembered, so the microphone is started only if the game has it on.
enum : int { kVoiceOk = 0, kVoiceNotRecording = 2, kVoiceNoData = 3 };
using VoiceStart_t = void(__fastcall*)(void*);
using GetAvailableVoice_t = int(__fastcall*)(void*, uint32_t*, uint32_t*, uint32_t);
using GetVoice_t = int(__fastcall*)(void*, bool, void*, uint32_t, uint32_t*, bool, void*, uint32_t, uint32_t*, uint32_t);
using DecompressVoice_t = int(__fastcall*)(void*, const void*, uint32_t, void*, uint32_t, uint32_t*, uint32_t);
void* g_real_user = nullptr;
VoiceStart_t g_vstart = nullptr, g_vstop = nullptr;
GetAvailableVoice_t g_vavail = nullptr;
GetVoice_t g_vget = nullptr;
DecompressVoice_t g_vdecomp = nullptr;
std::mutex g_voice_mu;
std::atomic<bool> g_chat_on{true};      // voice chat (LB): on at the start, kept between lobbies
std::atomic<bool> g_mic_on{false};      // the microphone (RB): off at the start and each time a lobby is entered
std::atomic<bool> g_voice_ready{false};  // the proxy is in place
bool g_game_records = false;             // the game's last call was StartVoiceRecording (under g_voice_mu)
bool g_mic = false;                      // the real recording is on (under g_voice_mu)
std::atomic<uint32_t> g_voice_sent{0}, g_voice_heard{0};  // packets sent / played since the last change (logged)

bool sending() { return g_chat_on.load(std::memory_order_relaxed) && g_mic_on.load(std::memory_order_relaxed); }
// The real recording as the switches and the game want it (under g_voice_mu).
void apply_mic() {
  if (!g_real_user || !g_vstart) return;
  const bool want = sending() && g_game_records;
  if (want && !g_mic) g_vstart(g_real_user);
  if (!want && g_mic) g_vstop(g_real_user);
  g_mic = want;
}

void __fastcall hook_vstart(void*) {
  std::lock_guard lock(g_voice_mu);
  if (!g_game_records) RB_LOG("[voice] the game starts the microphone%s", sending() ? "" : " (muted: kept off)");
  g_game_records = true;
  apply_mic();
}
void __fastcall hook_vstop(void*) {
  std::lock_guard lock(g_voice_mu);
  if (g_game_records) RB_LOG("[voice] the game stops the microphone");
  g_game_records = false;
  g_vstop(g_real_user);
  g_mic = false;
}
int __fastcall hook_vavail(void*, uint32_t* compressed, uint32_t* raw, uint32_t rate) {
  if (!sending()) {
    if (compressed) *compressed = 0;
    if (raw) *raw = 0;
    return kVoiceNoData;
  }
  return g_vavail(g_real_user, compressed, raw, rate);
}
int __fastcall hook_vget(void*, bool want, void* dest, uint32_t size, uint32_t* written, bool want_raw, void* raw,
                         uint32_t raw_size, uint32_t* raw_written, uint32_t rate) {
  if (!sending()) {
    if (written) *written = 0;
    if (raw_written) *raw_written = 0;
    std::lock_guard lock(g_voice_mu);  // what the real call would say with the microphone off
    return g_game_records ? kVoiceNoData : kVoiceNotRecording;
  }
  const int r = g_vget(g_real_user, want, dest, size, written, want_raw, raw, raw_size, raw_written, rate);
  if (r == kVoiceOk && written && *written) g_voice_sent.fetch_add(1, std::memory_order_relaxed);
  return r;
}
int __fastcall hook_vdecomp(void*, const void* in, uint32_t n, void* dest, uint32_t size, uint32_t* written, uint32_t rate) {
  if (!g_chat_on.load(std::memory_order_relaxed)) {
    if (written) *written = 0;
    return kVoiceNoData;
  }
  const int r = g_vdecomp(g_real_user, in, n, dest, size, written, rate);
  if (r == kVoiceOk && written && *written) g_voice_heard.fetch_add(1, std::memory_order_relaxed);
  return r;
}
void voice_change(std::atomic<bool>& which, bool on, const char* what, const char* why) {
  std::lock_guard lock(g_voice_mu);
  const bool was = which.exchange(on);
  apply_mic();
  if (was != on)
    RB_LOG("[voice] %s %s (%s); voice chat %s, microphone %s, recording %s, the game %s it; since the last change %u "
           "packets sent, %u heard",
           what, on ? "ON" : "off", why, g_chat_on ? "on" : "off", g_mic_on ? "on" : "off", g_mic ? "on" : "off",
           g_game_records ? "has started" : "hasn't started", g_voice_sent.exchange(0), g_voice_heard.exchange(0));
}

// ---- ISteamMatchmaking (SteamMatchMaking009) ----
using CreateLobby_t = uint64_t(__fastcall*)(void*, int, int);
using JoinLobby_t = uint64_t(__fastcall*)(void*, uint64_t);
using LeaveLobby_t = void(__fastcall*)(void*, uint64_t);
using GetData_t = const char*(__fastcall*)(void*, uint64_t, const char*);
using SetData_t = bool(__fastcall*)(void*, uint64_t, const char*, const char*);
using SetType_t = bool(__fastcall*)(void*, uint64_t, int);
using StrFilter_t = void(__fastcall*)(void*, const char*, const char*, int);
using NumFilter_t = void(__fastcall*)(void*, const char*, int, int);
using NearFilter_t = void(__fastcall*)(void*, const char*, int);
using ReqList_t = uint64_t(__fastcall*)(void*);
CreateLobby_t g_create = nullptr;
JoinLobby_t g_join = nullptr;
LeaveLobby_t g_leave = nullptr;
GetData_t g_get = nullptr;
SetData_t g_set = nullptr;
SetType_t g_settype = nullptr;
StrFilter_t g_strf = nullptr;
NumFilter_t g_numf = nullptr;
NearFilter_t g_nearf = nullptr;
ReqList_t g_reqlist = nullptr;
std::map<std::pair<uint64_t, std::string>, std::string> g_data;  // (lobby, key) -> last value seen

uint64_t __fastcall hook_create(void*, int type, int max) {
  RB_LOG("[steam] CreateLobby: type %d (0 private, 1 friends only, 2 public, 3 invisible), %d members", type, max);
  if (g_voice_ready) voice_change(g_mic_on, false, "microphone", "creating a lobby");
  return g_create(g_real_mm, type, max);
}
uint64_t __fastcall hook_join(void*, uint64_t lobby) {
  RB_LOG("[steam] JoinLobby %06x", id_hash(lobby));
  if (g_voice_ready) voice_change(g_mic_on, false, "microphone", "joining a lobby");
  {
    std::lock_guard lock(g_mu);
    g_in.insert(lobby);
  }
  return g_join(g_real_mm, lobby);
}
void __fastcall hook_leave(void*, uint64_t lobby) {
  RB_LOG("[steam] LeaveLobby %06x", id_hash(lobby));
  {
    std::lock_guard lock(g_mu);
    g_in.erase(lobby);
    g_step.erase(lobby);
  }
  g_leave(g_real_mm, lobby);
}
bool __fastcall hook_settype(void*, uint64_t lobby, int type) {
  RB_LOG("[steam] SetLobbyType %06x: %d", id_hash(lobby), type);
  return g_settype(g_real_mm, lobby, type);
}
void note_data(const char* how, uint64_t lobby, const char* key, const char* value) {
  const std::string k = text(key, 80), v = text(value);
  std::lock_guard lock(g_mu);
  auto& last = g_data[{lobby, k}];
  if (last == v && !last.empty()) return;
  last = v;
  if (line_ok()) RB_LOG("[steam] %s lobby %06x \"%s\" = \"%s\"", how, id_hash(lobby), k.c_str(), v.c_str());
}
const char* __fastcall hook_get(void*, uint64_t lobby, const char* key) {
  const char* r = g_get(g_real_mm, lobby, key);
  if (key && strcmp(key, kMembersKey) == 0) {
    std::lock_guard lock(g_mu);
    if (g_in.count(lobby)) {
      RoomStep& s = g_step[lobby];
      ++s.reads;
      s.read_list = text(r);
      s.t_read = GetTickCount64();
    }
  }
  if (r && *r) {
    note_data("GetLobbyData", lobby, key, r);
    std::lock_guard lock(g_mu);
    note_room(lobby, key, r);
  }
  return r;
}
bool __fastcall hook_set(void*, uint64_t lobby, const char* key, const char* value) {
  note_data("SetLobbyData", lobby, key, value);
  {
    std::lock_guard lock(g_mu);
    g_in.insert(lobby);  // only the owner sets lobby data
    if (key && strcmp(key, kMembersKey) == 0) g_step[lobby].own = true;
    note_room(lobby, key, value);
  }
  return g_set(g_real_mm, lobby, key, value);
}
void __fastcall hook_strf(void*, const char* key, const char* value, int cmp) {
  {
    std::lock_guard lock(g_mu);
    if (line_ok())
      RB_LOG("[steam] lobby list filter: \"%s\" %d \"%s\"", text(key, 80).c_str(), cmp, text(value).c_str());
  }
  g_strf(g_real_mm, key, value, cmp);
}
void __fastcall hook_numf(void*, const char* key, int value, int cmp) {
  {
    std::lock_guard lock(g_mu);
    if (line_ok()) RB_LOG("[steam] lobby list filter: \"%s\" %d %d (numeric)", text(key, 80).c_str(), cmp, value);
  }
  g_numf(g_real_mm, key, value, cmp);
}
void __fastcall hook_nearf(void*, const char* key, int value) {
  {
    std::lock_guard lock(g_mu);
    if (line_ok()) RB_LOG("[steam] lobby list filter: \"%s\" near %d", text(key, 80).c_str(), value);
  }
  g_nearf(g_real_mm, key, value);
}
uint64_t __fastcall hook_reqlist(void*) {
  RB_LOG("[steam] RequestLobbyList");
  return g_reqlist(g_real_mm);
}

// A proxy for one of the game's cached Steam interface pointers: every vtable slot is a stub that puts the real
// interface in rcx and jumps to the real slot (all other registers and the stack untouched), except the slots we
// log, which go to our functions (they call the real interface). Only the game's calls through that one cached
// pointer see it; steamclient64's own code is not touched (its slot stubs are shared between interfaces).
constexpr int kSlots = 64;
struct Proxy {
  void** vt;
};
Proxy* make_proxy(void* real) {
  auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSlots * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  auto* vt = static_cast<void**>(VirtualAlloc(nullptr, kSlots * 8 + sizeof(Proxy), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  if (!code || !vt) return nullptr;
  for (int i = 0; i < kSlots; ++i) {
    uint8_t* p = code + i * 32;
    const uint64_t r = reinterpret_cast<uint64_t>(real);
    const int32_t disp = i * 8;
    p[0] = 0x48, p[1] = 0xB9;  // mov rcx, imm64
    memcpy(p + 2, &r, 8);
    p[10] = 0x48, p[11] = 0x8B, p[12] = 0x01;  // mov rax, [rcx]
    p[13] = 0xFF, p[14] = 0xA0;                 // jmp [rax + disp32]
    memcpy(p + 15, &disp, 4);
    vt[i] = p;
  }
  FlushInstructionCache(GetCurrentProcess(), code, kSlots * 32);
  auto* proxy = reinterpret_cast<Proxy*>(vt + kSlots);
  proxy->vt = vt;
  return proxy;
}

// The game's context data for an interface (CSteamAPIContextInitData: init function, counter, then the cached
// pointer at +0x10). SteamInternal_ContextInit fills it (and refills it if Steam restarts, dropping the proxy).
bool install_proxy(uintptr_t rva_init, void* real, Proxy* proxy, const char* what) {
  using CtxInit_t = void* (*)(void*);
  static const auto ctx_init = reinterpret_cast<CtxInit_t>(
      GetProcAddress(GetModuleHandleW(L"steam_api64.dll"), "SteamInternal_ContextInit"));
  void* data = reinterpret_cast<void*>(mem::rva(rva_init));
  void** slot = ctx_init ? static_cast<void**>(ctx_init(data)) : nullptr;
  const bool ok = proxy && slot == reinterpret_cast<void**>(static_cast<uint8_t*>(data) + 0x10) && *slot == real;
  if (!ok) {
    RB_LOG("[steam] %s: the game's cached pointer at +0x%llx isn't the interface (%p, %p vs %p): not proxied", what,
           (unsigned long long)rva_init + 0x10, slot, slot ? *slot : nullptr, real);
    return false;
  }
  InterlockedExchangePointer(slot, proxy);
  return true;
}

template <class T>
void route(Proxy* proxy, void* real, size_t off, T detour, T* orig) {
  *orig = reinterpret_cast<T>((*reinterpret_cast<void***>(real))[off / 8]);
  proxy->vt[off / 8] = reinterpret_cast<void*>(detour);
}

DWORD WINAPI waiter(void*) {
  // Steam comes up during the game's start; wait for its user handle (up to 3 minutes).
  HMODULE h = nullptr;
  using GetUser_t = int (*)();
  using Find_t = void* (*)(int, const char*);
  GetUser_t get_user = nullptr;
  Find_t find = nullptr;
  int user = 0;
  for (int i = 0; i < 360 && !user; ++i) {
    if (!h) h = GetModuleHandleW(L"steam_api64.dll");
    if (h && !get_user) {
      get_user = reinterpret_cast<GetUser_t>(GetProcAddress(h, "SteamAPI_GetHSteamUser"));
      find = reinterpret_cast<Find_t>(GetProcAddress(h, "SteamInternal_FindOrCreateUserInterface"));
    }
    if (get_user && find) user = get_user();
    if (!user) Sleep(500);
  }
  if (!user) {
    RB_LOG("[steam] Steam user not available after 3 minutes: probe off");
    return 0;
  }
  void* net = find(user, "SteamNetworking006");
  void* mm = find(user, "SteamMatchMaking009");
  void* su = find(user, "SteamUser023");
  if (su) {
    using GetId_t = uint64_t*(__fastcall*)(void*, uint64_t*);
    uint64_t me = 0;
    reinterpret_cast<GetId_t>((*reinterpret_cast<void***>(su))[2])(su, &me);
    g_me = me;
    RB_LOG("[steam] own SteamID %06x (account type %u)", id_hash(me), id_type(me));
  }
  // The game's context data (docs/notes/10-netplay-design.md): SteamNetworking006 at +0x5d0ad90 (init +0x1f30e60),
  // SteamMatchMaking009 at +0x5d0ada8 (init +0x1f31480).
  bool net_ok = false, mm_ok = false;
  if (net && build::supported()) {
    g_real_net = net;
    Proxy* p = make_proxy(net);
    if (p) route(p, net, 0x0, &hook_send, &g_send);
    net_ok = install_proxy(0x5d0ad90, net, p, "SteamNetworking006");
  }
  if (mm && build::supported()) {
    g_real_mm = mm;
    Proxy* p = make_proxy(mm);
    if (p) {
      route(p, mm, 0x20, &hook_reqlist, &g_reqlist);
      route(p, mm, 0x28, &hook_strf, &g_strf);
      route(p, mm, 0x30, &hook_numf, &g_numf);
      route(p, mm, 0x38, &hook_nearf, &g_nearf);
      route(p, mm, 0x68, &hook_create, &g_create);
      route(p, mm, 0x70, &hook_join, &g_join);
      route(p, mm, 0x78, &hook_leave, &g_leave);
      route(p, mm, 0x98, &hook_get, &g_get);
      route(p, mm, 0xa0, &hook_set, &g_set);
      route(p, mm, 0x108, &hook_settype, &g_settype);
    }
    mm_ok = install_proxy(0x5d0ada8, mm, p, "SteamMatchMaking009");
    if (mm_ok) install_room_step(h);
  }
  // SteamUser023 at +0x5d0a920 (init +0x870de0): only the voice slots go to our functions.
  bool user_ok = false;
  if (su && build::supported() && config::get_int(L"debug", L"voice_mute", 1)) {
    Proxy* p = make_proxy(su);
    if (p) {
      std::lock_guard lock(g_voice_mu);
      g_real_user = su;
      route(p, su, 0x38, &hook_vstart, &g_vstart);
      route(p, su, 0x40, &hook_vstop, &g_vstop);
      route(p, su, 0x48, &hook_vavail, &g_vavail);
      route(p, su, 0x50, &hook_vget, &g_vget);
      route(p, su, 0x58, &hook_vdecomp, &g_vdecomp);
    }
    user_ok = install_proxy(0x5d0a920, su, p, "SteamUser023");
    if (!user_ok) {
      std::lock_guard lock(g_voice_mu);
      g_vstart = nullptr;  // apply_mic leaves the real recording alone
    }
    g_voice_ready = user_ok;
  }
  RB_LOG("[steam] probe on (read-only, the game's own calls only): networking %s, matchmaking %s, voice %s",
         net_ok ? "proxied" : "NOT proxied", mm_ok ? "proxied" : "NOT proxied",
         user_ok ? "proxied (microphone off until RB in a room, LB: voice chat)" : "NOT proxied");
  return 0;
}
}  // namespace

uint32_t hash(uint64_t id) { return id_hash(id); }
bool voice_ready() { return g_voice_ready.load(); }
bool voice_chat_on() { return g_chat_on.load(std::memory_order_relaxed); }
bool mic_on() { return g_mic_on.load(std::memory_order_relaxed); }
void set_voice_chat(bool on, const char* why) {
  if (g_voice_ready) voice_change(g_chat_on, on, "voice chat", why);
}
void set_mic(bool on, const char* why) {
  if (g_voice_ready) voice_change(g_mic_on, on, "microphone", why);
}
void* networking() { return g_send ? g_real_net : nullptr; }

uint64_t room_lobby() {
  std::lock_guard lock(g_mu);
  for (uint64_t l : g_in)
    if (g_rooms.count(l)) return l;
  return 0;
}

uint64_t match_lobby(bool* ranked) {
  std::lock_guard lock(g_mu);
  for (uint64_t l : g_in)
    if (g_rooms.count(l)) {
      if (ranked) *ranked = false;
      return l;
    }
  for (uint64_t l : g_in)
    if (g_ranked.count(l)) {
      if (ranked) *ranked = true;
      return l;
    }
  return 0;
}

bool lobby_member(uint64_t lobby, uint64_t id) {
  if (!g_real_mm || !lobby || !id) return false;
  using Num_t = int(__fastcall*)(void*, uint64_t);
  using Member_t = uint64_t*(__fastcall*)(void*, uint64_t*, uint64_t, int);  // returns CSteamID (hidden pointer)
  void** vt = *reinterpret_cast<void***>(g_real_mm);
  const int n = reinterpret_cast<Num_t>(vt[0x88 / 8])(g_real_mm, lobby);
  for (int i = 0; i < n && i < 64; ++i) {
    uint64_t m = 0;
    reinterpret_cast<Member_t>(vt[0x90 / 8])(g_real_mm, &m, lobby, i);
    if (m == id) return true;
  }
  return false;
}

room_list::Opponent room_opponent(uint64_t lobby) {
  std::string list;
  {
    std::lock_guard lock(g_mu);
    const auto it = g_step.find(lobby);
    if (it == g_step.end()) return {};
    list = it->second.list;
  }
  return room_list::opponent(room_list::parse(list), g_me.load());
}

int lobby_members(uint64_t lobby) { return lobby && g_real_mm ? steam_members(lobby) : -1; }

std::vector<uint64_t> recent_peers(unsigned ms) {
  std::lock_guard lock(g_mu);
  std::vector<uint64_t> out;
  const ULONGLONG now = GetTickCount64();
  for (auto& [id, t] : g_peers)
    if (now - t <= ms) out.push_back(id);
  return out;
}

void install() {
  if (!config::get_int(L"debug", L"steam_probe", 1)) return;
  if (HANDLE t = CreateThread(nullptr, 0, waiter, nullptr, 0, nullptr)) {
    SetThreadDescription(t, L"rb steam_probe");
    CloseHandle(t);
  }
}
}  // namespace rb::steam_probe
