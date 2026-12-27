#include "core/state_scan.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/battle_heap.h"
#include "core/config.h"
#include "core/diagnostics.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/snapshot.h"
#include "hooks/alloc_track.h"
#include "hooks/battle_input.h"
#include "hooks/frame_step.h"

namespace rb::state_scan {
namespace {
constexpr size_t kPage = 0x1000;
constexpr size_t kQwords = kPage / 8;
constexpr uint64_t kUnreadable = 0xdeadbeefdeadbeefull;
constexpr uintptr_t kRvaAppGlobal = 0x5dad680;     // app object pointer (03-sim-tick.md)
constexpr uintptr_t kRvaBattleGlobal = 0x5e63390;  // battle/world object pointer (03-sim-tick.md)
constexpr size_t kFighterSizeGuess = 0x1c90;  // make_shared size (05-state.md)
constexpr DWORD kIntervalMs = 150;
constexpr int kFineRounds = 30;

enum class Kind : uint8_t { Private, Stack, ExeImage };

struct Region {
  uintptr_t base, size, alloc_base;
  Kind kind;
};

struct Known {
  const char* name;
  uintptr_t addr;
  size_t size;  // 0 = unknown size (match by allocation base only)
  uintptr_t alloc_base;
};

// Plain functions (no C++ objects) so __try works: memory can be freed under us.
uint64_t hash_page(const void* p) {
  __try {
    const uint64_t* w = static_cast<const uint64_t*>(p);
    uint64_t a = 0x9e3779b97f4a7c15ull, b = 0xc2b2ae3d27d4eb4full, c = 0x165667b19e3779f9ull,
             d = 0x27d4eb2f165667c5ull;
    for (size_t i = 0; i < kQwords; i += 4) {
      a = (a ^ w[i + 0]) * 0x100000001b3ull;
      b = (b ^ w[i + 1]) * 0x100000001b3ull;
      c = (c ^ w[i + 2]) * 0x100000001b3ull;
      d = (d ^ w[i + 3]) * 0x100000001b3ull;
    }
    const uint64_t h = a ^ (b << 1 | b >> 63) ^ (c << 2 | c >> 62) ^ (d << 3 | d >> 61);
    return h == kUnreadable ? h + 1 : h;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return kUnreadable;
  }
}

bool copy_page(void* dst, const void* src) {
  __try {
    memcpy(dst, src, kPage);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool plain_writable(DWORD protect) {
  if (protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) return false;  // WC reads are very slow
  const DWORD p = protect & 0xff;
  return p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE ||
         p == PAGE_EXECUTE_WRITECOPY;
}

std::vector<Region> enumerate() {
  const uintptr_t exe = mem::image_base();
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&enumerate), &self);

  // Allocations that contain a guard page are thread stacks.
  std::vector<uintptr_t> stack_allocs;
  std::vector<Region> out;
  MEMORY_BASIC_INFORMATION mbi;
  for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) == sizeof(mbi);
       a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
    if (mbi.State != MEM_COMMIT) continue;
    const auto alloc = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    if (mbi.Protect & PAGE_GUARD) stack_allocs.push_back(alloc);
    if (!plain_writable(mbi.Protect)) continue;
    Kind kind;
    if (mbi.Type == MEM_PRIVATE)
      kind = Kind::Private;
    else if (mbi.Type == MEM_IMAGE && alloc == exe)
      kind = Kind::ExeImage;
    else
      continue;  // other modules' data, mapped files/shared sections
    if (self && alloc == reinterpret_cast<uintptr_t>(self)) continue;
    out.push_back({reinterpret_cast<uintptr_t>(mbi.BaseAddress), mbi.RegionSize, alloc, kind});
  }
  std::sort(stack_allocs.begin(), stack_allocs.end());
  for (auto& r : out)
    if (r.kind == Kind::Private && std::binary_search(stack_allocs.begin(), stack_allocs.end(), r.alloc_base))
      r.kind = Kind::Stack;
  return out;
}

uintptr_t alloc_base_of(uintptr_t addr) {
  MEMORY_BASIC_INFORMATION mbi;
  if (!addr || VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) return 0;
  return reinterpret_cast<uintptr_t>(mbi.AllocationBase);
}

// "exe .data rva +0x1234" for an address inside the exe image.
std::string exe_label(uintptr_t addr) {
  const uintptr_t base = mem::image_base();
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
      base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto* sec = IMAGE_FIRST_SECTION(nt);
  const uintptr_t rva = addr - base;
  char buf[96];
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
    if (rva >= sec[i].VirtualAddress &&
        rva < sec[i].VirtualAddress + std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData)) {
      char name[9] = {};
      memcpy(name, sec[i].Name, 8);
      sprintf_s(buf, "exe %s rva +0x%llx", name, static_cast<unsigned long long>(rva));
      return buf;
    }
  }
  sprintf_s(buf, "exe rva +0x%llx", static_cast<unsigned long long>(rva));
  return buf;
}

// Category used for the summary tables.
enum Cat { kCatP1, kCatP2, kCatExe, kCatArena, kCatHeap, kCatStack, kCatCount };
const char* kCatNames[kCatCount] = {"P1 object", "P2 object", "exe globals", "fighter heap (other)", "other heap",
                                    "stacks"};

struct Labeler {
  std::vector<Known> known;  // [0]=app [1]=battle [2]=P1 [3]=P2

  Cat cat(uintptr_t addr, const Region& r) const {
    if (r.kind == Kind::ExeImage) return kCatExe;
    if (r.kind == Kind::Stack) return kCatStack;
    for (int p = 0; p < 2; ++p) {
      const auto& k = known[2 + p];
      if (k.addr && addr >= k.addr && addr < k.addr + k.size) return p ? kCatP2 : kCatP1;
    }
    if (known[2].alloc_base && r.alloc_base == known[2].alloc_base) return kCatArena;
    return kCatHeap;
  }

  std::string operator()(uintptr_t addr, const Region& r) const {
    if (r.kind == Kind::ExeImage) return exe_label(addr);
    char buf[96];
    // Objects with a known size first, so P2 isn't shadowed by "same allocation as P1".
    for (const auto& k : known)
      if (k.addr && k.size && addr + 8 > k.addr && addr < k.addr + k.size) {
        if (addr >= k.addr)
          sprintf_s(buf, "%s+0x%llx", k.name, static_cast<unsigned long long>(addr - k.addr));
        else
          sprintf_s(buf, "%s-0x%llx", k.name, static_cast<unsigned long long>(k.addr - addr));
        return buf;
      }
    const char* kind = r.kind == Kind::Stack ? "stack" : "heap";
    if (known[2].alloc_base && r.alloc_base == known[2].alloc_base) {
      sprintf_s(buf, "%s fighter-heap+0x%llx", kind, static_cast<unsigned long long>(addr - r.alloc_base));
      return buf;
    }
    sprintf_s(buf, "%s alloc 0x%llx+0x%llx", kind, static_cast<unsigned long long>(r.alloc_base),
              static_cast<unsigned long long>(addr - r.alloc_base));
    return buf;
  }
};

bool wait_for_step(uint64_t before, DWORD timeout_ms) {
  for (DWORD w = 0; w < timeout_ms; w += 5) {
    if (frame_step::steps_done() > before) return true;
    Sleep(5);
  }
  return false;
}

// One "idle" interval (sim frozen) then one "step" interval (one sim step), each followed by
// `sample()`. `on_idle`/`on_step` compare against the previous sample.
template <class Sample, class Cmp>
int alternate(int rounds, Sample sample, Cmp on_idle, Cmp on_step) {
  int steps_ok = 0;
  for (int round = 0; round < rounds; ++round) {
    Sleep(kIntervalMs);
    sample();
    on_idle();

    const ULONGLONG ts = GetTickCount64();
    const uint64_t before = frame_step::steps_done();
    frame_step::request_step(true);
    if (wait_for_step(before, 2000)) ++steps_ok;
    const ULONGLONG spent = GetTickCount64() - ts;
    if (spent < kIntervalMs) Sleep(static_cast<DWORD>(kIntervalMs - spent));
    sample();
    on_step();
  }
  return steps_ok;
}

uint8_t bump(uint8_t v) { return v == 255 ? v : static_cast<uint8_t>(v + 1); }

struct Report {
  FILE* f = nullptr;
  void line(bool to_log, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsprintf_s(buf, fmt, ap);
    va_end(ap);
    if (to_log) RB_LOG("[scan] %s", buf);
    if (f) fprintf(f, "%s\n", buf);
  }
};
}  // namespace

void run(int rounds) {
  diag::set_quiet_thread(true);  // freed-under-us pages are expected
  const bool was_frozen = frame_step::frozen();
  frame_step::set_frozen(true);
  Sleep(200);

  Labeler label;
  label.known = {
      {"app", *reinterpret_cast<uintptr_t*>(mem::rva(kRvaAppGlobal)), 0, 0},
      {"battle", *reinterpret_cast<uintptr_t*>(mem::rva(kRvaBattleGlobal)), 0, 0},
      {"P1", battle_input::fighter(0), kFighterSizeGuess, 0},
      {"P2", battle_input::fighter(1), kFighterSizeGuess, 0},
  };
  for (auto& k : label.known) k.alloc_base = alloc_base_of(k.addr);
  for (const auto& k : label.known)
    RB_LOG("[scan] %-6s 0x%llx (allocation 0x%llx)", k.name, static_cast<unsigned long long>(k.addr),
           static_cast<unsigned long long>(k.alloc_base));
  if (!label.known[2].addr) RB_LOG("[scan] warning: no fighter seen yet; run this during a match");

  // ---- pass 1: page hashes over everything --------------------------------------------------
  const ULONGLONG t0 = GetTickCount64();
  const std::vector<Region> regions = enumerate();
  std::vector<uintptr_t> pages;
  std::vector<uint32_t> page_region;
  uint64_t bytes_by_kind[3] = {};
  for (uint32_t ri = 0; ri < regions.size(); ++ri) {
    const auto& r = regions[ri];
    bytes_by_kind[static_cast<int>(r.kind)] += r.size;
    for (uintptr_t p = r.base; p < r.base + r.size; p += kPage) {
      pages.push_back(p);
      page_region.push_back(ri);
    }
  }
  RB_LOG("[scan] pass 1: %zu regions, %zu pages (%.1f MB): heap %.1f MB, stacks %.1f MB, exe data %.1f MB",
         regions.size(), pages.size(), pages.size() * kPage / 1048576.0, bytes_by_kind[0] / 1048576.0,
         bytes_by_kind[1] / 1048576.0, bytes_by_kind[2] / 1048576.0);

  std::vector<uint64_t> prev(pages.size()), cur(pages.size());
  std::vector<uint8_t> noise(pages.size()), stepped(pages.size());
  auto hash_all = [&] {
    for (size_t i = 0; i < pages.size(); ++i) cur[i] = hash_page(reinterpret_cast<const void*>(pages[i]));
  };
  auto diff_into = [&](std::vector<uint8_t>& counts) {
    return [&] {
      for (size_t i = 0; i < pages.size(); ++i)
        if (cur[i] != prev[i]) counts[i] = bump(counts[i]);
      prev.swap(cur);
    };
  };
  hash_all();
  prev.swap(cur);
  const int steps1 = alternate(rounds, hash_all, diff_into(noise), diff_into(stepped));
  RB_LOG("[scan] pass 1 done in %.1f s, %d/%d steps ran", (GetTickCount64() - t0) / 1000.0, steps1, rounds);
  if (steps1 == 0) {
    frame_step::set_frozen(was_frozen);
    diag::set_quiet_thread(false);
    RB_LOG("[scan] no step ran (paused or not in a match?); nothing to report");
    return;
  }

  // ---- pass 2: 8-byte diffs on every page that changed across a step ---------------------------
  std::vector<size_t> cand;
  for (size_t i = 0; i < pages.size(); ++i)
    if (stepped[i]) cand.push_back(i);
  const size_t n = cand.size();
  std::vector<uint8_t> bprev(n * kPage), bcur(n * kPage);
  std::vector<uint8_t> qnoise(n * kQwords), qstep(n * kQwords);
  std::vector<uint8_t> readable(n, 1);
  auto copy_all = [&] {
    for (size_t j = 0; j < n; ++j)
      if (!copy_page(&bcur[j * kPage], reinterpret_cast<const void*>(pages[cand[j]]))) readable[j] = 0;
  };
  auto qdiff_into = [&](std::vector<uint8_t>& counts) {
    return [&] {
      const auto* a = reinterpret_cast<const uint64_t*>(bprev.data());
      const auto* b = reinterpret_cast<const uint64_t*>(bcur.data());
      for (size_t q = 0; q < n * kQwords; ++q)
        if (a[q] != b[q]) counts[q] = bump(counts[q]);
      bprev.swap(bcur);
    };
  };
  const ULONGLONG t1 = GetTickCount64();
  copy_all();
  bprev.swap(bcur);
  const int steps2 = alternate(kFineRounds, copy_all, qdiff_into(qnoise), qdiff_into(qstep));
  frame_step::set_frozen(was_frozen);
  diag::set_quiet_thread(false);
  RB_LOG("[scan] pass 2: %zu pages (%.1f MB) at 8-byte resolution, %d/%d steps in %.1f s%s", n,
         n * kPage / 1048576.0, steps2, kFineRounds, (GetTickCount64() - t1) / 1000.0,
         was_frozen ? " (left frozen)" : " (unfrozen)");

  // ---- classify qwords and merge into fields ------------------------------------------------
  // sim:   changed across a step, never while idle  -> state to snapshot
  // mixed: changed across a step and while idle     -> render/physics, or sim state also touched outside steps
  struct Field {
    uintptr_t start, end;
    uint32_t region;
    uint8_t min_steps, max_steps;
    bool mixed;
  };
  std::vector<Field> fields;
  uint64_t cat_sim[kCatCount] = {}, cat_mixed[kCatCount] = {}, cat_every[kCatCount] = {};
  for (size_t j = 0; j < n; ++j) {
    if (!readable[j]) continue;
    const size_t pi = cand[j];
    const Region& reg = regions[page_region[pi]];
    for (size_t q = 0; q < kQwords; ++q) {
      const uint8_t s = qstep[j * kQwords + q];
      if (!s) continue;
      const bool mixed = qnoise[j * kQwords + q] != 0;
      const uintptr_t addr = pages[pi] + q * 8;
      const Cat c = label.cat(addr, reg);
      (mixed ? cat_mixed : cat_sim)[c] += 8;
      if (!mixed && s == steps2) cat_every[c] += 8;
      Field* last = fields.empty() ? nullptr : &fields.back();
      if (last && last->end == addr && last->mixed == mixed && last->region == page_region[pi]) {
        last->end += 8;
        last->min_steps = std::min(last->min_steps, s);
        last->max_steps = std::max(last->max_steps, s);
      } else {
        fields.push_back({addr, addr + 8, page_region[pi], s, s, mixed});
      }
    }
  }

  static int scan_no = 0;
  char fname[64];
  sprintf_s(fname, "state_scan_%d_%llu.txt", ++scan_no, static_cast<unsigned long long>(GetTickCount64() / 1000));
  const auto path = config::data_dir() / fname;
  Report rep;
  _wfopen_s(&rep.f, path.c_str(), L"w");

  rep.line(false, "pass 1: %d/%d steps, %zu pages changed across a step; pass 2: %d/%d steps", steps1, rounds, n,
           steps2, kFineRounds);
  for (const auto& k : label.known)
    rep.line(false, "known %s = 0x%llx (allocation 0x%llx)", k.name, static_cast<unsigned long long>(k.addr),
             static_cast<unsigned long long>(k.alloc_base));
  rep.line(true, "bytes changed across steps (8-byte resolution):     sim-only (every step)      mixed");
  uint64_t tot_sim = 0, tot_mixed = 0;
  for (int c = 0; c < kCatCount; ++c) {
    rep.line(true, "  %-22s %10.1f KB (%8.1f KB)  %10.1f KB", kCatNames[c], cat_sim[c] / 1024.0, cat_every[c] / 1024.0,
             cat_mixed[c] / 1024.0);
    tot_sim += cat_sim[c];
    tot_mixed += cat_mixed[c];
  }
  rep.line(true, "  %-22s %10.1f KB              %10.1f KB  in %zu fields", "total", tot_sim / 1024.0,
           tot_mixed / 1024.0, fields.size());

  // Exe globals are few and the best RNG/round-state candidates: log them all.
  rep.line(true, "exe globals changed by steps (sim-only):");
  int logged = 0;
  for (const auto& fd : fields) {
    if (fd.mixed || regions[fd.region].kind != Kind::ExeImage) continue;
    const std::string l = label(fd.start, regions[fd.region]);
    const uint64_t v = *reinterpret_cast<const uint64_t*>(fd.start);
    rep.line(++logged <= 60, "  %-34s %4llu bytes  steps %u-%u  now 0x%016llx", l.c_str(),
             static_cast<unsigned long long>(fd.end - fd.start), fd.min_steps, fd.max_steps,
             static_cast<unsigned long long>(v));
  }

  // Which allocations (object types) hold the changed fields? Group by (size, call site).
  struct Group {
    size_t size;
    uint32_t c0, c1, tag;
    int heap_off;
    uint64_t sim = 0, mixed = 0;
    size_t blocks = 0;
    uintptr_t last_block = 0, example = 0;
  };
  std::vector<Group> groups;
  uint64_t untracked_sim = 0, untracked_mixed = 0;
  std::vector<alloc_track::Block> field_block(fields.size());
  if (alloc_track::active()) {
    size_t live_blocks = 0, live_bytes = 0;
    alloc_track::stats(live_blocks, live_bytes);
    rep.line(true, "allocation tracker: %zu live blocks, %.1f MB", live_blocks, live_bytes / 1048576.0);
    alloc_track::HeapStat hs[64];
    size_t nh = 0;
    alloc_track::heap_stats(hs, 64, nh);
    std::sort(hs, hs + nh, [](const auto& a, const auto& b) { return a.bytes > b.bytes; });
    rep.line(true, "live blocks per heap (manager offset, blocks, MB, address span):");
    for (size_t i = 0; i < nh; ++i)
      rep.line(true, "  heap +0x%-5x %8zu blocks %9.2f MB  0x%llx..0x%llx (%.1f MB)", alloc_track::heap_offset(hs[i].heap),
               hs[i].blocks, hs[i].bytes / 1048576.0, static_cast<unsigned long long>(hs[i].lo),
               static_cast<unsigned long long>(hs[i].hi), (hs[i].hi - hs[i].lo) / 1048576.0);
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& fd = fields[i];
      if (regions[fd.region].kind == Kind::ExeImage || regions[fd.region].kind == Kind::Stack) continue;
      alloc_track::Block b;
      if (!alloc_track::find(fd.start, b)) {
        (fd.mixed ? untracked_mixed : untracked_sim) += fd.end - fd.start;
        continue;
      }
      field_block[i] = b;
      auto it = std::find_if(groups.begin(), groups.end(), [&](const Group& g) {
        return g.size == b.size && g.c0 == b.caller[0] && g.c1 == b.caller[1];
      });
      if (it == groups.end()) {
        groups.push_back({b.size, b.caller[0], b.caller[1], b.tag, alloc_track::heap_offset(b.heap)});
        it = groups.end() - 1;
        it->example = b.base;
      }
      (fd.mixed ? it->mixed : it->sim) += fd.end - fd.start;
      if (it->last_block != b.base) {
        ++it->blocks;
        it->last_block = b.base;
      }
    }
    std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.sim + a.mixed > b.sim + b.mixed; });
    rep.line(true, "changed bytes by allocation type (size, call sites, tag, heap):  sim / mixed / blocks");
    for (size_t i = 0; i < groups.size(); ++i) {
      const Group& g = groups[i];
      rep.line(i < 40, "  size 0x%-7zx from +0x%07x < +0x%07x  tag 0x%-4x heap +0x%-4x %8.1f KB %8.1f KB %5zu  e.g. 0x%llx",
               g.size, g.c0, g.c1, g.tag, g.heap_off, g.sim / 1024.0, g.mixed / 1024.0, g.blocks,
               static_cast<unsigned long long>(g.example));
    }
    rep.line(true, "not in a tracked block (allocated before tracking, or another allocator): sim %.1f KB, mixed %.1f KB",
             untracked_sim / 1024.0, untracked_mixed / 1024.0);
    // What a rollback load doesn't put back: blocks outside the battle heap and the collision heap
    // (+0xf30, page_cow full). Exe data is restored by battle_heap's exe chunks.
    uintptr_t bh_base = 0, bh_end = 0, bh_wrap = 0;
    battle_heap::region(bh_base, bh_end, bh_wrap);
    rep.line(true, "NOT rolled back (outside the battle heap and heap +0xf30), by allocation type:  sim / mixed / blocks");
    int shown = 0;
    for (const Group& g : groups) {
      if (g.heap_off == 0xf30 || (bh_base && g.example >= bh_base && g.example < bh_end)) continue;
      rep.line(shown++ < 60, "  size 0x%-7zx from +0x%07x < +0x%07x  heap +0x%-4x %8.1f KB %8.1f KB %5zu  e.g. 0x%llx", g.size,
               g.c0, g.c1, g.heap_off, g.sim / 1024.0, g.mixed / 1024.0, g.blocks, static_cast<unsigned long long>(g.example));
    }
  }

  rep.line(false, "");
  rep.line(false, "all fields (address, bytes, steps changed min-max of %d, class, label[, block base size caller]):", steps2);
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& fd = fields[i];
    const std::string l = label(fd.start, regions[fd.region]);
    const auto& b = field_block[i];
    if (b.base)
      rep.line(false, "  0x%012llx %6llu  %3u-%-3u %s  %s  [block 0x%llx+0x%llx size 0x%zx from +0x%x]",
               static_cast<unsigned long long>(fd.start), static_cast<unsigned long long>(fd.end - fd.start),
               fd.min_steps, fd.max_steps, fd.mixed ? "mixed" : "sim  ", l.c_str(),
               static_cast<unsigned long long>(b.base), static_cast<unsigned long long>(fd.start - b.base), b.size,
               b.caller[0]);
    else
      rep.line(false, "  0x%012llx %6llu  %3u-%-3u %s  %s", static_cast<unsigned long long>(fd.start),
               static_cast<unsigned long long>(fd.end - fd.start), fd.min_steps, fd.max_steps,
               fd.mixed ? "mixed" : "sim  ", l.c_str());
  }
  if (rep.f) fclose(rep.f);
  RB_LOG("[scan] full report: %ls", path.c_str());

  // Save/load candidates, tagged by scope (snapshot.h). Never stacks, never other heaps (our own
  // scan buffers live in the CRT heap), never the app object's timing/pause block.
  std::vector<snapshot::Range> snap;
  const uintptr_t app = label.known[0].addr;
  auto in_app = [&](uintptr_t start, uintptr_t end) { return app && start < app + 0x1000 && end > app; };
  for (int p = 0; p < 2; ++p)
    if (const uintptr_t f = label.known[2 + p].addr)
      snap.push_back({f, static_cast<uint32_t>(kFighterSizeGuess), snapshot::kFighters | snapshot::kFighterValues});
  for (const auto& fd : fields) {
    if (regions[fd.region].kind != Kind::ExeImage || in_app(fd.start, fd.end)) continue;
    snap.push_back({fd.start, static_cast<uint32_t>(fd.end - fd.start), fd.mixed ? snapshot::kExeMixed : snapshot::kExeSim});
  }
  for (size_t j = 0; j < n; ++j) {
    const uintptr_t pg = pages[cand[j]];
    const Region& reg = regions[page_region[cand[j]]];
    if (label.cat(pg, reg) != kCatArena) continue;
    bool overlaps_fighter = false;  // pages sharing bytes with a fighter object: the object range covers those
    for (int p = 0; p < 2; ++p) {
      const uintptr_t f = label.known[2 + p].addr;
      if (f && pg < f + kFighterSizeGuess && pg + kPage > f) overlaps_fighter = true;
    }
    if (overlaps_fighter) continue;
    if (!snap.empty() && snap.back().tag == snapshot::kFighterHeap && snap.back().addr + snap.back().size == pg)
      snap.back().size += static_cast<uint32_t>(kPage);
    else
      snap.push_back({pg, static_cast<uint32_t>(kPage), snapshot::kFighterHeap});
  }
  snapshot::set_ranges(std::move(snap));
}
}  // namespace rb::state_scan
