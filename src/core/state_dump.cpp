#include "core/state_dump.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/memory.h"
#include "hooks/alloc_track.h"

namespace rb::state_dump {
namespace {
constexpr size_t kMaxBlock = 4u << 20;
std::atomic<bool> g_req{false};
int g_index = 0;

struct Rec {
  uintptr_t addr;
  size_t size;
  uintptr_t heap;
  uint32_t caller;
};

// Plain function so __try works: another thread can free a block while we copy it.
bool safe_copy(void* dst, const void* src, size_t n) {
  __try {
    std::memcpy(dst, src, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void collect(void* ctx, uintptr_t ptr, size_t size, uint32_t caller0, uint32_t) {
  auto* v = static_cast<std::vector<Rec>*>(ctx);
  if (size <= kMaxBlock) v->push_back({ptr, size, 0, caller0});
}

// Record: u64 addr, u64 size, i32 heap offset (-2 = exe .data), u32 caller rva, then the bytes.
// A block that couldn't be read is written with size 0.
void put(FILE* f, std::vector<uint8_t>& buf, uintptr_t addr, size_t size, int32_t heap, uint32_t caller) {
  buf.resize(size);
  const bool ok = safe_copy(buf.data(), reinterpret_cast<const void*>(addr), size);
  const uint64_t a = addr, s = ok ? size : 0;
  fwrite(&a, 8, 1, f);
  fwrite(&s, 8, 1, f);
  fwrite(&heap, 4, 1, f);
  fwrite(&caller, 4, 1, f);
  if (ok) fwrite(buf.data(), 1, size, f);
}

void dump() {
  const auto dir = config::data_dir() / L"dumps";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  wchar_t name[32];
  std::filesystem::path path;
  do {
    swprintf_s(name, L"dump_%03d.bin", ++g_index);
    path = dir / name;
  } while (std::filesystem::exists(path));
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") || !f) {
    RB_LOG("[dump] can't open %ls", path.c_str());
    return;
  }
  setvbuf(f, nullptr, _IOFBF, 1 << 20);
  const ULONGLONG t0 = GetTickCount64();
  fwrite("RBDUMP1\0", 1, 8, f);
  std::vector<uint8_t> buf;
  size_t n = 1, bytes = 0;

  const uintptr_t base = mem::image_base();
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const auto* sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    if (std::memcmp(sec[i].Name, ".data\0", 6) == 0) {
      const size_t sz = (sec[i].Misc.VirtualSize + 0xfff) & ~size_t{0xfff};
      put(f, buf, base + sec[i].VirtualAddress, sz, -2, 0);
      bytes += sz;
    }

  if (alloc_track::active()) {
    alloc_track::HeapStat hs[64];
    size_t nh = 0;
    alloc_track::heap_stats(hs, 64, nh);
    for (size_t h = 0; h < nh; ++h) {
      std::vector<Rec> recs;
      alloc_track::for_each_block(hs[h].heap, collect, &recs);
      const int off = alloc_track::heap_offset(hs[h].heap);
      for (const auto& r : recs) {
        put(f, buf, r.addr, r.size, off, r.caller);
        ++n;
        bytes += r.size;
      }
    }
  }
  fclose(f);
  RB_LOG("[dump] %ls: %zu records, %.1f MB, %llu ms", path.filename().c_str(), n, bytes / 1048576.0,
         GetTickCount64() - t0);
}
}  // namespace

void request() {
  g_req = true;
  RB_LOG("[dump] requested (next frame)");
}

void on_frame() {
  if (g_req.exchange(false)) dump();
}
}  // namespace rb::state_dump
