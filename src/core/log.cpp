#include "core/log.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <mutex>
#include <string>

namespace rb::log {
namespace {
std::timed_mutex g_mutex;
std::atomic<DWORD> g_owner{0};  // thread holding g_mutex in write()
std::wstring g_path;            // the log file (its ".locked.log" sibling takes lines the lock refuses; debug mode only)
bool g_one_file = false;        // player mode: never another file next to the log
// The lock stuck for 3 s (a freeze inside a log call): the line goes to the sibling file instead, with the owner.
void write_locked_out(const char* line) {
  if (g_one_file) return;
  static std::mutex m;
  std::lock_guard lock(m);
  static HANDLE h = INVALID_HANDLE_VALUE;
  if (h == INVALID_HANDLE_VALUE && !g_path.empty())
    h = CreateFileW((g_path + L".locked.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  char b[1200];
  const int n = snprintf(b, sizeof b, "[log lock held by thread %lu] %s\r\n", g_owner.load(), line);
  DWORD w = 0;
  if (n > 0) WriteFile(h, b, static_cast<DWORD>(n < static_cast<int>(sizeof b) ? n : sizeof b - 1), &w, nullptr);
}
FILE* g_file = nullptr;
bool g_console = false;
ULONGLONG g_start = GetTickCount64();
// Lines are buffered and written by a flusher thread every 200 ms; [diag] lines (crashes, terminate) flush the
// file at once. Console output (ini console=1) goes through the same thread: printing each line to the console
// under the lock cost ~0.3 ms a line, and at ~2000 lines/s from the diagnostics in the first seconds of a
// loopback the worker threads waited on it (game step job 2.4 -> 13 ms, 2026-12-17).
std::atomic<bool> g_flusher{false};
bool g_buffered = true;  // ini [debug] log_buffered=0: the old way (flush + console print per line, under the lock)
std::string g_con;  // console text not printed yet (under g_mutex)
constexpr size_t kConMax = 8u << 20;
bool g_con_dropped = false;
std::atomic<bool> g_short{false};
// The newest lines kept out of the file (under g_mutex). Static: a crash may be a broken heap.
constexpr size_t kRecent = 512u << 10;
char g_recent[kRecent];
size_t g_recent_at = 0;
bool g_recent_full = false;
int g_recent_dumps = 0;
void keep_recent(const char* line) {
  for (const char* p = line;; ++p) {
    g_recent[g_recent_at] = *p ? *p : '\n';
    if (++g_recent_at == kRecent) {
      g_recent_at = 0;
      g_recent_full = true;
    }
    if (!*p) break;
  }
}
void dump_recent() {
  if ((!g_recent_at && !g_recent_full) || g_recent_dumps >= 10) return;
  ++g_recent_dumps;
  std::fputs("--- details before the next line (older than some lines above) ---\n", g_file);
  if (g_recent_full) {  // from the first whole line
    size_t i = g_recent_at;
    while (i < kRecent && g_recent[i] != '\n') ++i;
    if (i < kRecent) std::fwrite(g_recent + i + 1, 1, kRecent - i - 1, g_file);
  }
  std::fwrite(g_recent, 1, g_recent_at, g_file);
  std::fputs("--- end of details ---\n", g_file);
  g_recent_at = 0;
  g_recent_full = false;
}
bool wanted(const char* msg) {
  // [mem], the record history at the game's object-pointer fatal error ([res] fatal / [res] handed out), the per-match
  // collision save counts and the 10 s save/load breakdown are kept too (2026-12-23: long-session slowdown, fatal error).
  // [stage]: the loaded stage, to name the stage in a crash log (2026-12-28).
  for (const char* tag : {"[bh_rollback]", "[diag]", "[online]", "[net]", "[side]", "[steam]", "[voice]", "[update]", "[stage]", "[parts]", "[sound]", "[watch]",
                          "[log]", "[mem]", "[res] fatal", "[res] handed out", "[res] record ", "[coll] match end", "[perf] save/load modules", "[perf] slow part"})
    if (std::strncmp(msg, tag, std::strlen(tag)) == 0) return true;
  return std::strstr(msg, "FAILED") != nullptr;
}
bool needs_details(const char* msg) {
  if (std::strstr(msg, "DESYNC")) return true;
  return std::strncmp(msg, "[diag] ", 7) == 0 && !std::strstr(msg, "not counted") &&
         (std::strstr(msg, "exception 0x") || std::strstr(msg, "abort()") || std::strstr(msg, "fatal message") ||
          std::strstr(msg, "FREEZE?"));
}

DWORD WINAPI flusher(void*) {
  std::string out;
  for (;;) {
    Sleep(200);
    {
      std::lock_guard lock(g_mutex);
      if (g_file) std::fflush(g_file);
      out.swap(g_con);
      if (g_con_dropped) out += "[log] console output dropped (more than 8 MB waiting); the log file has it all\n";
      g_con_dropped = false;
    }
    if (!out.empty()) {
      std::fwrite(out.data(), 1, out.size(), stdout);
      std::fflush(stdout);
      out.clear();
    }
  }
}
// Keeps the newest `keep` bytes of the log, from a whole line on. Any failure leaves the file as it is.
void trim(const std::filesystem::path& file, size_t keep) {
  std::string tail(keep, '\0');
  FILE* f = _wfsopen(file.c_str(), L"rb", _SH_DENYWR);
  if (!f) return;
  const bool ok = _fseeki64(f, -static_cast<long long>(keep), SEEK_END) == 0 && std::fread(tail.data(), 1, keep, f) == keep;
  std::fclose(f);
  const size_t nl = tail.find('\n');
  if (!ok || nl == std::string::npos) return;
  f = _wfsopen(file.c_str(), L"wb", _SH_DENYWR);
  if (!f) return;
  std::fwrite(tail.data() + nl + 1, 1, keep - nl - 1, f);
  std::fclose(f);
}
}  // namespace

void init(const std::filesystem::path& file, bool console, bool one_file) {
  if (console && AllocConsole()) {
    FILE* dummy;
    freopen_s(&dummy, "CONOUT$", "w", stdout);
    g_console = true;
  }
  // Append, so a game that restarts itself doesn't wipe the previous run's log. With `one_file` (player mode) the log
  // is the only file ever written: over 8 MB it is cut to its newest 4 MB in place, so a player's log stays small
  // enough to send (Discord's free upload limit is 10 MB) and still holds the last few sessions.
  g_one_file = one_file;
  std::error_code ec;
  const auto size = std::filesystem::file_size(file, ec);
  if (one_file && !ec && size > (8u << 20)) trim(file, 4u << 20);
  g_path = file.wstring();
  g_file = _wfsopen(file.c_str(), L"a", _SH_DENYWR);
  if (g_file) setvbuf(g_file, nullptr, _IOFBF, 1 << 20);
  // init runs on the init thread (dllmain.cpp), not under the loader lock.
  if ((g_file || g_console) && !g_flusher.exchange(true))
    if (HANDLE h = CreateThread(nullptr, 0, &flusher, nullptr, 0, nullptr)) CloseHandle(h);
  if (g_file) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_file, "\n===== %04u-%02u-%02u %02u:%02u:%02u  pid %lu =====\n", t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
  }
}

void set_buffered(bool on) {
  std::lock_guard lock(g_mutex);
  g_buffered = on;
}

void set_short(bool on) { g_short = on; }

void shutdown() {
  std::lock_guard lock(g_mutex);
  if (g_file) fclose(g_file);
  g_file = nullptr;
}

void write(const char* fmt, ...) {
  char buf[1024];
  const int prefix = snprintf(buf, sizeof(buf), "%7.3f [%5lu] ",
                              static_cast<double>(GetTickCount64() - g_start) / 1000.0, GetCurrentThreadId());
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf + prefix, sizeof(buf) - prefix, fmt, args);
  va_end(args);

  const bool urgent = std::strncmp(buf + prefix, "[diag]", 6) == 0;
  std::unique_lock lock(g_mutex, std::defer_lock);
  if (!lock.try_lock_for(std::chrono::seconds(3))) {
    write_locked_out(buf);
    return;
  }
  g_owner = GetCurrentThreadId();
  struct Clear {
    ~Clear() { g_owner = 0; }
  } clear_owner;
  if (g_console && !g_buffered) {
    std::printf("%s\n", buf);
  } else if (g_console) {
    if (g_con.size() < kConMax) {
      g_con += buf;
      g_con += '\n';
    } else {
      g_con_dropped = true;
    }
  }
  if (g_file && g_short && !wanted(buf + prefix)) {
    keep_recent(buf);
  } else if (g_file) {
    if (g_short && needs_details(buf + prefix)) dump_recent();
    std::fprintf(g_file, "%s\n", buf);
    if (urgent || !g_buffered) std::fflush(g_file);
  }
}
}  // namespace rb::log
