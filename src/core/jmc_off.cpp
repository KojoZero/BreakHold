#include "core/jmc_off.h"

#include <windows.h>

#include "core/build.h"
#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::jmc_off {
namespace {
constexpr uintptr_t kRva = 0x3b15518;  // __CheckForDebuggerJustMyCode
// mov [rsp+8],rcx; sub rsp,0x38; mov rax,[rsp+0x40]; mov [rsp+0x20],rax; mov rax,[rsp+0x40]; movzx eax,byte [rax]
constexpr uint8_t kPro[] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B, 0x44, 0x24, 0x40,
                            0x48, 0x89, 0x44, 0x24, 0x20, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x0F, 0xB6, 0x00};
}  // namespace

void install() {
  if (!config::get_int(L"debug", L"jmc_off", 1)) return;
  if (!build::prologue_matches(kRva, kPro, sizeof(kPro), "debugger check (JMC)")) return;
  auto* p = reinterpret_cast<uint8_t*>(mem::rva(kRva));
  DWORD old = 0;
  if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) return;
  *p = 0xC3;  // ret
  VirtualProtect(p, 1, old, &old);
  FlushInstructionCache(GetCurrentProcess(), p, 1);
  RB_LOG("[jmc] debugger check +0x%llx returns at once (ini [debug] jmc_off=0 to keep it)", (unsigned long long)kRva);
}
}  // namespace rb::jmc_off
