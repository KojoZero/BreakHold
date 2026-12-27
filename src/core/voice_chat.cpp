#include "core/voice_chat.h"

#include <windows.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/net_display.h"
#include "core/steam_probe.h"
#include "core/update_check.h"

namespace rb::voice_chat {
namespace {
constexpr uintptr_t kRvaPadManager = 0x5e0f690;  // pad manager pointer (docs/notes/04-input.md)
constexpr uintptr_t kOffUiDevice = 0x54;         // u8: the device operating the UI, 0xff = none
constexpr uintptr_t kOffDeviceStates = 0x6c;     // per device 0x28 bytes, held buttons (XInput wButtons) at +0
constexpr uintptr_t kDeviceStateSize = 0x28;
constexpr uint32_t kLb = 0x0100;                 // XINPUT_GAMEPAD_LEFT_SHOULDER: voice chat
constexpr uint32_t kRb = 0x0200;                 // XINPUT_GAMEPAD_RIGHT_SHOULDER: the microphone

constexpr uintptr_t kRvaSetText = 0x21d7270;  // (manager, unused, u32 layout, s32 index, u32 pane, wchar_t*, s32 length)
constexpr uint8_t kSetTextPro[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x49, 0x63, 0xF9};

using SetText_t = void(__fastcall*)(uintptr_t, uint32_t, uint32_t, int32_t, uint32_t, const wchar_t*, int32_t);
SetText_t g_set_text = nullptr;
std::atomic<bool> g_on{false};

// ---- the controls list at the bottom of the room's lobby ----
// Layout 0xf121f112 pane 0x4 "font_caption" (parent "caption"): one text with the button icons as tags, e.g.
// "^10~START~ Text Chat  ^10~R2~ Change Chat Window  ^10~SQUARE~ Menu ... ^10~CANCEL~ Leave" (run 2026-12-23).
// In a room's lobby (the list has the text chat entry, ~START~), after its first entry: "^10~L1~ Disable Voice Chat" and
// "^10~R1~ Enable Mic" / "Disable Mic"; with voice chat off only "^10~L1~ Enable Voice Chat" (the mic can't be turned on).
// In the game's text language.
constexpr uint32_t kCaptionLayout = 0xf121f112, kCaptionPane = 0x4;
std::mutex g_mu;
std::wstring g_caption;    // the game's last text for the list in a room's lobby, empty if it isn't one
uintptr_t g_manager = 0;

// The same list on the home menu (run 2026-12-24, demo build): "^10~SQUARE~ Open WARDROBE ^10~R3~ Show Update Info
// ^10~L1~ Reconnect  ^10~R1~ Change Results Display  ^10~START~ Tutorial  ^10~DECIDE~ Confirm  ^10~CANCEL~ Quit",
// recognized by its R3, L1 and R1 entries outside a lobby (a lobby's list has no L1 / R1 of its own). The update check's
// result goes first (at the end it wasn't seen, run 2026-12-25: past the list's width?) (update_check): "Rollback Mod is up to date" (green), "Rollback Mod needs an update" (yellow) or,
// when the check failed, "Rollback Mod can't find update" (red; RED is one of the game's colour tags, with DEFAULT,
// BLACK, YELLOW, GREEN, MAGENTA, BLUE, WHITE, CYAN: wide strings at +0x4d2e290 of the image). Nothing until it's known.
bool g_update_on = false;
// [debug] ui_log=1 (debug mode only): each text a pane gets, once per layout / index / pane / text (docs/notes/11-network-info.md:
// finding the ranked match screen's connection quality, 2026-12-25).
bool g_text_log = false;
void log_text(uint32_t layout, int32_t index, uint32_t pane, const wchar_t* text, int32_t n) {
  static std::mutex m;
  static std::unordered_set<uint64_t> seen;
  const size_t len = n > 0 ? static_cast<size_t>(n) : wcslen(text);
  uint64_t h = 1469598103934665603ull;
  const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
  mix(layout), mix(static_cast<uint32_t>(index)), mix(pane);
  for (size_t i = 0; i < len; ++i) mix(text[i]);
  {
    std::lock_guard lock(m);
    if (seen.size() >= 4000 || !seen.insert(h).second) return;
  }
  char out[512];
  const int k = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(std::min<size_t>(len, 160)), out, sizeof out - 1, nullptr, nullptr);
  out[k > 0 ? k : 0] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n' || *c == '\r') *c = '|';
  RB_LOG("[ui] text layout %08x/%d pane 0x%x (%zu chars): %s", layout, index, pane, len, out);
  // A prompt with confirm and cancel (the ranked match screens: "Battle / Refuse", "Fight / Search Again / Back").
  const std::wstring_view t(text, len);
  if (t.find(L"~DECIDE~") != t.npos && t.find(L"~CANCEL~") != t.npos) net_display::dump_layout(layout, index, "a confirm / cancel prompt");
}
std::wstring g_home;  // the game's last text for the home menu's list, empty if it isn't shown
int g_home_state = 0;  // update_check::state() that g_home was last shown with
bool home_list(const std::wstring& t) {
  return t.find(L"~R3~") != std::wstring::npos && t.find(L"~L1~") != std::wstring::npos &&
         t.find(L"~R1~") != std::wstring::npos && !steam_probe::room_lobby() && !steam_probe::match_lobby();
}
std::wstring with_update(const std::wstring& t, int state) {
  const wchar_t* notice = state == 1   ? L"^00~GREEN~Rollback Mod is up to date^00~DEFAULT~  "
                          : state == 2 ? L"^00~YELLOW~Rollback Mod needs an update^00~DEFAULT~  "
                          : state == 3 ? L"^00~RED~Rollback Mod can't find update^00~DEFAULT~  "
                                       : L"";  // not known yet: added once it is
  return notice + t;
}

// The game's text language: the menu language option, a hash at [+0x81a89b0] +0x17ec8 (script natives
// mode::option::get / set_menu_language_hash, +0x37b0c00 / +0x37afa70). Its hashes, by language number, from
// data::get_system_language_hash (+0x222b810, a table indexed by the startup language at app +0xf4, set from Steam's
// language by +0x36fe3c0): japanese 0, english 1, french 2, german 3, italian 4, spanish 5, russian 6, traditional
// chinese 7, simplified chinese 8, korean 9. An unknown hash falls back to the startup language, then to English.
constexpr uintptr_t kRvaOptions = 0x81a89b0;
constexpr uint32_t kLanguageHash[10] = {0x6eeaefc2, 0x8ddfa68d, 0x9e24200d, 0x105554b8, 0x6c35830e,
                                        0x10f112ab, 0xaff17136, 0x1c084f8d, 0xf3972fb5, 0x6f86adb5};
constexpr uintptr_t kRvaApp = 0x5dad680;
// By language number: enable voice chat, disable voice chat, enable mic, disable mic.
constexpr const wchar_t* kLabels[10][4] = {
    {L"\u30DC\u30A4\u30B9\u30C1\u30E3\u30C3\u30C8ON", L"\u30DC\u30A4\u30B9\u30C1\u30E3\u30C3\u30C8OFF", L"\u30DE\u30A4\u30AFON", L"\u30DE\u30A4\u30AFOFF"},  // 0 Japanese
    {L"Enable Voice Chat", L"Disable Voice Chat", L"Enable Mic", L"Disable Mic"},  // 1 English
    {L"Activer le chat vocal", L"D\u00E9sactiver le chat vocal", L"Activer le micro", L"D\u00E9sactiver le micro"},  // 2 French
    {L"Voice-Chat aktivieren", L"Voice-Chat deaktivieren", L"Mikrofon aktivieren", L"Mikrofon deaktivieren"},  // 3 German
    {L"Attiva chat vocale", L"Disattiva chat vocale", L"Attiva microfono", L"Disattiva microfono"},  // 4 Italian
    {L"Activar chat de voz", L"Desactivar chat de voz", L"Activar micr\u00F3fono", L"Desactivar micr\u00F3fono"},  // 5 Spanish (also Latin American)
    {L"\u0412\u043A\u043B\u044E\u0447\u0438\u0442\u044C \u0433\u043E\u043B\u043E\u0441\u043E\u0432\u043E\u0439 \u0447\u0430\u0442", L"\u041E\u0442\u043A\u043B\u044E\u0447\u0438\u0442\u044C \u0433\u043E\u043B\u043E\u0441\u043E\u0432\u043E\u0439 \u0447\u0430\u0442", L"\u0412\u043A\u043B\u044E\u0447\u0438\u0442\u044C \u043C\u0438\u043A\u0440\u043E\u0444\u043E\u043D", L"\u041E\u0442\u043A\u043B\u044E\u0447\u0438\u0442\u044C \u043C\u0438\u043A\u0440\u043E\u0444\u043E\u043D"},  // 6 Russian
    {L"\u958B\u555F\u8A9E\u97F3\u804A\u5929", L"\u95DC\u9589\u8A9E\u97F3\u804A\u5929", L"\u958B\u555F\u9EA5\u514B\u98A8", L"\u95DC\u9589\u9EA5\u514B\u98A8"},  // 7 Traditional Chinese
    {L"\u5F00\u542F\u8BED\u97F3\u804A\u5929", L"\u5173\u95ED\u8BED\u97F3\u804A\u5929", L"\u5F00\u542F\u9EA6\u514B\u98CE", L"\u5173\u95ED\u9EA6\u514B\u98CE"},  // 8 Simplified Chinese
    {L"\uC74C\uC131 \uCC44\uD305 \uCF1C\uAE30", L"\uC74C\uC131 \uCC44\uD305 \uB044\uAE30", L"\uB9C8\uC774\uD06C \uCF1C\uAE30", L"\uB9C8\uC774\uD06C \uB044\uAE30"},  // 9 Korean
};
int language() {
  if (const uintptr_t options = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaOptions))) {
    const uint32_t hash = *reinterpret_cast<const uint32_t*>(options + 0x17ec8);
    for (int i = 0; i < 10; ++i)
      if (kLanguageHash[i] == hash) return i;
  }
  const uintptr_t app = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaApp));
  const uint32_t id = app ? *reinterpret_cast<const uint32_t*>(app + 0xf4) : 1;
  return id < 10 ? static_cast<int>(id) : 1;
}

// The new entries go after the list's first one, with the separator the game puts before its second entry.
std::wstring with_voice(const std::wstring& text) {
  const wchar_t* const* l = kLabels[language()];
  const size_t tag = text.find(L"^10~", 1);
  size_t at = tag == std::wstring::npos ? text.size() : tag;
  while (at > 0 && (text[at - 1] == L' ' || text[at - 1] == L'\x3000')) --at;
  std::wstring sep = tag == std::wstring::npos ? std::wstring() : text.substr(at, tag - at);
  if (sep.empty()) sep = L"  ";
  std::wstring entry = sep + L"^10~L1~ " + (steam_probe::voice_chat_on() ? l[1] : l[0]);
  if (steam_probe::voice_chat_on()) entry += sep + L"^10~R1~ " + (steam_probe::mic_on() ? l[3] : l[2]);
  return text.substr(0, at) + entry + text.substr(at);
}
bool lobby_screen() {
  const uint64_t lobby = steam_probe::room_lobby();
  return lobby && !steam_probe::room_opponent(lobby).matched;
}

void __fastcall hook_set_text(uintptr_t manager, uint32_t unused, uint32_t layout, int32_t index, uint32_t pane,
                              const wchar_t* text, int32_t n) {
  if (g_text_log && text) log_text(layout, index, pane, text, n);
  {
    const wchar_t* label = nullptr;
    int32_t label_n = 0;
    if (net_display::match_label(layout, index, pane, text, n, &label, &label_n)) {
      g_set_text(manager, unused, layout, index, pane, label, label_n);
      return;
    }
  }
  if (layout == kCaptionLayout && pane == kCaptionPane && index == 0 && text) {
    std::wstring t = n > 0 ? std::wstring(text, n) : std::wstring(text);
    if (g_update_on && home_list(t)) {
      const int state = update_check::state();
      const std::wstring out = with_update(t, state);
      static int logged = -1;
      if (logged != state) RB_LOG("[update] home menu's controls list (%zu chars): update state %d shown", t.size(), state);
      logged = state;
      {
        std::lock_guard lock(g_mu);
        g_caption.clear();
        g_home = std::move(t);
        g_home_state = state;
        g_manager = manager;
      }
      g_set_text(manager, unused, layout, index, pane, out.c_str(), static_cast<int32_t>(out.size()));
      return;
    }
    if (g_on.load(std::memory_order_relaxed) && t.find(L"~START~") != std::wstring::npos && lobby_screen()) {
      const std::wstring out = with_voice(t);
      {
        std::lock_guard lock(g_mu);
        g_home.clear();
        g_caption = std::move(t);
        g_manager = manager;
      }
      static bool logged = false;
      if (!logged) {
        const uintptr_t options = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaOptions));
        RB_LOG("[voice] room controls list: LB / RB entries added (language %d; menu language hash %08x)", language(),
               options ? *reinterpret_cast<const uint32_t*>(options + 0x17ec8) : 0u);
      }
      logged = true;
      g_set_text(manager, unused, layout, index, pane, out.c_str(), static_cast<int32_t>(out.size()));
      return;
    }
    std::lock_guard lock(g_mu);
    g_caption.clear();
    g_home.clear();
  }
  g_set_text(manager, unused, layout, index, pane, text, n);
}

// After RB: the list again with the new state (the game's own text, as last set).
void refresh() {
  std::wstring t;
  uintptr_t manager;
  {
    std::lock_guard lock(g_mu);
    t = g_caption;
    manager = g_manager;
  }
  if (t.empty() || !g_set_text) return;
  const std::wstring out = with_voice(t);
  g_set_text(manager, 0, kCaptionLayout, 0, kCaptionPane, out.c_str(), static_cast<int32_t>(out.size()));
}

// ---- RB ----
uint32_t g_prev = 0;

uint32_t ui_buttons() {
  __try {
    const uintptr_t pad = *reinterpret_cast<const uintptr_t*>(mem::rva(kRvaPadManager));
    if (!pad) return 0;
    const uint8_t dev = *reinterpret_cast<const uint8_t*>(pad + kOffUiDevice);
    if (dev >= 8) return 0;
    return *reinterpret_cast<const uint32_t*>(pad + kOffDeviceStates + dev * kDeviceStateSize);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
}
}  // namespace

void tick() {
  if (g_update_on) {  // the check's answer came while the home menu's list is shown: show it now
    const int state = update_check::state();
    std::wstring t;
    uintptr_t manager = 0;
    {
      std::lock_guard lock(g_mu);
      if (!g_home.empty() && state != g_home_state) {
        t = g_home;
        manager = g_manager;
        g_home_state = state;
      }
    }
    if (!t.empty()) {
      const std::wstring out = with_update(t, state);
      g_set_text(manager, 0, kCaptionLayout, 0, kCaptionPane, out.c_str(), static_cast<int32_t>(out.size()));
    }
  }
  if (!g_on.load(std::memory_order_relaxed) || !steam_probe::voice_ready()) return;
  const uint32_t buttons = ui_buttons();
  const uint32_t pressed = buttons & ~g_prev & (kLb | kRb);
  g_prev = buttons;
  if (!pressed) return;
  {
    std::lock_guard lock(g_mu);
    if (g_caption.empty()) return;  // the lobby's controls list isn't the one shown (a menu, the chat window, a match)
  }
  if (!lobby_screen()) return;
  if (pressed & kLb) {
    const bool on = !steam_probe::voice_chat_on();
    if (!on) steam_probe::set_mic(false, "voice chat turned off");  // stays off when voice chat comes back
    steam_probe::set_voice_chat(on, "LB in a room");
  }
  if ((pressed & kRb) && steam_probe::voice_chat_on()) steam_probe::set_mic(!steam_probe::mic_on(), "RB in a room");
  refresh();
}

void install() {
  if (!build::supported()) return;
  const bool voice = config::get_int(L"debug", L"voice_mute", 1) && config::get_int(L"debug", L"steam_probe", 1);
  g_update_on = config::get_int(L"debug", L"update_check", 1) != 0;
  g_text_log = config::debug() && config::get_int(L"debug", L"ui_log", 0) != 0;
  const bool label = config::get_int(L"debug", L"net_display", 1) && config::get_int(L"debug", L"netcode_label", 1);  // net_display
  if (!voice && !g_update_on && !g_text_log && !label) return;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaSetText));
  const bool ok = build::prologue_matches(kRvaSetText, kSetTextPro, sizeof kSetTextPro, "pane text") &&
                  MH_CreateHook(t, reinterpret_cast<void*>(&hook_set_text), reinterpret_cast<void**>(&g_set_text)) == MH_OK &&
                  hooking::enable(t) == MH_OK;
  g_on = voice && ok;
  if (!ok) g_update_on = false;
  if (voice)
    RB_LOG("[voice] room: LB voice chat (on), RB microphone (off in each lobby); in the room's controls list %s", ok ? "on" : "off: a hook FAILED");
  if (g_update_on) RB_LOG("[update] the result goes in the home menu's controls list");
  if (g_text_log) RB_LOG("[ui] pane texts logged (once each): %s", ok ? "on" : "off: the hook FAILED");
}
}  // namespace rb::voice_chat
