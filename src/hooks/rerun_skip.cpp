#include "hooks/rerun_skip.h"

#include <windows.h>

#include <MinHook.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "core/build.h"
#include "core/config.h"
#include "core/hooking.h"
#include "core/log.h"
#include "core/memory.h"

namespace rb::rerun_skip {
namespace {
constexpr int kMax = 64;
volatile uint64_t g_tid[kMax] = {};  // per stub: the thread whose calls return at once (0 = none)
struct Fn {
  uintptr_t rva;
  bool always;  // rerun_skip_fns (else a deep-test candidate, or only in target_skip_fns)
  bool target;  // target_skip_fns: skipped in a rollback's target frame (set_target_active)
  char name[24];
};
std::vector<Fn> g_fns;      // index = stub slot
std::vector<int> g_trials;  // slots of the candidates
int g_trial = -1;           // candidate index tried now
uint8_t* g_block = nullptr;

// Stub layout (0x40 bytes):
//   4C 8B 1D rel32               mov r11, [rip+tidptr]
//   4D 8B 1B                     mov r11, [r11]
//   65 48 8B 04 25 48 00 00 00   mov rax, gs:[0x48]   (TEB ClientId.UniqueThread)
//   4C 39 D8                     cmp rax, r11
//   74 06                        je skip
//   FF 25 rel32                  jmp [rip+orig]
//   31 C0 C3                     skip: xor eax,eax; ret
//   data at +0x28: tidptr, +0x30: orig
void make_stub(uint8_t* p, volatile uint64_t* tid) {
  static const uint8_t code[] = {0x4C, 0x8B, 0x1D, 0, 0, 0, 0, 0x4D, 0x8B, 0x1B, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x48, 0x00,
                                 0x00, 0x00, 0x4C, 0x39, 0xD8, 0x74, 0x06, 0xFF, 0x25, 0, 0, 0, 0, 0x31, 0xC0, 0xC3};
  std::memcpy(p, code, sizeof(code));
  const int32_t d_tid = 0x28 - 7;    // rip after the first instruction = p+7
  const int32_t d_orig = 0x30 - 30;  // rip after the jmp = p+30
  std::memcpy(p + 3, &d_tid, 4);
  std::memcpy(p + 26, &d_orig, 4);
  const uint64_t tidptr = reinterpret_cast<uint64_t>(tid);
  std::memcpy(p + 0x28, &tidptr, 8);
}

// kind: 0 rerun_skip_fns, 1 rerun_skip_try, 2 target_skip_fns.
void add_list(const wchar_t* key, const wchar_t* fallback, int kind) {
  const bool always = kind == 0;
  std::wstring buf = config::get_string(L"debug", key, fallback);
  for (wchar_t* tok = buf.data(); *tok && static_cast<int>(g_fns.size()) < kMax;) {
    wchar_t* end = nullptr;
    const unsigned long long rva = wcstoull(tok, &end, 16);
    if (end == tok) break;
    tok = end;
    while (*tok == L',' || *tok == L' ') ++tok;
    if (!rva || rva > 0x10000000) continue;
    bool dup = false;
    for (auto& f : g_fns)
      if (f.rva == rva) {
        dup = true;
        if (kind == 2) f.target = true;
      }
    if (dup) {
      if (kind == 2) RB_LOG("[skip] target frame skip +0x%llx (also in the re-run list)", rva);
      continue;
    }
    const int slot = static_cast<int>(g_fns.size());
    uint8_t* stub = g_block + slot * 0x40;
    make_stub(stub, &g_tid[slot]);
    void* target = reinterpret_cast<void*>(mem::rva(rva));
    void* orig = nullptr;
    const bool ok = MH_CreateHook(target, stub, &orig) == MH_OK;
    if (ok) {
      const uint64_t o = reinterpret_cast<uint64_t>(orig);
      std::memcpy(stub + 0x30, &o, 8);
      FlushInstructionCache(GetCurrentProcess(), stub, 0x40);
    }
    const bool en = ok && hooking::enable(target) == MH_OK;
    RB_LOG("[skip] %s +0x%llx: %s", always ? "re-run frames skip" : kind == 2 ? "target frame skip" : "deep-test candidate", rva,
           en ? "hooked" : "FAILED (already hooked by another module?)");
    if (!en) continue;
    Fn f{static_cast<uintptr_t>(rva), always, kind == 2, {}};
    sprintf_s(f.name, "+0x%llx", rva);
    g_fns.push_back(f);
    if (kind == 1) g_trials.push_back(slot);
  }
}
}  // namespace

void install() {
  g_block = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMax * 0x40, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!g_block) return;
  // The defaults are RVAs of the supported build.
  add_list(L"rerun_skip_fns", build::supported() ? L"0x39dd480,0x3730180" : L"", 0);
  add_list(L"rerun_skip_try", L"", 1);
  // Target frame: both re-run skips too (2026-12-23 tests 2-4: target frame ~5.1 -> ~3.2 ms, no desync; the stretching seen
  // once with them wasn't seen again in three runs).
  add_list(L"target_skip_fns", build::supported() ? L"0x39dd480,0x3730180" : L"", 2);
}

void set_active(bool on) {
  const uint64_t t = on ? GetCurrentThreadId() : 0;
  for (size_t i = 0; i < g_fns.size(); ++i)
    if (g_fns[i].always) g_tid[i] = t;
  if (g_trial >= 0 && g_trial < static_cast<int>(g_trials.size())) g_tid[g_trials[g_trial]] = t;
}

void set_target_active(bool on) {
  const uint64_t t = on ? GetCurrentThreadId() : 0;
  for (size_t i = 0; i < g_fns.size(); ++i)
    if (g_fns[i].target) g_tid[i] = t;
}
bool any_target() {
  for (const auto& f : g_fns)
    if (f.target) return true;
  return false;
}

int candidates() { return static_cast<int>(g_trials.size()); }
void set_trial(int index) {
  for (int s : g_trials) g_tid[s] = 0;
  g_trial = index;
}
int trial() { return g_trial; }
const char* candidate_name(int index) {
  return index >= 0 && index < static_cast<int>(g_trials.size()) ? g_fns[g_trials[index]].name : "none";
}

void log_stats() {
  int always = 0;
  for (const auto& f : g_fns) always += f.always;
  if (!g_fns.empty())
    RB_LOG("[skip] %d functions skipped in re-run frames (all but the live / last frame), %d deep-test candidates", always,
           candidates());
}
}  // namespace rb::rerun_skip
