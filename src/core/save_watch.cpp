#include "core/save_watch.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cstdio>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/ring.h"
#include "core/sync_test.h"
#include "hooks/frame_step.h"

namespace rb::save_watch {
namespace {
constexpr uintptr_t kRva = 0xebaac0;
constexpr uint8_t kPrologue[20] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
                                   0x6C, 0x24, 0xC9, 0x48, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00};
using Fn_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
Fn_t g_orig = nullptr;
std::atomic<uint64_t> g_n{0};

// The request's first words (its file name is in there somewhere: a std::string or wstring).
void describe_req(uintptr_t p, char* out, size_t cap) {
  out[0] = 0;
  __try {
    const auto* q = reinterpret_cast<const uint64_t*>(p);
    std::snprintf(out, cap, "req %llx %llx %llx %llx %llx", (unsigned long long)q[0], (unsigned long long)q[1],
                  (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4]);
    // std::string {buf|ptr, size, cap}: SSO when cap < 16
    const uint64_t size = q[2], capw = q[3];
    if (size > 0 && size < 260) {
      const char* s = capw < 16 ? reinterpret_cast<const char*>(p) : reinterpret_cast<const char*>(q[0]);
      char name[264];
      size_t k = 0;
      for (; k < size && k < 260; ++k) name[k] = s[k] >= 0x20 && s[k] < 0x7f ? s[k] : '.';
      name[k] = 0;
      const size_t len = std::strlen(out);
      std::snprintf(out + len, cap - len, " \"%s\"", name);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

uintptr_t __fastcall hook(uintptr_t self, uintptr_t req) {
  const uint64_t n = ++g_n;
  if (n <= 400) {
    void* fr[24] = {};
    const USHORT c = RtlCaptureStackBackTrace(1, 24, fr, nullptr);
    char st[300];
    int len = 0;
    st[0] = 0;
    const uintptr_t base = mem::image_base();
    for (USHORT i = 0; i < c && len < 260; ++i) {
      const uintptr_t a = reinterpret_cast<uintptr_t>(fr[i]);
      if (a > base && a < base + 0x9000000) len += std::snprintf(st + len, sizeof st - len, " +0x%llx", (unsigned long long)(a - base));
    }
    char r[400];
    describe_req(req, r, sizeof r);
    RB_LOG("[save] file task #%llu %llx: thread %lu, ring frame %llu, %s%s%s | %s |%s", (unsigned long long)n,
           (unsigned long long)self, GetCurrentThreadId(), (unsigned long long)ring::latest(),
           sync_test::in_step() ? "in a test step" : "outside test steps", sync_test::in_rerun() ? ", ROLLBACK RE-RUN" : "",
           frame_step::on_sim_thread() ? ", sim thread" : "", r, st);
  }
  return g_orig(self, req);
}
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"save_watch", 1) || !build::supported()) return;
  bool ok = build::prologue_matches(kRva, kPrologue, sizeof(kPrologue), "file save task");
  if (ok) {
    void* t = reinterpret_cast<void*>(mem::rva(kRva));
    ok = MH_CreateHook(t, reinterpret_cast<void*>(&hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
         rb::hooking::enable(t) == MH_OK;
  }
  RB_LOG("[save] file save task hook %s", ok ? "ok" : "FAILED");
}
}  // namespace rb::save_watch
