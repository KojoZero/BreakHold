#include "core/update_check.h"

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/net_display.h"

namespace rb::update_check {
namespace {
// The public GitHub repo whose releases are the mod's versions (owner/name). Its latest release's tag is the newest
// version; a leading "v" is ignored.
constexpr wchar_t kHost[] = L"api.github.com";
constexpr wchar_t kPath[] = L"/repos/KojoZero/BreakHold/releases/latest";
constexpr wchar_t kAgent[] = L"PBH-Rollback-mod";  // GitHub's API refuses requests without a User-Agent

std::atomic<int> g_state{0};

// WinHTTP, loaded on the check's thread (not an import of the DLL: nothing more to load before the game starts).
struct Http {
  decltype(&WinHttpOpen) open;
  decltype(&WinHttpConnect) connect;
  decltype(&WinHttpOpenRequest) request;
  decltype(&WinHttpSendRequest) send;
  decltype(&WinHttpReceiveResponse) receive;
  decltype(&WinHttpQueryHeaders) headers;
  decltype(&WinHttpReadData) read;
  decltype(&WinHttpSetTimeouts) timeouts;
  decltype(&WinHttpCloseHandle) close;
  bool load() {
    HMODULE m = LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    open = reinterpret_cast<decltype(open)>(GetProcAddress(m, "WinHttpOpen"));
    connect = reinterpret_cast<decltype(connect)>(GetProcAddress(m, "WinHttpConnect"));
    request = reinterpret_cast<decltype(request)>(GetProcAddress(m, "WinHttpOpenRequest"));
    send = reinterpret_cast<decltype(send)>(GetProcAddress(m, "WinHttpSendRequest"));
    receive = reinterpret_cast<decltype(receive)>(GetProcAddress(m, "WinHttpReceiveResponse"));
    headers = reinterpret_cast<decltype(headers)>(GetProcAddress(m, "WinHttpQueryHeaders"));
    read = reinterpret_cast<decltype(read)>(GetProcAddress(m, "WinHttpReadData"));
    timeouts = reinterpret_cast<decltype(timeouts)>(GetProcAddress(m, "WinHttpSetTimeouts"));
    close = reinterpret_cast<decltype(close)>(GetProcAddress(m, "WinHttpCloseHandle"));
    return open && connect && request && send && receive && headers && read && timeouts && close;
  }
};

// GET https://kHost kPath. Returns the HTTP status (0: no answer) and the body (at most 256 KB).
DWORD fetch(Http& h, std::string& body) {
  DWORD status = 0;
  HINTERNET s = h.open(kAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!s) return 0;
  h.timeouts(s, 5000, 5000, 5000, 10000);
  HINTERNET c = h.connect(s, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
  HINTERNET r = c ? h.request(c, L"GET", kPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                  : nullptr;
  if (r && h.send(r, L"Accept: application/vnd.github+json", static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      h.receive(r, nullptr)) {
    DWORD n = sizeof status;
    if (!h.headers(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &n,
                   WINHTTP_NO_HEADER_INDEX))
      status = 0;
    char buf[4096];
    DWORD got = 0;
    while (body.size() < (256u << 10) && h.read(r, buf, sizeof buf, &got) && got) body.append(buf, got);
  }
  if (r) h.close(r);
  if (c) h.close(c);
  h.close(s);
  return status;
}

// The "tag_name" string of the release JSON, or empty.
std::string tag_of(const std::string& json) {
  size_t i = json.find("\"tag_name\"");
  if (i == std::string::npos) return {};
  i = json.find(':', i);
  if (i == std::string::npos) return {};
  i = json.find('"', i);
  if (i == std::string::npos) return {};
  const size_t e = json.find('"', i + 1);
  if (e == std::string::npos || e - i - 1 > 64) return {};
  return json.substr(i + 1, e - i - 1);
}

// Semantic versions ("1.0.0-beta.2", leading v ignored): -1 a < b, 0 equal, 1 a > b. A release is newer than its
// pre-releases; pre-release parts compare numerically when both are numbers, else as text, numbers first.
std::vector<std::string> split(const std::string& s, char d) {
  std::vector<std::string> out;
  size_t b = 0;
  for (size_t i = 0; i <= s.size(); ++i)
    if (i == s.size() || s[i] == d) out.push_back(s.substr(b, i - b)), b = i + 1;
  return out;
}
bool numeric(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }
int cmp_part(const std::string& a, const std::string& b) {
  const bool na = numeric(a), nb = numeric(b);
  if (na && nb) {
    const unsigned long long x = std::strtoull(a.c_str(), nullptr, 10), y = std::strtoull(b.c_str(), nullptr, 10);
    return x < y ? -1 : x > y;
  }
  if (na != nb) return na ? -1 : 1;
  const int c = a.compare(b);
  return c < 0 ? -1 : c > 0;
}
int compare(std::string a, std::string b) {
  for (std::string* s : {&a, &b}) {
    if (!s->empty() && (s->front() == 'v' || s->front() == 'V')) s->erase(0, 1);
    if (const size_t plus = s->find('+'); plus != std::string::npos) s->resize(plus);  // build metadata
  }
  const size_t da = a.find('-'), db = b.find('-');
  const std::string ca = a.substr(0, da), cb = b.substr(0, db);
  const std::string pa = da == std::string::npos ? "" : a.substr(da + 1), pb = db == std::string::npos ? "" : b.substr(db + 1);
  const auto xa = split(ca, '.'), xb = split(cb, '.');
  for (size_t i = 0; i < 3; ++i)
    if (const int c = cmp_part(i < xa.size() ? xa[i] : "0", i < xb.size() ? xb[i] : "0")) return c;
  if (pa.empty() || pb.empty()) return pa.empty() == pb.empty() ? 0 : (pa.empty() ? 1 : -1);
  const auto ya = split(pa, '.'), yb = split(pb, '.');
  for (size_t i = 0; i < ya.size() && i < yb.size(); ++i)
    if (const int c = cmp_part(ya[i], yb[i])) return c;
  return ya.size() < yb.size() ? -1 : ya.size() > yb.size();
}

bool valid(const std::string& tag) {
  if (tag.empty()) return false;
  for (char ch : tag)
    if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' || ch == '+')) return false;
  return std::isdigit(static_cast<unsigned char>(tag[tag[0] == 'v' || tag[0] == 'V' ? 1 : 0])) != 0;
}

DWORD WINAPI check(LPVOID) {
  char ours[64] = {};
  WideCharToMultiByte(CP_UTF8, 0, net_display::version(), -1, ours, sizeof ours - 1, nullptr, nullptr);
  const std::wstring test = config::get_string(L"debug", L"update_test_tag", L"");
  if (!test.empty()) {
    char t[64] = {};
    WideCharToMultiByte(CP_UTF8, 0, test.c_str(), -1, t, sizeof t - 1, nullptr, nullptr);
    if (config::debug() && valid(t)) {
      const int c = compare(t, ours);
      g_state = c > 0 ? 2 : 1;
      RB_LOG("[update] test tag %s ([debug] update_test_tag), this build %s: %s", t, ours, c > 0 ? "update available" : "latest");
      return 0;
    }
  }
  Http h{};
  if (!h.load()) {
    RB_LOG("[update] no check: winhttp.dll not loaded (error %lu)", GetLastError());
    g_state = 3;
    return 0;
  }
  std::string body;
  const DWORD status = fetch(h, body);
  if (status != 200) {
    RB_LOG("[update] no check: GitHub answered %lu (0 = no answer; 404 = no public release yet)", status);
    g_state = 3;
    return 0;
  }
  const std::string tag = tag_of(body);
  if (!valid(tag)) {
    RB_LOG("[update] no check: the latest release has no version tag");
    g_state = 3;
    return 0;
  }
  const int c = compare(tag, ours);
  g_state = c > 0 ? 2 : 1;
  RB_LOG("[update] latest release %s, this build %s: %s", tag.c_str(), ours,
         c > 0 ? "an update is available" : c == 0 ? "up to date" : "this build is newer");
  return 0;
}
}  // namespace

int state() { return g_state.load(std::memory_order_relaxed); }

void install() {
  if (!config::get_int(L"debug", L"update_check", 1)) {
    RB_LOG("[update] off ([debug] update_check=0)");
    return;
  }
  if (HANDLE t = CreateThread(nullptr, 0, check, nullptr, 0, nullptr)) CloseHandle(t);
}
}  // namespace rb::update_check
