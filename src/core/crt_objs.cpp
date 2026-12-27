#include "core/crt_objs.h"

#include <windows.h>

#include <MinHook.h>

#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"

namespace rb::crt_objs {
namespace {
constexpr uintptr_t kRvaMake = 0x2be51b0;
constexpr uint8_t kMakePrologue[15] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x56,
                                       0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x70};
constexpr uintptr_t kVtblRva = 0x4d92490;
constexpr size_t kFrom = 0x20, kTo = 0x60;  // container headers in the block
using Bytes = std::array<uint8_t, kTo - kFrom>;
using Make_t = uintptr_t*(__fastcall*)(uintptr_t*, uintptr_t*);
Make_t g_make = nullptr;
bool g_on = false;
std::mutex g_m;
std::set<uintptr_t> g_blocks;                  // control blocks seen (under g_m)
std::map<uintptr_t, Bytes> g_saved[ring::kSlots];  // per slot: block -> headers
uint64_t g_saves = 0, g_restores = 0, g_changed = 0, g_logged = 0, g_dead = 0;

bool read_mem(uintptr_t p, void* out, size_t n) {
  __try {
    memcpy(out, reinterpret_cast<const void*>(p), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
// Still our object: vtable in place and used.
bool alive(uintptr_t b) {
  uintptr_t vt = 0;
  uint32_t uses = 0;
  return read_mem(b, &vt, 8) && read_mem(b + 8, &uses, 4) && vt == mem::rva(kVtblRva) && uses > 0 && uses < 0x10000;
}

uintptr_t* __fastcall hook_make(uintptr_t* out, uintptr_t* a2) {
  uintptr_t* r = g_make(out, a2);
  if (out && out[1]) {
    std::lock_guard lock(g_m);
    if (g_blocks.insert(out[1]).second && g_logged++ < 50)
      RB_LOG("[crtobj] round-reset object %llx (control block %llx)", (unsigned long long)out[0], (unsigned long long)out[1]);
  }
  return r;
}
}  // namespace

void install() {
  g_on = config::get_int(L"debug", L"crt_objs", 1) != 0;
  if (!g_on || !build::supported()) return;
  bool ok = build::prologue_matches(kRvaMake, kMakePrologue, sizeof(kMakePrologue), "round-reset object maker");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRvaMake));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook_make), reinterpret_cast<void**>(&g_make)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  g_on = ok;
  RB_LOG("[crtobj] round-reset object maker hook %s", ok ? "ok" : "FAILED");
}

void save() {
  if (!g_on) return;
  const size_t slot = ring::save_slot();
  std::lock_guard lock(g_m);
  auto& m = g_saved[slot];
  m.clear();
  for (auto it = g_blocks.begin(); it != g_blocks.end();) {
    if (!alive(*it)) {  // destroyed (its block may be reused): forget it
      ++g_dead;
      it = g_blocks.erase(it);
      continue;
    }
    Bytes b;
    memcpy(b.data(), reinterpret_cast<const void*>(*it + kFrom), b.size());
    m[*it] = b;
    ++it;
  }
  ++g_saves;
}

void load() {
  if (!g_on) return;
  const size_t slot = ring::load_slot();
  std::lock_guard lock(g_m);
  for (const auto& [blk, b] : g_saved[slot]) {
    if (!g_blocks.count(blk) || !alive(blk)) continue;
    auto* p = reinterpret_cast<uint8_t*>(blk + kFrom);
    ++g_restores;
    if (memcmp(p, b.data(), b.size()) == 0) continue;
    ++g_changed;
    if (g_logged++ < 200) RB_LOG("[crtobj] load puts the containers of round-reset object block %llx back", (unsigned long long)blk);
    memcpy(p, b.data(), b.size());
  }
}

void close() {
  std::lock_guard lock(g_m);
  for (auto& m : g_saved) m.clear();
}

void log_stats() {
  if (!g_on) return;
  std::lock_guard lock(g_m);
  RB_LOG("[crtobj] %zu round-reset objects tracked, %llu saves, %llu restores (%llu changed), %llu found dead",
         g_blocks.size(), (unsigned long long)g_saves, (unsigned long long)g_restores, (unsigned long long)g_changed,
         (unsigned long long)g_dead);
}
}  // namespace rb::crt_objs
