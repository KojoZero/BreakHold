#include <windows.h>

#include <atomic>
#include <string>
#include <thread>

extern "C" IMAGE_DOS_HEADER __ImageBase;

#include "core/config.h"
#include "core/databp.h"
#include "core/aux_heap.h"
#include "core/crt_hold.h"
#include "core/crt_lists.h"
#include "core/orphans.h"
#include "core/jmc_off.h"
#include "hooks/rerun_skip.h"
#include "core/area_task.h"
#include "core/link_guard.h"
#include "core/draw_guard.h"
#include "core/net_display.h"
#include "core/rng_watch.h"
#include "core/setup_watch.h"
#include "core/save_watch.h"
#include "core/crt_objs.h"
#include "core/axis_map.h"
#include "core/fx_seek.h"
#include "core/fx_draw.h"
#include "core/ko_probe.h"
#include "core/res_refs.h"
#include "core/app_queue.h"
#include "core/async_req.h"
#include "core/cam_slots.h"
#include "core/coll_world.h"
#include "core/page_cow.h"
#include "core/write_watch.h"
#include "core/sync_test.h"
#include "core/net_probe.h"
#include "core/steam_probe.h"
#include "core/update_check.h"
#include "core/voice_chat.h"
#include "core/net_link.h"
#include "core/net_online.h"
#include "hooks/adapter_cache.h"
#include "hooks/net_guard.h"
#include "core/diagnostics.h"
#include "core/hooking.h"
#include "core/image_dump.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/snapshot.h"
#include "core/sound_once.h"
#include "core/watch_stream.h"
#include "core/state_dump.h"
#include "core/state_scan.h"
#include "core/threads.h"
#include "hooks/alloc_track.h"
#include "hooks/battle_input.h"
#include "hooks/frame_step.h"
#include "hooks/input_probe.h"
#include "hooks/present.h"

// Loaded either as dinput8.dll (proxy, stock install) or as an .asi by an ASI loader.
// Hooks (frame loop, input, allocator) get installed from init_thread in later phases.

namespace {

// SteamStub decrypts .text before jumping to the real entry point; we may start before that.
bool wait_for_decryption(DWORD timeout_ms) {
  for (DWORD waited = 0; waited < timeout_ms; waited += 100) {
    if (rb::dump::text_looks_decrypted()) return true;
    Sleep(100);
  }
  return false;
}

void maybe_dump_image() {
  if (!rb::config::get_int(L"debug", L"dump_image", 0)) return;

  const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
      rb::mem::image_base() + reinterpret_cast<IMAGE_DOS_HEADER*>(rb::mem::image_base())->e_lfanew);
  wchar_t name[64];
  swprintf_s(name, L"game_%08lx.dump.exe", nt->FileHeader.TimeDateStamp);
  const auto out = rb::config::data_dir() / name;

  if (std::filesystem::exists(out) && !rb::config::get_int(L"debug", L"dump_overwrite", 0)) {
    RB_LOG("[dump] %ls already exists, skipping (set dump_overwrite=1 to redo)", name);
    return;
  }
  RB_LOG("[dump] .text decrypted (max entropy %.2f), writing %ls", rb::dump::text_entropy_max(), name);
  if (!rb::dump::write_image(out)) RB_LOG("[dump] FAILED to write %ls", out.c_str());
}

bool game_has_focus() {
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

// Dev hotkeys (only in debug mode, config::debug(), while the game or our console has focus):
//   F2 = start/stop recording both fighters' per-step input, F3 = start/stop playing it back,
//   F4 = sync test on/off (save, step, load, re-step, compare; see core/sync_test.h), Shift+F4 = deep sync test
//        (depth [debug] sync_depth, default 6: N frames saved, then the first loaded and N re-run in one frame),
//   Ctrl+F4 = loopback rollback (fake latency; [debug] net_delay, net_remote),
//   F5 = same for P1's first raw input sample in the input device system (press buttons in a match),
//   Shift+F5 = 30 s write watch on both fighters' +0xa1 (axis flag),
//   F6 = freeze/unfreeze the sim, F7 = single step while frozen, Shift+F7 = 2 extra steps after the next frame (re-run test),
//   F8 = log all threads by CPU time (Shift+F8: with call stacks, for freezes), F9 = load the saved state (F11 saves),
//   F10 = state scan: which memory does a sim step write (blocks hotkeys for a few seconds),
//   F11 = save the scanned state, Shift+F11 = state dump for tools/dump_diff.py. (F12 is Steam's screenshot key: not used.)
void hotkey_loop() {
  const ULONGLONG auto_report_at = GetTickCount64() + 20'000;
  const bool dev = rb::config::debug();
  bool auto_reported = !dev;
  bool f2 = false, f3 = false, f4 = false, f5 = false, f6 = false, f7 = false, f8 = false, f9 = false, f10 = false, f11 = false;
  // Freeze watchdog: frame task 1 ran before but not for 6 s -> every thread's stack (as Shift+F8), once per freeze.
  uint64_t wd_calls = 0;
  uint64_t wd_presents = 0;
  ULONGLONG wd_since = GetTickCount64();
  int wd_dumps = 0;
  ULONGLONG mods_at = 0;
  for (;;) {
    Sleep(50);
    if (GetTickCount64() - mods_at >= 1000) {  // the crash logger's module list
      mods_at = GetTickCount64();
      rb::diag::refresh_modules();
    }
    {
      const uint64_t c = rb::frame_step::task1_calls();
      const uint64_t pc = rb::present::count();
      const ULONGLONG now = GetTickCount64();
      // Frames still presented (menus, quitting a match: task 1 doesn't run there) -> not a freeze.
      const bool presenting = pc != wd_presents;
      wd_presents = pc;
      if (c != wd_calls || (presenting && !wd_dumps)) {
        if (wd_dumps) RB_LOG("[diag] frames run again (frame task 1 after %llu ms)", now - wd_since);
        wd_calls = c;
        wd_since = now;
        wd_dumps = 0;
      } else if (c > 0 && wd_dumps < 2 && now - wd_since > (wd_dumps ? 10000u : 6000u)) {
        // Two dumps 4 s apart: threads stuck in place or still moving (CPU time, stacks).
        ++wd_dumps;
        RB_LOG("[diag] FREEZE? frame task 1 hasn't run for %llu ms (%llu calls so far): every thread's stack follows (dump %d of 2)",
               now - wd_since, (unsigned long long)c, wd_dumps);
        rb::log::set_short(false);
        rb::frame_step::log_obj_locks();
        rb::threads::log_stacks();
        rb::log::set_short(!dev);
      }
    }
    if (!auto_reported && GetTickCount64() >= auto_report_at) {
      rb::threads::log_all();
      auto_reported = true;
    }
    const bool focus = dev && (game_has_focus() || GetConsoleWindow() == GetForegroundWindow());
    const bool f2_now = focus && (GetAsyncKeyState(VK_F2) & 0x8000);
    const bool f3_now = focus && (GetAsyncKeyState(VK_F3) & 0x8000);
    // Alt+F4 closes the game: not our hotkey.
    const bool f4_now = focus && (GetAsyncKeyState(VK_F4) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000);
    const bool f5_now = focus && (GetAsyncKeyState(VK_F5) & 0x8000);
    const bool f6_now = focus && (GetAsyncKeyState(VK_F6) & 0x8000);
    const bool f7_now = focus && (GetAsyncKeyState(VK_F7) & 0x8000);
    const bool f8_now = focus && (GetAsyncKeyState(VK_F8) & 0x8000);
    const bool f9_now = focus && (GetAsyncKeyState(VK_F9) & 0x8000);
    const bool f10_now = focus && (GetAsyncKeyState(VK_F10) & 0x8000);
    const bool f11_now = focus && (GetAsyncKeyState(VK_F11) & 0x8000);
#ifdef HAVE_MINHOOK
    // Online match (core/net_probe.h): stop anything that changes the game, refuse the hotkeys that would.
    const bool online = rb::net_probe::online();
    if (online) {
      rb::sync_test::stop_all();
      if (rb::frame_step::frozen()) {
        RB_LOG("[netp] unfreezing: online match");
        rb::frame_step::set_frozen(false);
      }
    }
    if (f2_now && !f2) rb::battle_input::toggle_record();
    if (f3_now && !f3) rb::battle_input::toggle_playback();
    if (f4_now && !f4 && !rb::net_probe::refuse("F4 (sync test / loopback rollback)")) {
      // Shift+F4: deep sync test (docs/notes/08-rollback-window.md), depth from ini [debug] sync_depth (default 6).
      // Ctrl+F4: loopback rollback with fake latency (core/sync_test.h, toggle_net).
      static const int deep = rb::config::get_int(L"debug", L"sync_depth", 6);
      if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
        rb::sync_test::toggle_net();
      else
        rb::sync_test::toggle((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? deep : 1);
    }
    if (f5_now && !f5 && online) {
      rb::net_probe::refuse("F5 (traces)");
    } else if (f5_now && !f5 && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
      // Axis-alignment flag (06-stage-checklist.md, Unforgettable): fighter+0xa1, both fighters.
      const uintptr_t f1 = rb::battle_input::fighter(0), f2p = rb::battle_input::fighter(1);
      if (f1 && f2p) {
        // Own thread: the watch blocks for its whole window and F4 must keep working meanwhile.
        static std::atomic<bool> busy{false};
        if (!busy.exchange(true))
          std::thread([f1, f2p] {
            const uintptr_t addrs[2] = {f1 + 0xa1, f2p + 0xa1};
            rb::databp::watch_writes(addrs, 2, 1, "fighter+0xa1 (P1, P2)", 30'000);
            busy = false;
          }).detach();
        else
          RB_LOG("[databp] a watch is already running");
      } else {
        RB_LOG("[databp] no fighters yet");
      }
    } else if (f5_now && !f5) {
      if (const uintptr_t a = rb::input_probe::p1_raw_sample_addr())
        rb::databp::trace(a, "P1 raw sample", 3000);
      else
        RB_LOG("[databp] no raw sample for P1 (not local, or none yet)");
    }
    if (f6_now && !f6 && !rb::net_probe::refuse("F6 (freeze)")) rb::frame_step::toggle_freeze();
    if (f7_now && !f7 && !rb::net_probe::refuse("F7 (step)")) {
      if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
        rb::frame_step::request_extra(2);
      else
        rb::frame_step::request_step();
    }
    if (f10_now && !f10 && !rb::net_probe::refuse("F10 (state scan)")) rb::state_scan::run();
    if (f11_now && !f11 && !rb::net_probe::refuse("F11 (snapshot / state dump)")) {
      if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
        rb::state_dump::request();
      else
        rb::snapshot::request_save();
    }
#endif
    if (f8_now && !f8) {
      if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
        rb::threads::log_stacks();
      else
        rb::threads::log_all();
    }
    if (f9_now && !f9 && !rb::net_probe::refuse("F9 (snapshot load)")) rb::snapshot::request_load();
    f2 = f2_now;
    f3 = f3_now;
    f4 = f4_now;
    f5 = f5_now;
    f6 = f6_now;
    f7 = f7_now;
    f8 = f8_now;
    f9 = f9_now;
    f10 = f10_now;
    f11 = f11_now;
  }
}

// For bug reports from players: what ran where. The install path with the Windows user folder replaced (a game in
// C:\Users\<name>\... would put the name in the log).
void log_startup_info() {
  std::wstring dir = rb::config::module_dir().wstring();
  wchar_t prof[MAX_PATH];
  const DWORD np = GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
  if (np > 0 && np < MAX_PATH && dir.size() >= np && _wcsnicmp(dir.c_str(), prof, np) == 0)
    dir = L"%USERPROFILE%" + dir.substr(np);
  RB_LOG("[pbh_rollback] loaded from %ls", dir.c_str());
  const auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
  const uint32_t build =
      reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew)
          ->FileHeader.TimeDateStamp;
  RTL_OSVERSIONINFOW os{sizeof(os)};
  using RtlGetVersion_t = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
  if (auto f = reinterpret_cast<RtlGetVersion_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) f(&os);
  SYSTEM_INFO si{};
  GetNativeSystemInfo(&si);
  MEMORYSTATUSEX ms{sizeof(ms)};
  GlobalMemoryStatusEx(&ms);
  RB_LOG("[pbh_rollback] mod %ls (build %08x); Windows %lu.%lu.%lu; %lu logical CPUs; %.1f GB RAM", 
         rb::net_display::version(), build, os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber,
         si.dwNumberOfProcessors, static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0));
}

// Startup hang: no frame presented `limit_ms` after the mod started -> the game is ended, so a start stuck for good (the
// other PC's loader crash at ntdll+0x7abfb leaves the loader locked and the game without a window, docs/notes/00-game-build.md)
// doesn't need Task Manager. Normal starts present their first frame after ~7 s (both PCs, 2026-12-25). Off when the
// Present hook isn't in place by the end of startup (no count to go by). Only Sleep, GetTickCount64, the log's file
// writes and TerminateProcess here: none of them needs the loader's lock.
std::atomic<bool> g_init_done{false};
DWORD WINAPI startup_watchdog(LPVOID arg) {
  const ULONGLONG limit_ms = reinterpret_cast<uintptr_t>(arg);
  const ULONGLONG t0 = GetTickCount64();
  for (;;) {
    Sleep(250);
    if (rb::present::count() > 0) return 0;
    if (g_init_done.load() && !rb::present::hooked()) {
      RB_LOG("[diag] startup hang check off: the Present hook isn't in place");
      return 0;
    }
    if (GetTickCount64() - t0 >= limit_ms) break;
  }
  RB_LOG("[diag] STARTUP HANG: no frame %llu s after the mod started (startup %s): ending the game",
         limit_ms / 1000, g_init_done.load() ? "done" : "NOT done");
  // [diag] lines go to the file at once (core/log.cpp).
  TerminateProcess(GetCurrentProcess(), 0xDEAD0001);
  return 0;
}

DWORD WINAPI init_thread(LPVOID) {
  rb::log::init(rb::config::data_dir() / L"pbh_rollback.log",
                rb::config::get_int(L"general", L"console", 0) != 0 || rb::config::get_int(L"debug", L"console", 0) != 0,
                !rb::config::debug());
  rb::log::set_buffered(rb::config::get_int(L"debug", L"log_buffered", 1) != 0);
  log_startup_info();
  RB_LOG("[pbh_rollback] %s", rb::config::debug() ? "debug mode (ini [general] debug=1)" : "player mode");
  RB_LOG("[pbh_rollback] image base = 0x%llx",
         static_cast<unsigned long long>(rb::mem::image_base()));
  rb::write_watch::log_status();

#ifdef HAVE_MINHOOK
  if (rb::config::get_int(L"debug", L"diagnostics", 1)) rb::diag::install();
#endif
  // [debug] startup_hang_s: seconds without a first frame before the game is ended (default 30; 0 = off).
  if (const int s = rb::config::get_int(L"debug", L"startup_hang_s", 30); s > 0) {
    if (HANDLE h = CreateThread(nullptr, 0, startup_watchdog, reinterpret_cast<LPVOID>(static_cast<uintptr_t>(s) * 1000), 0,
                                nullptr))
      CloseHandle(h);
    RB_LOG("[diag] startup hang check: the game is ended if no frame is shown %d s after this", s);
  }

  if (!wait_for_decryption(60'000)) {
    RB_LOG("[pbh_rollback] .text still looks encrypted after 60 s (max entropy %.2f); not hooking the game",
           rb::dump::text_entropy_max());
    return 0;
  }
  Sleep(2000);  // let any stub post-processing (and early runtime init) settle
  RB_LOG("[pbh_rollback] .text decrypted (max entropy %.2f)", rb::dump::text_entropy_max());

  maybe_dump_image();

#ifdef HAVE_MINHOOK
  if (rb::config::get_int(L"debug", L"diagnostics", 1)) rb::diag::install_exe_hooks();
  // One thread freeze for all of these instead of one per hook (core/hooking.h).
  // "[diag] startup:" lines are written to the file at once, so a start that stops shows the step it was in.
  RB_LOG("[diag] startup: queuing the hooks (dummy swapchain first)");
  rb::hooking::begin_batch();
  if (rb::config::get_int(L"debug", L"present_hook", 1)) rb::present::install();
  if (rb::config::get_int(L"debug", L"frame_step_hook", 1)) rb::frame_step::install();
  if (rb::config::get_int(L"debug", L"battle_input_hook", 1)) rb::battle_input::install();
  if (rb::config::get_int(L"debug", L"res_refs", 1)) rb::res_refs::install();
  if (rb::config::get_int(L"debug", L"app_queue", 1)) rb::app_queue::install();
  if (rb::config::get_int(L"debug", L"async_req", 1)) rb::async_req::install();
  rb::cam_slots::install();
  rb::coll_world::install();
  if (rb::config::get_int(L"debug", L"axis_map", 1)) rb::axis_map::install();
  if (rb::config::get_int(L"debug", L"fx_seek", 1)) rb::fx_seek::install();
  if (rb::config::get_int(L"debug", L"fx_draw", 1)) rb::fx_draw::install();
  if (rb::config::debug()) rb::ko_probe::install();
  if (rb::config::get_int(L"debug", L"page_cow", 1)) rb::page_cow::install();
  rb::hooking::end_batch();
  // A second batch for the allocator and other hooks: enabled one by one they paused every thread ~40 times in a
  // row at ~4.3 s, and both loader crashes on the other PC (ntdll+0x7abfb, 2026-12-25) came right then. The network
  // hooks stay outside: their worker threads enable hooks of their own, which a batch could leave queued.
  rb::hooking::begin_batch();
  RB_LOG("[diag] startup: allocator hooks");
  if (rb::config::get_int(L"debug", L"alloc_track", 1) && rb::alloc_track::install() &&
      rb::aux_heap::install(rb::config::get_int(L"debug", L"aux_heap", 0) != 0) &&
      rb::config::get_int(L"debug", L"crt_hold", 1))
    rb::crt_hold::install();  // held CRT frees follow aux_heap's save / load
  RB_LOG("[diag] startup: other hooks");
  if (rb::config::get_int(L"debug", L"crt_lists", 1)) rb::crt_lists::install();
  rb::orphans::install();
  rb::jmc_off::install();
  rb::rerun_skip::install();
  rb::area_task::install();
  rb::crt_objs::install();
  rb::link_guard::install();
  rb::draw_guard::install();
  rb::sound_once::install();
  rb::watch_stream::install();
  rb::rng_watch::install();
  if (rb::config::debug()) {  // these only log
    rb::setup_watch::install();
    rb::save_watch::install();
  }
  rb::hooking::end_batch();
  RB_LOG("[diag] startup: network and Steam hooks");
  rb::net_probe::install();
  rb::net_guard::install();
  rb::adapter_cache::install();
  rb::steam_probe::install();
  rb::net_link::install();
  rb::net_online::install();
  rb::net_display::install();
  rb::voice_chat::install();
  rb::update_check::install();
  rb::diag::refresh_modules();
  RB_LOG("[diag] startup: done");
#endif
  // TODO(phase 2): hook the per-player input read.

  rb::log::set_short(!rb::config::debug());  // the startup lines above always go to the file
  g_init_done = true;
  hotkey_loop();
  return 0;
}
}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(module);
    rb::config::init(module);  // just GetModuleFileName, safe under the loader lock
    // The one exception to "no work under the loader lock" (CLAUDE.md): redirect the exe's VirtualAlloc
    // import so the heap arena, allocated during startup before init_thread can run, gets write tracking.
    // It only parses the import directory and writes one pointer.
    // Always on (reading the ini here would be more work under the lock); [debug] cow_watch=0 stops its use.
    rb::write_watch::patch_iat_early();
    // Never do real work under the loader lock.
    if (HANDLE h = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr)) CloseHandle(h);
  } else if (reason == DLL_PROCESS_DETACH) {
    RB_LOG("[pbh_rollback] process detach (%s)", reserved ? "process exiting" : "FreeLibrary");
    rb::log::shutdown();
  }
  return TRUE;
}
