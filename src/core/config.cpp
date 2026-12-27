#include "core/config.h"

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace rb::config {
namespace {
std::filesystem::path g_module_dir;
std::filesystem::path g_data_dir;
std::filesystem::path g_ini, g_debug_ini;
}  // namespace

void init(HMODULE self) {
  wchar_t buf[MAX_PATH];
  const DWORD n = GetModuleFileNameW(self, buf, MAX_PATH);
  g_module_dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
  g_data_dir = g_module_dir / L"pbh_rollback";
  g_ini = g_module_dir / L"pbh_rollback.ini";
  g_debug_ini = g_module_dir / L"pbh_rollback_debug.ini";
}

const std::filesystem::path& module_dir() { return g_module_dir; }

const std::filesystem::path& data_dir() {
  std::error_code ec;
  std::filesystem::create_directories(g_data_dir, ec);
  return g_data_dir;
}

bool debug() {
  static const bool on = GetPrivateProfileIntW(L"general", L"debug", 0, g_ini.c_str()) != 0;
  return on;
}

namespace {
// The file holding a key: [debug] keys count only in debug mode, pbh_rollback_debug.ini first. false: use the default.
bool raw(const wchar_t* section, const wchar_t* key, wchar_t* buf, DWORD n, const wchar_t** file) {
  const bool dbg = wcscmp(section, L"debug") == 0;
  if (dbg && !debug()) return false;
  for (const auto* f : {&g_debug_ini, &g_ini}) {
    if (f == &g_debug_ini && !dbg) continue;
    GetPrivateProfileStringW(section, key, L"\x02", buf, n, f->c_str());
    if (buf[0] == L'\x02' && !buf[1]) continue;
    *file = f->c_str();
    return true;
  }
  return false;
}
}  // namespace

std::wstring get_string(const wchar_t* section, const wchar_t* key, const wchar_t* fallback) {
  wchar_t buf[2048] = {};
  const wchar_t* file = nullptr;
  return raw(section, key, buf, 2048, &file) ? buf : fallback;
}

// GetPrivateProfileInt opens and parses the file on every call; some callers run on every save (2026-12-17
// profile: 7% of a rollback in find_exe_sections). Values are read once and kept; the ini is only read at startup.
int get_int(const wchar_t* section, const wchar_t* key, int fallback) {
  static std::mutex m;
  static std::unordered_map<std::wstring, std::optional<int>> cache;
  std::wstring k = std::wstring(section) + L'\x01' + key;
  {
    std::lock_guard lock(m);
    if (auto it = cache.find(k); it != cache.end()) return it->second ? *it->second : fallback;
  }
  wchar_t buf[64] = {};
  const wchar_t* file = nullptr;
  std::optional<int> v;
  if (raw(section, key, buf, 64, &file)) v = static_cast<int>(GetPrivateProfileIntW(section, key, fallback, file));
  std::lock_guard lock(m);
  cache.emplace(std::move(k), v);
  return v ? *v : fallback;
}
}  // namespace rb::config
