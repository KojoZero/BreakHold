#include "core/perf.h"

#include <windows.h>

#include <algorithm>
#include <mutex>
#include <vector>

#include "core/log.h"

namespace rb::perf {
namespace {
constexpr const char* kNames[kCount] = {
    "game task 1 (world update)", "game task 2 (scene update)", "game step job", "game sim per frame",
    "game sim per STEP",          "our save (all)",             "  battle_heap save", "  page_cow save",
    "  other saves",              "our load (all)",             "  battle_heap load", "  page_cow load",
    "  other loads",              "sync test compare (diag)",   "page_cow fault",
    "frame chain (no rollback)",  "frame chain (ROLLBACK)",    "frame interval (no rb)", "frame interval (after RB)",
    "Present call (blocked)",     "render thread between Presents", "sim end -> Present",
    "t+ task 1 end",              "t+ task 2 start",           "t+ task 2 end",          "t+ step job start",
    "t+ step job end",            "t+ first Present"};
constexpr size_t kMaxSamples = 1 << 16;
std::mutex g_mutex;
std::vector<float> g_samples[kCount];
ULONGLONG g_last = 0;
double g_freq_ms = 0;
}  // namespace

double now_ms() {
  if (g_freq_ms == 0) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_freq_ms = f.QuadPart / 1000.0;
  }
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart / g_freq_ms;
}

void add(Id id, double ms) {
  std::lock_guard lock(g_mutex);
  auto& v = g_samples[id];
  if (v.size() < kMaxSamples) v.push_back(static_cast<float>(ms));
}

void report(const char* why) {
  std::lock_guard lock(g_mutex);
  bool any = false;
  for (auto& v : g_samples) any = any || !v.empty();
  if (!any) return;
  RB_LOG("[perf] %s (ms: count avg p50 p95 max)", why);
  for (int i = 0; i < kCount; ++i) {
    auto& v = g_samples[i];
    if (v.empty()) continue;
    double sum = 0;
    for (float x : v) sum += x;
    std::sort(v.begin(), v.end());
    const auto pct = [&](double p) { return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))]; };
    RB_LOG("[perf]   %-28s %7zu %8.3f %8.3f %8.3f %8.3f", kNames[i], v.size(), sum / v.size(), pct(0.5), pct(0.95),
           v.back());
    v.clear();
  }
}

bool tick() {
  const ULONGLONG now = GetTickCount64();
  if (!g_last) g_last = now;
  if (now - g_last < 10'000) return false;
  g_last = now;
  report("last 10 s");
  return true;
}
}  // namespace rb::perf
