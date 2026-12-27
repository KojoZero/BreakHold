#include "hooks/adapter_cache.h"

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>

#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/perf.h"

namespace rb::adapter_cache {
namespace {
constexpr uintptr_t kRvaQuery = 0x37126d0;
constexpr uint8_t kPrologue[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7, 0x44, 0x24, 0x38, 0xFE,
                                 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x60, 0x33, 0xFF, 0x48, 0x8D};
constexpr ULONGLONG kRefreshMs = 5000;

// 0 = wired (or neither), 1 = Wi-Fi only, 0xff = the query failed. Callers store one byte.
using Query_t = uint64_t(__fastcall*)();
Query_t g_orig = nullptr;
constexpr uint32_t kNone = UINT32_MAX;
std::atomic<uint32_t> g_value{kNone};
std::atomic<ULONGLONG> g_next{0};
std::atomic<bool> g_busy{false};

// The game's own rules (decompiled): adapters that are up, counted as Ethernet or Wi-Fi.
uint32_t query() {
  constexpr ULONG kFlags =
      GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  std::vector<uint8_t> buf(32 * 1024);
  ULONG size = static_cast<ULONG>(buf.size());
  ULONG rc = ERROR_BUFFER_OVERFLOW;
  for (int i = 0; i < 3 && rc == ERROR_BUFFER_OVERFLOW; ++i) {
    if (size > buf.size()) buf.resize(size);
    size = static_cast<ULONG>(buf.size());
    rc = GetAdaptersAddresses(AF_UNSPEC, kFlags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
  }
  if (rc != NO_ERROR) return 0xff;
  int wired = 0, wifi = 0;
  for (auto* a = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp) continue;
    if (a->IfType == IF_TYPE_ETHERNET_CSMACD) ++wired;
    if (a->IfType == IF_TYPE_IEEE80211) ++wifi;
  }
  return wired < 1 && wifi > 0 ? 1 : 0;
}

void CALLBACK refresh(PTP_CALLBACK_INSTANCE, void*) {
  const double t0 = perf::now_ms();
  const uint32_t v = query();
  const uint32_t old = g_value.exchange(v);
  if (v != old) RB_LOG("[adapter] connection type %u (was %u), query %.1f ms", v, old, perf::now_ms() - t0);
  g_next = GetTickCount64() + kRefreshMs;
  g_busy = false;
}

uint64_t __fastcall detour() {
  uint32_t v = g_value.load(std::memory_order_relaxed);
  if (v == kNone) {  // first call: the game's own answer
    const double t0 = perf::now_ms();
    v = static_cast<uint32_t>(g_orig() & 0xff);
    RB_LOG("[adapter] the game's adapter query: type %u, %.1f ms; cached from now on", v, perf::now_ms() - t0);
    g_next = GetTickCount64() + kRefreshMs;
    g_value = v;
  } else if (GetTickCount64() >= g_next.load(std::memory_order_relaxed) && !g_busy.exchange(true)) {
    if (!TrySubmitThreadpoolCallback(&refresh, nullptr, nullptr)) g_busy = false;
  }
  return v;
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"adapter_cache", 1)) {
    RB_LOG("[adapter] off (ini adapter_cache=0): the game queries the network adapters every frame");
    return;
  }
  if (!build::supported() || !build::prologue_matches(kRvaQuery, kPrologue, sizeof kPrologue, "network adapter query"))
    return;
  void* target = reinterpret_cast<void*>(mem::rva(kRvaQuery));
  const bool ok = MH_CreateHook(target, reinterpret_cast<void*>(&detour), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
                  hooking::enable(target) == MH_OK;
  RB_LOG("[adapter] network adapter query %s", ok ? "cached (refreshed every 5 s off the game's threads)" : "hook FAILED");
}
}  // namespace rb::adapter_cache
