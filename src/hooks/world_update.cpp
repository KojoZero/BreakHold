#include "hooks/world_update.h"

#include <MinHook.h>

#include "core/hooking.h"

#include <atomic>
#include <cstdint>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::world_update {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
constexpr uintptr_t kRvaWorldUpdate = 0x2836300;
constexpr uint8_t kWorldUpdatePrologue[24] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
                                              0x41, 0x56, 0x41, 0x57, 0x48, 0x8B, 0xEC, 0x48,
                                              0x83, 0xEC, 0x70, 0x48, 0xC7, 0x45, 0xB0, 0xFE};

// The step's second half: FUN_142835f70 (scene update), run by the second app task
// +0x3737d30 -> +0x37358b0. It drains the world's deferred-callback queue (+0xce8) and runs stage
// logic (hazards, cutscenes); docs/notes/05-state.md "Two frame tasks".
constexpr uintptr_t kRvaSceneUpdate = 0x2835f70;
constexpr uint8_t kSceneUpdatePrologue[24] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
                                              0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24,
                                              0xD9, 0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};

thread_local int t_depth = 0;
std::atomic<int> g_running{0};
std::atomic<uint64_t> g_world_calls{0}, g_scene_calls{0};
bool g_installed = false;

using WorldUpdate_t = void(__fastcall*)(void*, void*);
WorldUpdate_t g_orig = nullptr;
void __fastcall hook(void* a, void* b) {
  ++g_world_calls;
  ++t_depth;
  ++g_running;
  g_orig(a, b);
  --g_running;
  --t_depth;
}

WorldUpdate_t g_orig_scene = nullptr;
void __fastcall hook_scene(void* a, void* b) {
  ++g_scene_calls;
  ++t_depth;
  ++g_running;
  g_orig_scene(a, b);
  --g_running;
  --t_depth;
}
}  // namespace

bool install() {
  if (g_installed) return true;
  if (!build::supported() ||
      !build::prologue_matches(kRvaWorldUpdate, kWorldUpdatePrologue, sizeof(kWorldUpdatePrologue), "world update"))
    return false;
  void* target = reinterpret_cast<void*>(mem::rva(kRvaWorldUpdate));
  g_installed = MH_CreateHook(target, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                rb::hooking::enable(target) == MH_OK;
  if (g_installed &&
      build::prologue_matches(kRvaSceneUpdate, kSceneUpdatePrologue, sizeof(kSceneUpdatePrologue), "scene update")) {
    void* scene = reinterpret_cast<void*>(mem::rva(kRvaSceneUpdate));
    g_installed = MH_CreateHook(scene, reinterpret_cast<void*>(&hook_scene), reinterpret_cast<void**>(&g_orig_scene)) ==
                      MH_OK &&
                  rb::hooking::enable(scene) == MH_OK;
  } else {
    g_installed = false;
  }
  RB_LOG("[world] world update hook %s", g_installed ? "ok" : "FAILED");
  return g_installed;
}

bool in_world() { return t_depth > 0; }
uint64_t world_calls() { return g_world_calls.load(); }
uint64_t scene_calls() { return g_scene_calls.load(); }
bool any_in_world() { return g_running.load(std::memory_order_relaxed) > 0; }
}  // namespace rb::world_update
