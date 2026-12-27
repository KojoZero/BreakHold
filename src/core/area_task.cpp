#include "core/area_task.h"

#include <windows.h>

#include <cstdio>
#include <map>
#include <mutex>
#include <string>

#include <MinHook.h>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/data_watch.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"

namespace rb::area_task {
namespace {
struct Info {
  uint64_t ms;
  bool in_step;
};
std::mutex g_m;
std::map<uintptr_t, Info> g_live;
bool g_on = true;
bool g_restore = true;
std::map<uintptr_t, uintptr_t> g_ctrl;  // area object -> its shared_ptr control block (under g_m)
// FUN_142a06730(sp_out, obj, 0, flag): makes shared_ptr<area> with a 0x18 control block in heap +0x630
// {vtbl +0x4d8c210, uses +8, weaks +0xc, obj +0x10} (called by the area maker +0x39c8640 right after the ctor).
constexpr uintptr_t kRvaMakeSp = 0x2a06730;
constexpr uint8_t kMakeSpPrologue[15] = {0x44, 0x88, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54,
                                         0x24, 0x10, 0x53, 0x48, 0x83, 0xEC, 0x50};
using MakeSp_t = void(__fastcall*)(uintptr_t*, uintptr_t, uintptr_t, uintptr_t);
MakeSp_t g_make_sp = nullptr;
void __fastcall hook_make_sp(uintptr_t* out, uintptr_t obj, uintptr_t a3, uintptr_t a4) {
  g_make_sp(out, obj, a3, a4);
  if (!out) return;
  const uintptr_t ctrl = out[1];
  bool ours;
  {
    std::lock_guard lock(g_m);
    ours = g_live.count(obj) != 0;
    if (ours) g_ctrl[obj] = ctrl;
  }
  if (!ours || !ctrl) return;
  RB_LOG("[atask] area task %llx: control block %llx (uses %u)", (unsigned long long)obj, (unsigned long long)ctrl,
         *reinterpret_cast<volatile uint32_t*>(ctrl + 8));
  if (data_watch::enabled()) {
    char label[64];
    sprintf_s(label, "uses of area %llx", (unsigned long long)obj);
    data_watch::arm(ctrl + 8, label);
  }
}
uintptr_t uses_addr(uintptr_t obj) {  // under g_m
  auto it = g_ctrl.find(obj);
  return it == g_ctrl.end() ? 0 : it->second + 8;
}

bool read_u32(uintptr_t p, uint32_t& v) {
  __try {
    v = *reinterpret_cast<volatile uint32_t*>(p);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void list(const char* when) {
  std::map<uintptr_t, Info> v;
  {
    std::lock_guard lock(g_m);
    v = g_live;
  }
  RB_LOG("[atask] %s: %zu area tasks alive", when, v.size());
  const uint64_t now = GetTickCount64();
  for (const auto& [p, i] : v) {
    uint32_t uses = 0, vt = 0;
    uintptr_t ua;
    {
      std::lock_guard lock(g_m);
      ua = uses_addr(p);
    }
    const bool ok = ua && read_u32(ua, uses) && read_u32(p, vt);
    RB_LOG("[atask]   %llx uses %s%u, made %.1f s ago %s", (unsigned long long)p, ok ? "" : "unreadable ", uses,
           (now - i.ms) / 1000.0, i.in_step ? "in a test step" : "outside a test");
  }
}

DWORD WINAPI later(void*) {
  Sleep(20000);
  list("20 s after the test stopped");
  Sleep(25000);
  list("45 s after the test stopped");
  return 0;
}
}  // namespace

void install() {
  g_on = config::get_int(L"debug", L"area_task", 1) != 0;
  g_restore = config::get_int(L"debug", L"area_uses_restore", 1) != 0;
  if (!g_on || !build::supported()) return;
  bool ok = build::prologue_matches(kRvaMakeSp, kMakeSpPrologue, sizeof(kMakeSpPrologue), "area shared_ptr maker");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaMakeSp));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_make_sp), reinterpret_cast<void**>(&g_make_sp)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  RB_LOG("[atask] area shared_ptr maker hook %s", ok ? "ok" : "FAILED");
}

void on_made(uintptr_t self) {
  if (!g_on || !self) return;
  const bool st = sync_test::in_step();
  {
    std::lock_guard lock(g_m);
    g_live[self] = {GetTickCount64(), st};
  }
  // make_shared: the control block {vtbl, uses, weaks} is 0x10 before the object (+8 of the object is its
  // load state, 21/22 then -1 when done: 2026-12-17 run).
  uint32_t w[4] = {};
  for (int i = 0; i < 4; ++i) read_u32(self - 0x10 + 4 * i, w[i]);
  const uintptr_t vt = (uintptr_t(w[1]) << 32) | w[0];
  const uintptr_t img = mem::image_base();
  RB_LOG("[atask] area task %llx made (%s): before it: vtbl %llx (%s), uses %u, weaks %u",
         (unsigned long long)self, st ? "in a test step" : "outside a test", (unsigned long long)vt,
         vt > img && vt < img + 0x9000000 ? "in the exe" : "not the exe", w[2], w[3]);

}

void on_end(uintptr_t self) {
  if (!g_on || !self) return;
  uint32_t uses = 0;
  uintptr_t ua;
  {
    std::lock_guard lock(g_m);
    ua = uses_addr(self);
    g_live.erase(self);
    g_ctrl.erase(self);
  }
  if (ua) read_u32(ua, uses);
  RB_LOG("[atask] area task %llx ends (control block uses %u)", (unsigned long long)self, uses);
  if (ua) data_watch::disarm(ua);
}

namespace {
std::map<uint64_t, std::map<uintptr_t, uint32_t>> g_snap;  // frame -> control block -> uses (under g_m)
uint64_t g_n_restored = 0, g_n_logged = 0;
}  // namespace

void on_save() {
  if (!g_on || !g_restore) return;
  const uint64_t f = ring::latest();
  std::lock_guard lock(g_m);
  auto& m = g_snap[f];
  m.clear();
  for (const auto& [obj, c] : g_ctrl) m[c] = *reinterpret_cast<volatile uint32_t*>(c + 8);
  for (auto it = g_snap.begin(); it != g_snap.end();)
    it = it->first < ring::oldest() ? g_snap.erase(it) : std::next(it);
}

void on_load() {
  if (!g_on || !g_restore) return;
  const uint64_t f = ring::loading();
  std::lock_guard lock(g_m);
  auto it = g_snap.find(f);
  if (it == g_snap.end()) return;
  for (const auto& [c, uses] : it->second) {
    bool live = false;
    for (const auto& [obj, cc] : g_ctrl) live |= cc == c;
    if (!live) continue;
    auto* p = reinterpret_cast<volatile uint32_t*>(c + 8);
    const uint32_t now = *p;
    if (now == uses) continue;
    ++g_n_restored;
    if (g_n_logged++ < 200)
      RB_LOG("[atask] load puts the use count of area control block %llx back: %u -> %u", (unsigned long long)c, now, uses);
    *p = uses;
  }
  for (auto j = g_snap.upper_bound(f); j != g_snap.end();) j = g_snap.erase(j);
}

void on_commit(uintptr_t c, uint64_t f) {
  if (!g_on || !g_restore || !c) return;
  std::lock_guard lock(g_m);
  for (auto it = g_snap.upper_bound(f); it != g_snap.end(); ++it) {
    auto u = it->second.find(c);
    if (u != it->second.end() && u->second > 0) --u->second;
  }
}

bool restores(uintptr_t c) {
  if (!g_on || !g_restore || !c) return false;
  std::lock_guard lock(g_m);
  for (const auto& [obj, cc] : g_ctrl)
    if (cc == c) return true;
  return false;
}

void on_stop() {
  if (!g_on) return;
  {
    std::lock_guard lock(g_m);
    g_snap.clear();
  }
  RB_LOG("[atask] loads put %llu area use counts back", (unsigned long long)g_n_restored);
  list("test stops");
  if (data_watch::enabled()) {
    std::map<uintptr_t, Info> v;
    {
      std::lock_guard lock(g_m);
      v = g_live;
    }
    int armed = 0;
    for (auto it = v.rbegin(); it != v.rend() && armed < 4; ++it) {
      char label[64];
      sprintf_s(label, "uses of area task %llx", (unsigned long long)it->first);
      uintptr_t ua;
      {
        std::lock_guard lock(g_m);
        ua = uses_addr(it->first);
      }
      if (ua && data_watch::arm(ua, label)) ++armed;
    }
  }
  if (HANDLE t = CreateThread(nullptr, 0, &later, nullptr, 0, nullptr)) CloseHandle(t);
}
}  // namespace rb::area_task
