#include "core/stage_info.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "core/log.h"
#include "core/memory.h"

namespace rb::stage_info {
namespace {
constexpr uintptr_t kRvaAreaManager = 0x5e6a5d0;  // global: the stage area manager (static at +0x5e69db0)
constexpr uintptr_t kOffCurrentArea = 0x708;      // manager+0x708: the current area (battle heap), id at +0

// Stage area IDs seen in runs (user-named, 2026-12-28; docs/notes/16-stage-id.md). A stage with several areas has one
// ID per area. Lower levels can be picked as a starting stage too, and a fall mid-match switches to them (Lost
// Paradise -> Lost Paradise (Lower Level) seen online).
struct Name {
  uint32_t id;
  const char* name;
};
constexpr Name kNames[] = {
    {0xfb6cc144, "Forbidden Fortune"}, {0x2b627f14, "Lost Paradise"},     {0xcf8f5330, "Unforgettable"},
    {0x17a511b2, "Colosseum"},         {0x051c017c, "30th Anniversary"},  {0x3c91a512, "Road Rage"},
    {0x0d511087, "Chinese Festival"},  {0xff9c23fe, "Zero"},              {0x50a99ac9, "A.P.O."},
    {0x4e2a96cd, "The Throwdown"},     {0xf275f57a, "Miyabi"},            {0xf42ace19, "Hidden Garden"},
    {0xe58a8038, "The Muscle"},        {0xb8123b65, "Sweat"},             {0x1e5492c9, "Seaside Eden"},
    {0xaa830301, "Chamber of Potential"},
    {0xfd2199e3, "Forbidden Fortune (Lower Level)"}, {0x2d1757b3, "Lost Paradise (Lower Level)"},
    {0xd1442bcf, "Unforgettable (Lower Level)"},     {0x0f05e926, "Chinese Festival (Lower Level)"},
    {0x525e7368, "A.P.O. (Mirrored Level)"},
};

std::atomic<uint32_t> g_last{0};       // last value seen by on_frame (0 = no area now)
std::atomic<uint32_t> g_stage{0};      // last non-zero ID seen (0 = none yet this session)
std::atomic<uint64_t> g_stage_ms{0};   // GetTickCount64 when g_stage was loaded
std::atomic<uint64_t> g_gone_ms{0};    // GetTickCount64 when it unloaded (0 = still loaded)

bool safe_read(void* dst, uintptr_t src, size_t n) {
  __try {
    std::memcpy(dst, reinterpret_cast<const void*>(src), n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
}  // namespace

bool read(uint32_t& id) {
  id = 0;
  uintptr_t mgr = 0, area = 0;
  if (!safe_read(&mgr, mem::rva(kRvaAreaManager), sizeof mgr) || !mgr) return false;
  if (!safe_read(&area, mgr + kOffCurrentArea, sizeof area) || !area) return false;
  return safe_read(&id, area, sizeof id);
}

const char* name(uint32_t id) {
  for (const auto& n : kNames)
    if (n.id == id) return n.name;
  return "unknown stage or area";
}

void on_frame() {
  uint32_t id = 0;
  read(id);  // 0 when there's no area
  const uint32_t prev = g_last.load(std::memory_order_relaxed);
  if (id == prev) return;
  g_last.store(id, std::memory_order_relaxed);
  if (id) {
    g_stage.store(id, std::memory_order_relaxed);
    g_stage_ms.store(GetTickCount64(), std::memory_order_relaxed);
    g_gone_ms.store(0, std::memory_order_relaxed);
  } else {
    g_gone_ms.store(GetTickCount64(), std::memory_order_relaxed);
  }
  if (id)
    RB_LOG("[stage] stage area id 0x%08x, %s (was 0x%08x)", id, name(id), prev);
  else
    RB_LOG("[stage] stage unloaded (was 0x%08x, %s)", prev, name(prev));
}

void log_now(const char* when) {
  uint32_t id = 0;
  const bool ok = read(id);
  const uint32_t stage = g_stage.load(std::memory_order_relaxed);
  const uint64_t now = GetTickCount64();
  const uint64_t loaded_ago = now - g_stage_ms.load(std::memory_order_relaxed);
  const uint64_t gone = g_gone_ms.load(std::memory_order_relaxed);
  if (ok && id == stage)
    RB_LOG("[stage] %s: stage area id 0x%08x, %s (loaded %llu ms ago)", when, id, name(id), loaded_ago);
  else if (ok)  // changed since the last frame check
    RB_LOG("[stage] %s: stage area id 0x%08x, %s (not seen by the frame check yet)", when, id, name(id));
  else if (!stage)
    RB_LOG("[stage] %s: no stage area now (none loaded yet this session)", when);
  else if (gone)
    RB_LOG("[stage] %s: no stage area now (last: 0x%08x, %s, unloaded %llu ms ago)", when, stage, name(stage), now - gone);
  else
    RB_LOG("[stage] %s: no stage area now (last: 0x%08x, %s, loaded %llu ms ago)", when, stage, name(stage), loaded_ago);
}
}  // namespace rb::stage_info
