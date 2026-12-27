#include "core/listen_list.h"

#include <windows.h>

#include <cstdint>

#include "core/diagnostics.h"
#include "core/log.h"

namespace rb::listen_list {
namespace {
constexpr uintptr_t kHeadRva = 0x7eff458;
constexpr uintptr_t kBaseVtableRva = 0x4d8f100;
constexpr int kMaxWalk = 100000;

uint64_t g_fixes = 0, g_unlinked = 0, g_logged = 0, g_max_len = 0, g_broken = 0;

uintptr_t exe() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool read_ptr(uintptr_t at, uintptr_t* out) {
  __try {
    *out = *reinterpret_cast<const volatile uintptr_t*>(at);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
}  // namespace

void fix(const char* when) {
  ++g_fixes;
  const uintptr_t base_vt = exe() + kBaseVtableRva;
  uintptr_t link = exe() + kHeadRva;  // address of the pointer to the current node
  uint64_t len = 0;
  for (int i = 0; i < kMaxWalk; ++i) {
    uintptr_t node = 0, vt = 0, next = 0;
    if (!read_ptr(link, &node)) {
      if (g_broken++ < 8) RB_LOG("[listen] %s: link %llx unreadable, walk stopped", when, (unsigned long long)link);
      break;
    }
    if (node == 0) break;
    if (!read_ptr(node, &vt) || !read_ptr(node + 8, &next)) {
      if (g_broken++ < 8)
        RB_LOG("[listen] %s: node %llx unreadable, cut off the list", when, (unsigned long long)node);
      *reinterpret_cast<uintptr_t*>(link) = 0;
      break;
    }
    if (vt == base_vt || next == node) {
      // Destroyed (base vtable) or already marked unlinked (next == self) but reachable: take it out.
      ++g_unlinked;
      if (g_logged++ < 32) {
        const char* note = diag::addr_note(node);
        RB_LOG("[listen] %s: unlinked dead listener %llx (vtable %s, next %llx)%s%s", when, (unsigned long long)node,
               vt == base_vt ? "base" : "derived", (unsigned long long)next, note ? " | " : "", note ? note : "");
      }
      *reinterpret_cast<uintptr_t*>(link) = next == node ? 0 : next;
      if (next != node) *reinterpret_cast<uintptr_t*>(node + 8) = node;  // what the base destructor leaves
      continue;
    }
    ++len;
    link = node + 8;
  }
  if (len > g_max_len) g_max_len = len;
}

void log_stats() {
  RB_LOG("[listen] sequence listeners: %llu checks, %llu dead nodes unlinked, longest list %llu, %llu broken walks",
         (unsigned long long)g_fixes, (unsigned long long)g_unlinked, (unsigned long long)g_max_len,
         (unsigned long long)g_broken);
}
}  // namespace rb::listen_list
