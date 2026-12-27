#include "core/net_display.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <unordered_set>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_link.h"
#include "core/net_probe.h"
#include "core/steam_probe.h"

namespace rb::net_display {
namespace {
// docs/notes/11-network-info.md
constexpr uintptr_t kRvaManager = 0x5e0b8b8;     // pointer to the layout manager
constexpr uintptr_t kRvaFind = 0x21d92a0;        // (manager, unused, u32 layout, s64 index) -> layout object, 0 = not loaded
constexpr uintptr_t kRvaSetText = 0x21d7270;     // (manager, unused, u32 layout, s32 index, u32 pane, wchar_t*, s32 length)
constexpr uintptr_t kRvaSetPosition = 0x168b150; // (pane, const float[3])
constexpr uintptr_t kRvaVisibility = 0x23e0a40;  // script function layout::set_pane_visibility
constexpr uintptr_t kRvaPlaying = 0x23df100;     // script function layout::is_playing_anime, called all the time
constexpr uintptr_t kRvaFlowState = 0x5e5e440;   // u8, battle-flow state (docs/notes/05-state.md, holder +0x380)
constexpr uint8_t kFindPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x49, 0x8B, 0xF9};
constexpr uint8_t kSetTextPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x49, 0x63, 0xF9};
constexpr uint8_t kSetPositionPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xDA};
constexpr uint8_t kVisibilityPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20};
constexpr uint8_t kPlayingPro[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x70};

constexpr uint32_t kHud = 0x68c58d27;  // the fight HUD's layout
enum Pane : uint32_t {
  kTextParent = 0x146,  // throwdown_left: only holds kText, at (-816, 473)
  kText = 0x147,        // PG_font_searching_player_l: "searching for opponents", not used in a room match
  kLine = 0x151,        // Null_telecom_visible: the game's network line, hidden if the option is off
  kPing3 = 0x159,       // the last pane the script sets for the line
};
// The text starts here: bottom right, about 138 wide. The screen is 1920 x 1080, centred on 0, y up.
// With the version under it, the two lines are centred on where the one line was (y -500): half a line (13) higher.
constexpr float kLeft = 784, kLineGap = 26, kY = -500 + kLineGap / 2;
constexpr float kParentX = -816, kParentY = 473;
// The mod's version under the rollback value, in a second box: the HUD's other "searching for opponents" text box,
// found by name (the game sets both together). A box's size scales its text, so one box can't hold two lines.
constexpr wchar_t kVersion[] = L"1.0.0-beta.1";
}  // namespace
const wchar_t* version() { return kVersion; }
namespace {
constexpr char kVersionPane[] = "PG_font_searching_player";
constexpr float kVersionY = kY - kLineGap;  // one line lower
// This box places its text differently from kText: at kLeft its text started 141 to the left of "Rollback" (user's
// screenshot, 2560 wide: 188 px at 1.33 px per unit). Lined up with the R.
constexpr float kVersionLeft = kLeft + 141;
constexpr uint32_t kLastPane = kPing3 + 2;  // 0x15b: the highest id the line's script uses, so every id up to it exists
constexpr uintptr_t kRvaTextBoxVtbl = 0x4ce0570;  // text box class (docs/notes/11-network-info.md)

// Round start, fight, KO. Not: 10 loading, 0 character intros, 8 results.
bool in_round() {
  const uint8_t state = *reinterpret_cast<const volatile uint8_t*>(mem::rva(kRvaFlowState));
  return state == 6 || state == 1 || state == 2;
}

using Find_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uint32_t, int64_t);
using SetText_t = void(__fastcall*)(uintptr_t, uint32_t, uint32_t, int32_t, uint32_t, const wchar_t*, int32_t);
using SetPosition_t = void(__fastcall*)(uintptr_t, const float*);
using Script_t = uint64_t(__fastcall*)(uintptr_t);
Script_t g_orig_visibility = nullptr, g_orig_playing = nullptr, g_orig_texture = nullptr;
constexpr uintptr_t kRvaTexture = 0x23e12e0;  // script function layout::set_pane_texture_i (5 arguments)
constexpr uint8_t kTexturePro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
                                   0x48, 0x89, 0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00};

std::atomic<bool> g_off{false};
std::atomic<bool> g_shown{false};  // the text was left visible

// The deepest rollback of the last second, in quarters: each slot holds (its quarter's number << 8 | frames).
constexpr ULONGLONG kSlotMs = 250;
std::atomic<uint64_t> g_slots[4] = {};
uint64_t longest() {
  const uint64_t q = GetTickCount64() / kSlotMs;
  uint64_t best = 0;
  for (auto& s : g_slots) {
    const uint64_t v = s.load(std::memory_order_relaxed);
    if (q - (v >> 8) < std::size(g_slots)) best = std::max(best, v & 0xff);
  }
  return best;
}

template <class T>
T& at(uintptr_t p, size_t offset) {
  return *reinterpret_cast<T*>(p + offset);
}
template <class F>
F method(uintptr_t object, size_t offset) {
  return reinterpret_cast<F>(at<uintptr_t>(at<uintptr_t>(object, 0), offset));
}

// Pane fields: flags at +0x104 (0x40 = hidden); method +0x78 gives colour and alpha (local alpha: +6).
void place(uintptr_t pane, float x, float y) {
  const float p[3] = {x, y, 0};
  reinterpret_cast<SetPosition_t>(mem::rva(kRvaSetPosition))(pane, p);
}
void show(uintptr_t pane, bool on) {
  uint32_t& flags = at<uint32_t>(pane, 0x104);
  flags = on ? flags & ~0x40u : flags | 0x40u;
}

// A pane's name ([+0xb0], a char string), or null if it can't be read.
const char* pane_name(uintptr_t pane) {
  __try {
    const char* name = *reinterpret_cast<const char* const*>(pane + 0xb0);
    if (!name || IsBadReadPtr(name, 64)) return nullptr;
    for (int i = 0; i < 64; ++i)
      if (!name[i]) return name;
    return nullptr;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return nullptr;
  }
}
// The pane's position (matrix [+0xe8], +0x30); false if it can't be read.
bool pane_position(uintptr_t pane, float& x, float& y) {
  __try {
    const uintptr_t m = *reinterpret_cast<const uintptr_t*>(pane + 0xe8);
    if (!m) return false;
    x = *reinterpret_cast<const float*>(m + 0x30);
    y = *reinterpret_cast<const float*>(m + 0x34);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

// The version box: searched once per HUD (by name, ids 1..kLastPane), with every text box of the HUD logged the first
// time. 0 = none.
uint32_t g_version_id = 0;
uintptr_t g_version_layout = 0;
template <class Get>
void update_version(uintptr_t manager, uintptr_t layout, Get pane, bool visible) {
  if (layout != g_version_layout) {
    g_version_layout = layout;
    g_version_id = 0;
    static bool listed = false;
    const uintptr_t vtbl = mem::rva(kRvaTextBoxVtbl);
    for (uint32_t id = 1; id <= kLastPane; ++id) {
      const uintptr_t p = pane(id);
      const char* name = p ? pane_name(p) : nullptr;
      if (!name) continue;
      if (!g_version_id && std::strcmp(name, kVersionPane) == 0) g_version_id = id;
      if (!listed && at<uintptr_t>(p, 0) == vtbl) {
        const uintptr_t parent = at<uintptr_t>(p, 0xd0);
        const char* pn = parent ? pane_name(parent) : nullptr;
        RB_LOG("[online] network info: HUD text box 0x%x \"%s\", size %d x %d, flags 0x%x, parent \"%s\"", id, name,
               at<int16_t>(p, 0xf0), at<int16_t>(p, 0xf2), at<uint32_t>(p, 0x104), pn ? pn : "?");
      }
    }
    listed = true;
    RB_LOG("[online] network info: version text %s (pane 0x%x)", g_version_id ? "on" : "off: no such box", g_version_id);
    // Its parent's alpha is set to full like kText's: anything else under that parent would show too.
    if (const uintptr_t parent = g_version_id ? at<uintptr_t>(pane(g_version_id), 0xd0) : 0) {
      const char* pn = pane_name(parent);
      float px = 0, py = 0;
      pane_position(parent, px, py);
      RB_LOG("[online] network info: version box's parent \"%s\" at (%.0f, %.0f)", pn ? pn : "?", px, py);
      for (uint32_t id = 1; id <= kLastPane; ++id) {
        const uintptr_t q = pane(id);
        if (!q || id == g_version_id || at<uintptr_t>(q, 0xd0) != parent) continue;
        const char* name = pane_name(q);
        RB_LOG("[online] network info:   also under it: 0x%x \"%s\", flags 0x%x", id, name ? name : "?", at<uint32_t>(q, 0x104));
      }
    }
  }
  if (!g_version_id) return;
  const uintptr_t p = pane(g_version_id);
  const uintptr_t parent = p ? at<uintptr_t>(p, 0xd0) : 0;
  float px = 0, py = 0;
  if (!parent || !pane_position(parent, px, py)) return;
  place(p, kVersionLeft - px, kVersionY - py);
  if (const uintptr_t colour = method<uintptr_t(__fastcall*)(uintptr_t, uint32_t)>(parent, 0x78)(parent, 0)) at<uint8_t>(colour, 6) = 0xff;
  show(p, visible);
  if (!visible) return;
  // Set again now and then like the rollback value: a load may have put an older text back. Never changes length.
  static ULONGLONG t_set = 0;
  const ULONGLONG now = GetTickCount64();
  if (now - t_set >= 250) {
    reinterpret_cast<SetText_t>(mem::rva(kRvaSetText))(manager, 0, kHud, 0, g_version_id, kVersion,
                                                      static_cast<int32_t>(std::size(kVersion) - 1));
    t_set = now;
  }
}

// Linked to a modded peer: the number. In a room or ranked match against anyone else (no mod, or one we can't link
// with): "N/A".
enum class Mode { kOff, kValue, kNone };

void update(uint64_t frames, bool wanted, Mode mode) {
  const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaManager));
  if (!manager) return;
  const uintptr_t layout = reinterpret_cast<Find_t>(mem::rva(kRvaFind))(manager, 0, kHud, 0);
  if (!layout) return;
  const uintptr_t list = layout + 0x18;
  const auto get = method<uintptr_t*(__fastcall*)(uintptr_t, uint32_t)>(list, 0x10);
  const auto pane = [&](uint32_t id) { return *get(list, id); };

  const uintptr_t text = pane(kText), parent = pane(kTextParent), line = pane(kLine);
  if (!text || !parent || !line) return;
  const bool visible = wanted && !(at<uint32_t>(line, 0x104) & 0x40);  // the game's option
  place(text, kLeft - kParentX, kY - kParentY);
  if (const uintptr_t colour = method<uintptr_t(__fastcall*)(uintptr_t, uint32_t)>(parent, 0x78)(parent, 0)) at<uint8_t>(colour, 6) = 0xff;
  show(text, visible);
  g_shown = visible;
  update_version(manager, layout, pane, visible);
  if (!wanted) return;

  // Always the same length in a match: the box's string never grows. Set again now and then because a rollback may have
  // put an older text back. "N/A" (no rollback) is one longer than the number; the box first held a longer text.
  static uint64_t shown = ~0ull;
  static ULONGLONG t_shown = 0;
  const ULONGLONG now = GetTickCount64();
  if (mode == Mode::kNone) frames = ~1ull;
  if (frames != shown || now - t_shown >= 250) {
    wchar_t out[32];
    const int n = mode == Mode::kNone
                      ? swprintf_s(out, L"Rollback: N/A")
                      : swprintf_s(out, L"Rollback: %uF", static_cast<unsigned>(std::min<uint64_t>(frames, 9)));
    reinterpret_cast<SetText_t>(mem::rva(kRvaSetText))(manager, 0, kHud, 0, kText, out, n);
    shown = frames;
    t_shown = now;
  }

  static ULONGLONG t_log = 0;
  static int logged = 0;
  if (logged < 20 && now - t_log >= 10'000) {
    t_log = now;
    ++logged;
    if (mode == Mode::kNone)
      RB_LOG("[online] network info: rollback value N/A (opponent without the mod) %s", visible ? "shown" : "hidden (the game's option)");
    else
      RB_LOG("[online] network info: rollback value %lluF %s", static_cast<unsigned long long>(frames),
             visible ? "shown" : "hidden (the game's option)");
  }
}

void guarded_update(uint64_t frames, bool wanted, Mode mode) {
  __try {
    update(frames, wanted, mode);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_off = true;
    RB_LOG("[online] network info: rollback value off, update FAILED (0x%08lx)", GetExceptionCode());
  }
}

// [debug] ui_log=1 (debug mode only): the script's pane visibility and texture calls, each argument list once (finding
// the ranked match screen's connection quality, 2026-12-25). An argument that points at short text shows it.
bool g_ui_log = false;
// Up to 40 printable characters at a, if a is readable memory; "" otherwise.
void short_text(uint64_t a, char (&t)[48]) {
  t[0] = 0;
  if (a < 0x10000 || a > 0x7fffffffffff) return;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<const void*>(a), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
      (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                                                     PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
    return;
  const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
  const auto* str = reinterpret_cast<const char*>(a);
  int j = 0;
  for (; j < 40 && a + j < end; ++j) {
    const char c = str[j];
    if (!c) break;
    if (c < 0x20 || c > 0x7e) {
      j = 0;
      break;
    }
    t[j] = c;
  }
  t[j] = 0;
}
void log_script(const char* what, uintptr_t ctx) {
  {
    const uintptr_t state = ctx ? at<uintptr_t>(ctx, 8) : 0;
    if (!state) return;
    const uintptr_t function = at<uintptr_t>(state, 8), entries = at<uintptr_t>(state, 0x18), count = at<uintptr_t>(state, 0x20);
    if (!function || !entries || !count) return;
    const uint64_t n = at<uint64_t>(count, 0);
    const uint16_t argc = at<uint16_t>(function, 0xa6);
    if (argc == 0 || argc > 8 || n < argc) return;
    uint64_t v[8];
    uint64_t h = 1469598103934665603ull ^ reinterpret_cast<uintptr_t>(what);
    for (uint16_t i = 0; i < argc; ++i) {
      v[i] = at<uint64_t>(entries, (n - argc + i) * 8);
      h = (h ^ v[i]) * 1099511628211ull;
    }
    {
      static std::mutex m;
      static std::unordered_set<uint64_t> seen;
      std::lock_guard lock(m);
      if (seen.size() >= 4000 || !seen.insert(h).second) return;
    }
    char line[512];
    int k = sprintf_s(line, "[ui] %s", what);
    for (uint16_t i = 0; i < argc && k > 0 && k < 400; ++i) {
      k += sprintf_s(line + k, sizeof line - k, " %llx", static_cast<unsigned long long>(v[i]));
      char t[48];
      short_text(v[i], t);
      if (t[0]) k += sprintf_s(line + k, sizeof line - k, " \"%s\"", t);
    }
    RB_LOG("%s", line);
  }
}

// The script's arguments: [[ctx+8]+0x20] -> entry count, [[ctx+8]+0x18] -> 8-byte entries (value u32 first), argument
// count u16 at [[ctx+8]+8]+0xa6.
bool is_call_for(uintptr_t ctx, uint32_t layout, uint32_t pane) {
  const uintptr_t state = ctx ? at<uintptr_t>(ctx, 8) : 0;
  if (!state) return false;
  const uintptr_t function = at<uintptr_t>(state, 8), entries = at<uintptr_t>(state, 0x18), count = at<uintptr_t>(state, 0x20);
  if (!function || !entries || !count) return false;
  const uint64_t n = at<uint64_t>(count, 0);
  if (at<uint16_t>(function, 0xa6) != 4 || n < 4) return false;
  return at<uint32_t>(entries, (n - 4) * 8) == layout && at<uint32_t>(entries, (n - 2) * 8) == pane;
}

// Only online, and only in a room or a ranked lobby.
Mode mode() {
  if (g_off.load(std::memory_order_relaxed) || !net_probe::online()) return Mode::kOff;
  if (net_link::linked_peer()) return Mode::kValue;
  return steam_probe::match_lobby() ? Mode::kNone : Mode::kOff;
}

uint64_t __fastcall hook_visibility(uintptr_t ctx) {
  if (g_ui_log) log_script("visibility", ctx);
  const Mode m = mode();
  const bool ours = m != Mode::kOff && is_call_for(ctx, kHud, kPing3);
  const uint64_t r = g_orig_visibility(ctx);
  if (ours) guarded_update(longest(), in_round(), m);
  return r;
}

// [debug] ui_log: a layout's panes, once per layout object (id, name, class, parent, position, size, flags).
constexpr uint32_t kMatchLayout = 0xee89e3bb;  // "Battle / Refuse" (pane 0x13), connection picture 0xa (run 2026-12-25 21:32)
// set_pane_texture_i's arguments: layout, index, pane, texture, value.
bool texture_call_for(uintptr_t ctx, uint32_t layout, uint32_t pane) {
  const uintptr_t state = ctx ? at<uintptr_t>(ctx, 8) : 0;
  if (!state) return false;
  const uintptr_t function = at<uintptr_t>(state, 8), entries = at<uintptr_t>(state, 0x18), count = at<uintptr_t>(state, 0x20);
  if (!function || !entries || !count) return false;
  const uint64_t n = at<uint64_t>(count, 0);
  if (at<uint16_t>(function, 0xa6) != 5 || n < 5) return false;
  return at<uint32_t>(entries, (n - 5) * 8) == layout && (pane == ~0u || at<uint32_t>(entries, (n - 3) * 8) == pane);
}
uintptr_t pane_at(uintptr_t layout, uint32_t id) {
  __try {
    const uintptr_t list = layout + 0x18;
    const auto get = method<uintptr_t*(__fastcall*)(uintptr_t, uint32_t)>(list, 0x10);
    const uintptr_t* slot = get(list, id);
    return slot ? *slot : 0;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}
void dump_panes(uint32_t id_, int32_t index, const char* why) {
  const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaManager));
  if (!manager) return;
  const uintptr_t layout = reinterpret_cast<Find_t>(mem::rva(kRvaFind))(manager, 0, id_, index);
  static std::mutex m;
  static uintptr_t dumped[16] = {};
  static int n_dumped = 0;
  {
    std::lock_guard lock(m);
    if (!layout || n_dumped >= 16 || std::find(dumped, dumped + n_dumped, layout) != dumped + n_dumped) return;
    dumped[n_dumped++] = layout;
  }
  RB_LOG("[ui] layout %08x/%d's panes (%s):", id_, index, why);
  const uintptr_t base = mem::rva(0);
  for (uint32_t id = 0; id <= 0x80; ++id) {
    const uintptr_t p = pane_at(layout, id);
    const char* name = p ? pane_name(p) : nullptr;
    if (!name) continue;
    const uintptr_t parent = at<uintptr_t>(p, 0xd0);
    const char* pn = parent ? pane_name(parent) : nullptr;
    float x = 0, y = 0;
    pane_position(p, x, y);
    RB_LOG("[ui]   pane 0x%x \"%s\": class +0x%llx%s, parent \"%s\", at (%.0f, %.0f), size %d x %d, flags 0x%x", id, name,
           static_cast<unsigned long long>(at<uintptr_t>(p, 0) - base), at<uintptr_t>(p, 0) == mem::rva(kRvaTextBoxVtbl) ? " (text box)" : "",
           pn ? pn : "-", x, y, at<int16_t>(p, 0xf0), at<int16_t>(p, 0xf2), at<uint32_t>(p, 0x104));
  }
}

// The ranked match screen's label (match_label). Its box, PG_text_03_val (200 x 48, at (80, -20) under "common"), goes
// to the connection row: "CONNECTION QUALITY" (pane 0x7) at y 30, the antenna (0xa, 32 x 32) at (80, 32). x: just right
// of the antenna if the box's text starts at its left edge, as the row's label does (screenshots of 2026-12-25).
constexpr uint32_t kLabelPane = 0x9;
bool g_label_on = false;
float g_label_x = 212, g_label_y = 30;
int g_label_w = 0;                 // 0: the box's own width
std::atomic<int> g_label{0};       // the netcode the label shows, 0 = not ours
std::atomic<ULONGLONG> g_label_t{0};
const wchar_t* label_text(int nc) {
  return nc == 2 ? L"(Rollback)" : nc == 3 ? L"(Delay)" : L"(Checking...)";
}
void place_label() {
  const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaManager));
  const uintptr_t layout = manager ? reinterpret_cast<Find_t>(mem::rva(kRvaFind))(manager, 0, kMatchLayout, 0) : 0;
  const uintptr_t p = layout ? pane_at(layout, kLabelPane) : 0;
  const char* name = p ? pane_name(p) : nullptr;
  if (!name || std::strcmp(name, "PG_text_03_val") != 0) {
    static bool logged = false;
    if (!logged) RB_LOG("[online] ranked match screen: netcode label's box not found (pane 0x%x is \"%s\")", kLabelPane, name ? name : "?");
    logged = true;
    return;
  }
  place(p, g_label_x, g_label_y);
  if (g_label_w > 0) at<int16_t>(p, 0xf0) = static_cast<int16_t>(g_label_w);
}
// Turns the shown label to the current netcode: from the match screen's own texture calls (`now`), else from the
// script's frequent calls at most every 100 ms.
void update_label(bool now_ = false) {
  const int shown = g_label.load(std::memory_order_relaxed);
  if (!shown) return;
  const ULONGLONG now = GetTickCount64();
  if (!now_ && now - g_label_t.load(std::memory_order_relaxed) < 100) return;
  g_label_t = now;
  const int nc = net_link::ranked_netcode();
  if (!nc) {
    g_label = 0;
    return;
  }
  if (nc == shown) return;
  g_label = nc;
  const uintptr_t manager = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaManager));
  if (!manager) return;
  const wchar_t* t = label_text(nc);
  reinterpret_cast<SetText_t>(mem::rva(kRvaSetText))(manager, 0, kMatchLayout, 0, kLabelPane, t, static_cast<int32_t>(wcslen(t)));
  RB_LOG("[online] ranked match screen: %ls", t);
}

// Also the label's updates: the match screen's countdown sets its digits' pictures once a second, while the script
// call hook_playing watches doesn't run on that screen (2026-12-25: "(Checking...)" stayed after the change to delay).
uint64_t __fastcall hook_texture(uintptr_t ctx) {
  if (g_ui_log) log_script("texture", ctx);
  // The arguments are read before the call: the script takes them off its stack in it.
  const bool picture = g_ui_log && texture_call_for(ctx, kMatchLayout, 0xa);
  const bool match_screen = g_label.load(std::memory_order_relaxed) && texture_call_for(ctx, kMatchLayout, ~0u);
  const uint64_t r = g_orig_texture(ctx);
  if (picture) dump_panes(kMatchLayout, 0, "the connection picture set");
  if (match_screen) update_label(true);
  return r;
}

// The line's script may stop before the round's end is over or the HUD is gone: hides the text then.
uint64_t __fastcall hook_playing(uintptr_t ctx) {
  const uint64_t r = g_orig_playing(ctx);
  update_label();
  if (g_shown.load(std::memory_order_relaxed) && !(mode() != Mode::kOff && in_round())) {
    g_shown = false;
    guarded_update(0, false, Mode::kOff);
  }
  return r;
}

bool hook(uintptr_t rva, void* detour, Script_t* orig) {
  void* t = reinterpret_cast<void*>(mem::rva(rva));
  return MH_CreateHook(t, detour, reinterpret_cast<void**>(orig)) == MH_OK && hooking::enable(t) == MH_OK;
}
}  // namespace

bool match_label(uint32_t layout, int32_t index, uint32_t pane, const wchar_t* text, int32_t n, const wchar_t** out,
                 int32_t* out_n) {
  if (!g_label_on || layout != kMatchLayout || index != 0 || pane != kLabelPane || !text) return false;
  if (n > 0 || text[0]) return false;  // the game's own text: left alone
  const int nc = net_link::ranked_netcode();
  if (!nc) return false;
  place_label();
  *out = label_text(nc);
  *out_n = static_cast<int32_t>(wcslen(*out));
  g_label = nc;
  g_label_t = GetTickCount64();
  RB_LOG("[online] ranked match screen: %ls", *out);
  return true;
}

void dump_layout(uint32_t layout, int32_t index, const char* why) {
  if (g_ui_log) dump_panes(layout, index, why);
}

void note_rollback(uint64_t frames) {
  const uint64_t q = GetTickCount64() / kSlotMs;
  auto& s = g_slots[q % std::size(g_slots)];
  const uint64_t old = s.load(std::memory_order_relaxed);
  const uint64_t had = old >> 8 == q ? old & 0xff : 0;
  s.store(q << 8 | std::max(had, std::min<uint64_t>(frames, 0xff)), std::memory_order_relaxed);
}

void install() {
  if (!config::get_int(L"debug", L"net_display", 1) || !build::supported()) return;
  const bool ok = build::prologue_matches(kRvaFind, kFindPro, sizeof kFindPro, "layout lookup") &&
                  build::prologue_matches(kRvaSetText, kSetTextPro, sizeof kSetTextPro, "pane text") &&
                  build::prologue_matches(kRvaSetPosition, kSetPositionPro, sizeof kSetPositionPro, "pane position") &&
                  build::prologue_matches(kRvaVisibility, kVisibilityPro, sizeof kVisibilityPro, "pane visibility") &&
                  build::prologue_matches(kRvaPlaying, kPlayingPro, sizeof kPlayingPro, "layout animation") &&
                  hook(kRvaPlaying, reinterpret_cast<void*>(&hook_playing), &g_orig_playing) &&
                  hook(kRvaVisibility, reinterpret_cast<void*>(&hook_visibility), &g_orig_visibility);
  RB_LOG("[online] network info: rollback value %s", ok ? "on" : "off: a hook FAILED");
  g_label_on = ok && config::get_int(L"debug", L"netcode_label", 1) != 0;
  g_label_x = static_cast<float>(config::get_int(L"debug", L"netcode_label_x", 212));
  g_label_y = static_cast<float>(config::get_int(L"debug", L"netcode_label_y", 30));
  g_label_w = config::get_int(L"debug", L"netcode_label_w", 0);
  if (g_label_on) RB_LOG("[online] ranked match screen: netcode label on (box at %.0f, %.0f)", g_label_x, g_label_y);
  g_ui_log = ok && config::debug() && config::get_int(L"debug", L"ui_log", 0) != 0;
  if (g_ui_log || g_label_on) {
    const bool tex = build::prologue_matches(kRvaTexture, kTexturePro, sizeof kTexturePro, "pane texture") &&
                     hook(kRvaTexture, reinterpret_cast<void*>(&hook_texture), &g_orig_texture);
    if (g_ui_log) RB_LOG("[ui] script pane visibility logged; pane textures %s", tex ? "logged" : "not logged: the hook FAILED");
    if (g_label_on && !tex) RB_LOG("[online] ranked match screen: the netcode label's updates are off (texture hook FAILED)");
  }
}
}  // namespace rb::net_display
