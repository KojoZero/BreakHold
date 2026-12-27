#include "hooks/input_probe.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

#include "core/log.h"
#include "core/memory.h"

namespace rb::input_probe {
namespace {
// Build 0x6b064024 (checked by frame_step before anything here can run).
constexpr uintptr_t kRvaPadManager = 0x5e0f690;  // global: pad manager pointer
constexpr uintptr_t kOffBattleMap = 0x5c;        // uint8[2]: battle player 1/2 -> device index (0xff = none)
constexpr uintptr_t kOffDeviceStates = 0x6c;     // device state array
constexpr uintptr_t kDeviceStateSize = 0x28;
constexpr unsigned kMaxDevices = 8;
constexpr uintptr_t kRvaInputSystem = 0x5e1ea68;  // global: input device system pointer
constexpr uintptr_t kOffLocalDevices = 0x8;       // {device*, ?}[4], stride 0x10
constexpr uintptr_t kOffSamplesBegin = 0x8;       // device: raw sample vector begin
constexpr uintptr_t kOffSamplesEnd = 0x10;        //         ... end (samples are 0x28 bytes)

uint8_t g_last[2][kDeviceStateSize] = {};
uint8_t g_last_dev[2] = {0xff, 0xff};

uintptr_t pad_manager() { return *reinterpret_cast<uintptr_t*>(mem::rva(kRvaPadManager)); }

uintptr_t device_state(uintptr_t pad, uint8_t dev) {
  return dev < kMaxDevices ? pad + kOffDeviceStates + dev * kDeviceStateSize : 0;
}
}  // namespace

void sample() {
  const uintptr_t pad = pad_manager();
  if (!pad) return;
  for (int p = 0; p < 2; ++p) {
    const uint8_t dev = *reinterpret_cast<uint8_t*>(pad + kOffBattleMap + p);
    if (dev != g_last_dev[p]) {
      RB_LOG("[input] P%d -> device %d", p + 1, dev == 0xff ? -1 : dev);
      g_last_dev[p] = dev;
    }
    const uintptr_t st = device_state(pad, dev);
    if (!st) continue;
    const auto* cur = reinterpret_cast<const uint8_t*>(st);
    if (std::memcmp(cur, g_last[p], kDeviceStateSize) == 0) continue;
    std::memcpy(g_last[p], cur, kDeviceStateSize);

    char hex[kDeviceStateSize * 3 + 1];
    for (unsigned i = 0; i < kDeviceStateSize; ++i) sprintf_s(hex + i * 3, 4, "%02x ", cur[i]);
    uint32_t press, oneshot;
    std::memcpy(&press, cur, 4);
    std::memcpy(&oneshot, cur + 4, 4);
    RB_LOG("[input] P%d dev %u press %08x oneshot %08x | %s", p + 1, dev, press, oneshot, hex);
  }
}

uintptr_t p1_raw_sample_addr() {
  const uintptr_t pad = pad_manager();
  const uintptr_t sys = *reinterpret_cast<uintptr_t*>(mem::rva(kRvaInputSystem));
  if (!pad || !sys) return 0;
  const uint8_t dev = *reinterpret_cast<uint8_t*>(pad + kOffBattleMap);
  if (dev >= 4) return 0;
  const uintptr_t device = *reinterpret_cast<uintptr_t*>(sys + kOffLocalDevices + dev * 0x10);
  if (!device) return 0;
  const uintptr_t begin = *reinterpret_cast<uintptr_t*>(device + kOffSamplesBegin);
  const uintptr_t end = *reinterpret_cast<uintptr_t*>(device + kOffSamplesEnd);
  RB_LOG("[input] P1 dev %u device object 0x%llx, %llu raw samples", dev, static_cast<unsigned long long>(device),
         static_cast<unsigned long long>((end - begin) / 0x28));
  return begin != end ? begin : 0;
}

uintptr_t p1_press_addr() {
  const uintptr_t pad = pad_manager();
  return pad ? device_state(pad, *reinterpret_cast<uint8_t*>(pad + kOffBattleMap)) : 0;
}
}  // namespace rb::input_probe
