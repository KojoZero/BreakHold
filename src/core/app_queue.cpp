#include "core/area_task.h"
#include "core/app_queue.h"

#include <windows.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/build.h"
#include "core/log.h"
#include "core/memory.h"
#include "core/sync_test.h"

namespace rb::app_queue {
namespace {
// --- build-specific addresses (see core/build.h) ------------------------------------------------
constexpr uintptr_t kRvaApp = 0x5dad680;     // global: app object
constexpr uintptr_t kRvaPush = 0x37377d0;    // push(app, callable*, ?, ?): moves the callable in
constexpr uintptr_t kRvaDrain = 0x3735d90;   // drain(app, ctx): runs and destroys every entry (end of task 1)
constexpr uintptr_t kOffQueue = 0x460;       // app: vector {begin, end, cap}
constexpr uintptr_t kOffMutex = 0x3c0;       // app: _Mtx guarding it
constexpr uintptr_t kRvaMtxLock = 0x35f6790;
constexpr uintptr_t kRvaMtxUnlock = 0x35f680c;
constexpr size_t kEntry = 0x28;
constexpr uint8_t kPushPrologue[15] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
                                       0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};

constexpr uint8_t kDrainPrologue[19] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
                                        0x41, 0x57, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC, 0x70};

using Entry = std::array<uint64_t, 5>;
using MtxFn = int(__cdecl*)(void*);
using Push_t = void(__fastcall*)(uintptr_t app, void* callable, uintptr_t a3, uintptr_t a4);
Push_t g_push = nullptr;  // trampoline
using Drain_t = void(__fastcall*)(uintptr_t app, uintptr_t ctx);
Drain_t g_drain = nullptr;
bool g_active = false;

std::mutex g_m;
char g_phase = 0;                 // 'A' after save(), 'B' after load(), 0 outside the sync test
bool g_net = false;               // set_net
std::vector<Entry> g_a, g_b;      // pushed in pass A's / pass B's step
std::vector<Entry> g_held;        // A's, pushed after its drain: taken out of the queue by the load
std::vector<Entry> g_q0;          // what pass A's drain found: set aside unrun, the load queues it for B
std::vector<Entry> g_restored;    // g_q0 as the load queued it (B's drain drops B's re-pushes of these)
uintptr_t g_app = 0;
struct Stats {
  uint64_t pushes_a = 0, pushes_b = 0, held = 0, put_back = 0, dropped_dupe = 0, not_found = 0;
  uint64_t set_aside = 0, requeued = 0, b_dupes = 0;
} g_st;
std::atomic<int> g_logged{0};

template <class T>
T& at(uintptr_t a) {
  return *reinterpret_cast<T*>(a);
}
uintptr_t app() { return at<uintptr_t>(mem::rva(kRvaApp)); }

struct Lock {
  uintptr_t m;
  explicit Lock(uintptr_t a) : m(a + kOffMutex) { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxLock))(reinterpret_cast<void*>(m)); }
  ~Lock() { reinterpret_cast<MtxFn>(mem::rva(kRvaMtxUnlock))(reinterpret_cast<void*>(m)); }
};

std::string stack_str() {
  void* frames[32] = {};
  const USHORT n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
  std::string out;
  const uintptr_t img = mem::image_base();
  char buf[24];
  for (USHORT k = 0; k < n; ++k) {
    const uintptr_t x = reinterpret_cast<uintptr_t>(frames[k]);
    if (x > img && x < img + 0x9000000) {
      sprintf_s(buf, " +0x%llx", (unsigned long long)(x - img));
      out += buf;
    }
  }
  return out;
}

void log_entry(const char* what, const Entry& e) {
  if (g_logged.fetch_add(1) >= 20000) return;
  RB_LOG("[aqueue] %s: %llx | %llx %llx %llx %llx", what, (unsigned long long)e[0], (unsigned long long)e[1],
         (unsigned long long)e[2], (unsigned long long)e[3], (unsigned long long)e[4]);
}

constexpr uintptr_t kAreaDestroyMgr = 0x4d8c231;  // manager table | 1 of the area-object destroy (+0x2a0d9a0)
void __fastcall hook_push(uintptr_t a, void* callable, uintptr_t a3, uintptr_t a4) {
  // Diagnostic: every push while the sync test runs, and area-object destroys always, with a stack.
  if (callable && !sync_test::in_step()) {
    const auto* w = static_cast<const uint64_t*>(callable);
    const bool area = w[0] == mem::rva(kAreaDestroyMgr);
    if ((area || sync_test::active()) && g_logged.fetch_add(1) < 20000) {
      const uint64_t h = w[1];
      RB_LOG("[aqueue] push outside a step%s: +0x%llx | %llx %llx %llx %llx (thread %lu)%s |%s", area ? " (AREA DESTROY)" : "",
             (unsigned long long)(w[0] - mem::rva(0)), (unsigned long long)w[1], (unsigned long long)w[2],
             (unsigned long long)w[3], (unsigned long long)w[4], GetCurrentThreadId(),
             sync_test::active() ? ", sync test on" : "", stack_str().c_str());
      (void)h;
    }
  }
  if (callable && sync_test::in_step()) {
    Entry e;
    std::memcpy(e.data(), callable, kEntry);  // the callable has the entry's layout; push moves from it
    char ph;
    {
      std::lock_guard lock(g_m);
      ph = g_phase;
      if (ph == 'A') g_a.push_back(e), ++g_st.pushes_a;
      else if (ph == 'B') g_b.push_back(e), ++g_st.pushes_b;
    }
    if (ph && g_logged.fetch_add(1) < 20000)
      RB_LOG("[aqueue] push in pass %c: %llx | %llx %llx %llx %llx (thread %lu) |%s", ph, (unsigned long long)e[0],
             (unsigned long long)e[1], (unsigned long long)e[2], (unsigned long long)e[3], (unsigned long long)e[4],
             GetCurrentThreadId(), stack_str().c_str());
  }
  g_push(a, callable, a3, a4);
}

// Diagnostic: the area handle release (+0x29f9100: state int at +8, 0 = queue the object's
// destruction, -1 = done; object at +0x10; flag byte at +0x18) and the direct destroy queuer
// (+0x29f9510), with the handle's state and a stack.
constexpr uintptr_t kRvaHandleRelease = 0x29f9100, kRvaQueueDestroy = 0x29f9510;
constexpr uint8_t kHandleReleasePrologue[14] = {0x48, 0x8B, 0xC4, 0x56, 0x57, 0x41, 0x56,
                                                0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
constexpr uint8_t kQueueDestroyPrologue[14] = {0x40, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00,
                                               0x00, 0x00, 0x48, 0xC7, 0x44, 0x24, 0x40};
using Fn1_t = void(__fastcall*)(uintptr_t);
Fn1_t g_handle_release = nullptr, g_queue_destroy = nullptr;
const char* step_state() {
  if (!sync_test::active()) return "plain";
  if (!sync_test::in_step()) return "between steps";
  return g_phase == 'A' ? "in pass A" : g_phase == 'B' ? "in pass B" : "in a step";
}
void __fastcall hook_handle_release(uintptr_t h) {
  const int st0 = h ? *reinterpret_cast<const int*>(h + 8) : 0;
  if (st0 == 0x10) {  // waiting (polled every tick): nothing new
    g_handle_release(h);
    return;
  }
  if (h && g_logged.fetch_add(1) < 20000)
    RB_LOG("[aqueue] handle release %llx: state %d, object %llx, flag %u (thread %lu, %s) |%s", (unsigned long long)h,
           *reinterpret_cast<const int*>(h + 8), (unsigned long long)*reinterpret_cast<const uintptr_t*>(h + 0x10),
           *reinterpret_cast<const uint8_t*>(h + 0x18), GetCurrentThreadId(), step_state(), stack_str().c_str());
  g_handle_release(h);
  if (h && g_logged.load() < 20000)
    RB_LOG("[aqueue]   handle %llx after: state %d", (unsigned long long)h, *reinterpret_cast<const int*>(h + 8));
}
void __fastcall hook_queue_destroy(uintptr_t p) {
  if (p && g_logged.fetch_add(1) < 20000)
    RB_LOG("[aqueue] queue destroy direct: %llx %llx (thread %lu, %s) |%s",
           (unsigned long long)*reinterpret_cast<const uintptr_t*>(p),
           (unsigned long long)*reinterpret_cast<const uintptr_t*>(p + 8), GetCurrentThreadId(), step_state(),
           stack_str().c_str());
  g_queue_destroy(p);
}

// Diagnostic: area task object (vtable +0x4d90450, 0x1b0) construction/destruction and the
// constructors of its destroy task (vtable +0x4d8c2f0), with this/args, phase and a stack.
struct Watched {
  uintptr_t rva;
  uint8_t pro[12];
  const char* name;
};
constexpr Watched kWatched[] = {
    {0x3a13d20, {0x48, 0x89, 0x4c, 0x24, 0x08, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xec}, "area object ctor"},
    {0x3a13330, {0x48, 0x89, 0x4c, 0x24, 0x08, 0x55, 0x56, 0x57, 0x48, 0x83, 0xec, 0x50}, "area object dtor"},
    {0x29f9600, {0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7}, "destroy task ctor"},
    {0x2a0f810, {0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7}, "destroy task make 1"},
    {0x2a0fca0, {0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48}, "destroy task make 2"},
    {0x2a0ea90, {0x48, 0x89, 0x54, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7}, "destroy task make 3"},
    {0x2a0c820, {0x4c, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48}, "destroy task make 4"},
    {0x2a0a9d0, {0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x48}, "destroy task make 5"},
    {0x2a06660, {0x4c, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48}, "destroy task make 6"},
};
constexpr size_t kWatched_n = sizeof(kWatched) / sizeof(kWatched[0]);
using Gen_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Gen_t g_gen[kWatched_n] = {};
template <size_t I>
uintptr_t __fastcall gen_hook(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6) {
  if (g_logged.fetch_add(1) < 20000)
    RB_LOG("[aqueue] %s: %llx %llx %llx (thread %lu, %s) |%s", kWatched[I].name, (unsigned long long)a1,
           (unsigned long long)a2, (unsigned long long)a3, GetCurrentThreadId(), step_state(), stack_str().c_str());
  if constexpr (I == 1) area_task::on_end(a1);
  const uintptr_t r = g_gen[I](a1, a2, a3, a4, a5, a6);
  if constexpr (I == 0) area_task::on_made(a1);
  if constexpr (I >= 3) if (g_logged.load() < 20000)  // make_shared style: returns the control block
    RB_LOG("[aqueue]   %s returned %llx", kWatched[I].name, (unsigned long long)r);
  return r;
}
template <size_t... I>
void install_watched(std::index_sequence<I...>) {
  void* detours[] = {reinterpret_cast<void*>(&gen_hook<I>)...};
  for (size_t i = 0; i < kWatched_n; ++i) {
    if (!build::prologue_matches(kWatched[i].rva, kWatched[i].pro, sizeof(kWatched[i].pro), kWatched[i].name)) continue;
    void* t = reinterpret_cast<void*>(mem::rva(kWatched[i].rva));
    if (MH_CreateHook(t, detours[i], reinterpret_cast<void**>(&g_gen[i])) == MH_OK) rb::hooking::enable(t);
  }
}

// Takes every entry out of the live queue (bitwise: ownership moves to the copies). Lock held.
std::vector<Entry> take_all(uintptr_t a) {
  const uintptr_t b = at<uintptr_t>(a + kOffQueue), e = at<uintptr_t>(a + kOffQueue + 8);
  std::vector<Entry> out(b && e > b ? (e - b) / kEntry : 0);
  if (!out.empty()) {
    std::memcpy(out.data(), reinterpret_cast<void*>(b), out.size() * kEntry);
    std::memset(reinterpret_cast<void*>(b), 0, out.size() * kEntry);
    at<uintptr_t>(a + kOffQueue + 8) = b;
  }
  return out;
}

// Queues entries through the game's push (it grows the vector), then moves them to the front.
void queue_front(uintptr_t a, const std::vector<Entry>& v) {
  if (v.empty()) return;
  for (const auto& e : v) {
    Entry tmp = e;
    g_push(a, tmp.data(), 0, 0);
  }
  Lock lock(a);
  std::vector<Entry> all = take_all(a);
  if (all.size() < v.size()) return;  // someone drained meanwhile; leave it
  std::vector<Entry> order(all.end() - v.size(), all.end());
  order.insert(order.end(), all.begin(), all.end() - v.size());
  const uintptr_t b = at<uintptr_t>(a + kOffQueue);
  std::memcpy(reinterpret_cast<void*>(b), order.data(), order.size() * kEntry);
  at<uintptr_t>(a + kOffQueue + 8) = b + order.size() * kEntry;
}

void __fastcall hook_drain(uintptr_t a, uintptr_t ctx) {
  char ph;
  {
    std::lock_guard lock(g_m);
    ph = sync_test::in_step() && !g_net ? g_phase : 0;
  }
  if (ph == 'A' && a == g_app) {
    // Pass A doesn't run them: its effects (objects outside the battle heap destroyed, references
    // dropped) can't be rolled back; pass B runs them.
    std::vector<Entry> v;
    {
      Lock lock(a);
      v = take_all(a);
    }
    if (!v.empty()) {
      for (const auto& e : v) log_entry("pass A's drain sets aside", e);
      std::lock_guard lock(g_m);
      g_q0.insert(g_q0.end(), v.begin(), v.end());
      g_st.set_aside += v.size();
    }
  } else if (ph == 'B' && a == g_app) {
    // Entries pass B pushed again that the load had queued from pass A's drain: run once.
    std::vector<Entry> restored, b;
    {
      std::lock_guard lock(g_m);
      restored.swap(g_restored);
      b = g_b;
    }
    if (!restored.empty() && !b.empty()) {
      Lock lock(a);
      for (const auto& r : restored) {
        bool pushed_again = false;
        for (const auto& x : b) pushed_again |= x == r;
        if (!pushed_again) continue;
        const uintptr_t qb = at<uintptr_t>(a + kOffQueue);
        uintptr_t qe = at<uintptr_t>(a + kOffQueue + 8);
        for (uintptr_t p = qb; p < qe; p += kEntry) {
          if (std::memcmp(reinterpret_cast<void*>(p), r.data(), kEntry) != 0) continue;
          std::memmove(reinterpret_cast<void*>(p), reinterpret_cast<void*>(p + kEntry), qe - p - kEntry);
          qe -= kEntry;
          std::memset(reinterpret_cast<void*>(qe), 0, kEntry);
          ++g_st.b_dupes;
          log_entry("pass B pushed a requeued entry again; one copy dropped", r);
          break;
        }
        at<uintptr_t>(a + kOffQueue + 8) = qe;
      }
    }
  }
  g_drain(a, ctx);
}

// Puts the held entries back (the frame after the replayed one runs them, as plain play would),
// except those pass B pushed again.
void put_back() {
  std::vector<Entry> held, b, q0;
  {
    std::lock_guard lock(g_m);
    held.swap(g_held);
    b.swap(g_b);
    q0.swap(g_q0);
    g_restored.clear();
  }
  if (!q0.empty() && app() == g_app && g_app) {
    queue_front(g_app, q0);  // pass B never came: they're still owed a run
    g_st.requeued += q0.size();
    RB_LOG("[aqueue] %zu entries pass A set aside requeued (no load followed)", q0.size());
  }
  if (held.empty()) return;
  const uintptr_t a = app();
  if (!a || a != g_app) {
    RB_LOG("[aqueue] app object changed: %zu held entries dropped", held.size());
    return;
  }
  for (auto& e : held) {
    bool dupe = false;
    for (auto& x : b)
      if (x == e) {
        x[0] = ~0ull;  // used up
        dupe = true;
        break;
      }
    if (dupe) {
      ++g_st.dropped_dupe;
      log_entry("pass B pushed it again; held copy dropped", e);
      continue;
    }
    Entry tmp = e;
    g_push(a, tmp.data(), 0, 0);
    ++g_st.put_back;
    log_entry("put back", e);
  }
}
}  // namespace

bool install() {
  if (!build::supported() || !build::prologue_matches(kRvaPush, kPushPrologue, sizeof(kPushPrologue), "app queue push"))
    return false;
  void* t = reinterpret_cast<void*>(mem::rva(kRvaPush));
  g_active = MH_CreateHook(t, reinterpret_cast<void*>(&hook_push), reinterpret_cast<void**>(&g_push)) == MH_OK &&
             rb::hooking::enable(t) == MH_OK;
  if (g_active) {
    if (!build::prologue_matches(kRvaDrain, kDrainPrologue, sizeof(kDrainPrologue), "app queue drain")) {
      g_active = false;
    } else {
      void* d = reinterpret_cast<void*>(mem::rva(kRvaDrain));
      g_active = MH_CreateHook(d, reinterpret_cast<void*>(&hook_drain), reinterpret_cast<void**>(&g_drain)) == MH_OK &&
                 rb::hooking::enable(d) == MH_OK;
    }
    if (!g_active) MH_DisableHook(t);
  }
  RB_LOG("[aqueue] app deferred-callback queue hooks %s", g_active ? "ok" : "FAILED");
  install_watched(std::make_index_sequence<kWatched_n>{});
  if (build::prologue_matches(kRvaHandleRelease, kHandleReleasePrologue, sizeof(kHandleReleasePrologue), "area handle release")) {
    void* h = reinterpret_cast<void*>(mem::rva(kRvaHandleRelease));
    if (MH_CreateHook(h, reinterpret_cast<void*>(&hook_handle_release), reinterpret_cast<void**>(&g_handle_release)) == MH_OK)
      rb::hooking::enable(h);
  }
  if (build::prologue_matches(kRvaQueueDestroy, kQueueDestroyPrologue, sizeof(kQueueDestroyPrologue), "queue destroy")) {
    void* q = reinterpret_cast<void*>(mem::rva(kRvaQueueDestroy));
    if (MH_CreateHook(q, reinterpret_cast<void*>(&hook_queue_destroy), reinterpret_cast<void**>(&g_queue_destroy)) == MH_OK)
      rb::hooking::enable(q);
  }
  return g_active;
}

void save() {
  if (!g_active) return;
  put_back();
  std::lock_guard lock(g_m);
  g_a.clear();
  g_b.clear();
  g_app = app();
  g_phase = 'A';
}

void load() {
  if (!g_active) return;
  std::vector<Entry> a_pushed;
  {
    std::lock_guard lock(g_m);
    a_pushed.swap(g_a);
    g_b.clear();
    g_phase = 'B';
  }
  const uintptr_t ap = app();
  if (!ap || ap != g_app) return;
  std::vector<Entry> taken;
  size_t live = 0, missing = 0;
  {
    Lock lock(ap);
    const uintptr_t b = at<uintptr_t>(ap + kOffQueue);
    uintptr_t e = at<uintptr_t>(ap + kOffQueue + 8);
    live = b && e > b ? (e - b) / kEntry : 0;
    for (const auto& want : a_pushed) {
      bool found = false;
      for (uintptr_t p = b; p < e; p += kEntry) {
        if (std::memcmp(reinterpret_cast<void*>(p), want.data(), kEntry) != 0) continue;
        // Out of the queue without running or destroying it (the held copy owns it now).
        std::memmove(reinterpret_cast<void*>(p), reinterpret_cast<void*>(p + kEntry), e - p - kEntry);
        e -= kEntry;
        std::memset(reinterpret_cast<void*>(e), 0, kEntry);
        taken.push_back(want);
        found = true;
        break;
      }
      if (!found) ++missing;  // pass A's own task 1 ran it already
    }
    at<uintptr_t>(ap + kOffQueue + 8) = e;
  }
  g_st.held += taken.size();
  g_st.not_found += missing;
  for (const auto& t : taken) log_entry("load holds pass A's entry", t);
  if (!a_pushed.empty() && g_logged.load() < 20000)
    RB_LOG("[aqueue] load: %zu live entries, %zu pushed in pass A: %zu held, %zu set aside by its drain", live, a_pushed.size(),
           taken.size(), missing);
  std::vector<Entry> q0;
  {
    std::lock_guard lock(g_m);
    g_held.insert(g_held.end(), taken.begin(), taken.end());
    q0.swap(g_q0);
  }
  if (!q0.empty()) {
    queue_front(ap, q0);
    g_st.requeued += q0.size();
    if (g_logged.fetch_add(1) < 20000) RB_LOG("[aqueue] load queues %zu entries pass A's drain set aside, for pass B", q0.size());
    std::lock_guard lock(g_m);
    g_restored = std::move(q0);
  }
}

void close() {
  if (!g_active) return;
  put_back();
  std::lock_guard lock(g_m);
  g_a.clear();
  g_b.clear();
  g_phase = 0;
}

void set_net(bool on) {
  std::lock_guard lock(g_m);
  g_net = on;
}

void log_stats() {
  RB_LOG("[aqueue] pushes in steps: %llu in pass A, %llu in pass B; %llu of A's held at loads, %llu put back, "
         "%llu dropped (B pushed them again), %llu ran in A's own drain; drains: %llu set aside in A, %llu requeued, "
         "%llu B re-pushes dropped",
         static_cast<unsigned long long>(g_st.pushes_a), static_cast<unsigned long long>(g_st.pushes_b),
         static_cast<unsigned long long>(g_st.held), static_cast<unsigned long long>(g_st.put_back),
         static_cast<unsigned long long>(g_st.dropped_dupe), static_cast<unsigned long long>(g_st.not_found), static_cast<unsigned long long>(g_st.set_aside),
         static_cast<unsigned long long>(g_st.requeued), static_cast<unsigned long long>(g_st.b_dupes));
}
}  // namespace rb::app_queue
