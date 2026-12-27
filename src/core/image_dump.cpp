#include "core/image_dump.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

#include "core/log.h"
#include "core/memory.h"

namespace rb::dump {
namespace {
constexpr size_t kPage = 0x1000;
constexpr size_t kSample = 0x10000;
constexpr double kDecryptedThreshold = 7.2;

IMAGE_NT_HEADERS64* nt_headers(uintptr_t base) {
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  return reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
}

// SEH-guarded copy; no C++ objects allowed in this function.
bool safe_copy(void* dst, const void* src, size_t n) {
  __try {
    std::memcpy(dst, src, n);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

double entropy(const uint8_t* data, size_t n) {
  size_t counts[256] = {};
  for (size_t i = 0; i < n; ++i) counts[data[i]]++;
  double e = 0;
  for (size_t c : counts)
    if (c) {
      const double p = static_cast<double>(c) / n;
      e -= p * std::log2(p);
    }
  return e;
}

const IMAGE_SECTION_HEADER* find_section(uintptr_t base, const char* name) {
  auto* nt = nt_headers(base);
  auto* sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec)
    if (std::strncmp(reinterpret_cast<const char*>(sec->Name), name, IMAGE_SIZEOF_SHORT_NAME) == 0)
      return sec;
  return nullptr;
}
}  // namespace

double text_entropy_max() {
  const uintptr_t base = mem::image_base();
  const auto* text = find_section(base, ".text");
  if (!text || text->Misc.VirtualSize < kSample) return 8.0;

  const size_t size = text->Misc.VirtualSize;
  const size_t offsets[] = {0, size / 4, size / 2, size * 3 / 4, size - kSample};
  std::vector<uint8_t> buf(kSample);
  double worst = 0;
  for (size_t off : offsets) {
    off &= ~(kPage - 1);
    if (!safe_copy(buf.data(), reinterpret_cast<const void*>(base + text->VirtualAddress + off), kSample))
      return 8.0;
    worst = std::max(worst, entropy(buf.data(), kSample));
  }
  return worst;
}

bool text_looks_decrypted() { return text_entropy_max() < kDecryptedThreshold; }

bool write_image(const std::filesystem::path& out) {
  const uintptr_t base = mem::image_base();
  const size_t image_size = nt_headers(base)->OptionalHeader.SizeOfImage;

  std::vector<uint8_t> img(image_size, 0);
  size_t unreadable = 0;
  for (size_t off = 0; off < image_size; off += kPage) {
    const size_t n = std::min(kPage, image_size - off);
    if (!safe_copy(img.data() + off, reinterpret_cast<const void*>(base + off), n)) {
      std::memset(img.data() + off, 0, n);
      ++unreadable;
    }
  }

  // Rewrite headers so a file-based loader maps every section at offset == RVA.
  auto* nt = nt_headers(reinterpret_cast<uintptr_t>(img.data()));
  auto& opt = nt->OptionalHeader;
  opt.ImageBase = base;
  opt.FileAlignment = opt.SectionAlignment;
  auto* sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
    const size_t align = opt.SectionAlignment;
    size_t vsize = (sec->Misc.VirtualSize + align - 1) & ~(align - 1);
    if (sec->VirtualAddress + vsize > image_size) vsize = image_size - sec->VirtualAddress;
    sec->PointerToRawData = sec->VirtualAddress;
    sec->SizeOfRawData = static_cast<DWORD>(vsize);
  }

  std::ofstream f(out, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
  RB_LOG("[dump] wrote %zu bytes (%zu unreadable pages zero-filled)", img.size(), unreadable);
  return static_cast<bool>(f);
}
}  // namespace rb::dump
