#include "hooks/present.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <MinHook.h>

#include "core/hooking.h"

#include <atomic>
#include <cstdint>

#include "core/diagnostics.h"
#include "core/log.h"
#include "core/perf.h"

namespace rb::present {
namespace {
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
Present_t g_orig_present = nullptr;
Present1_t g_orig_present1 = nullptr;

std::atomic<bool> g_stack_requested{false};
std::atomic<uint64_t> g_presents{0};
std::atomic<bool> g_hooked{false};
std::atomic<DWORD> g_present_thread{0};

// Frame stats, only touched from the presenting thread(s); logged every ~5 s.
struct Stats {
  LARGE_INTEGER freq{}, window_start{}, last{};
  uint64_t total = 0;
  uint32_t frames = 0;
  double min_ms = 1e9, max_ms = 0;
  DWORD thread = 0;
  bool thread_changed = false;
} g_stats;

void on_present(const char* which, UINT sync, UINT flags) {
  auto& s = g_stats;
  g_presents.fetch_add(1, std::memory_order_relaxed);
  g_present_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (!s.freq.QuadPart) {
    QueryPerformanceFrequency(&s.freq);
    s.window_start = s.last = now;
    s.thread = GetCurrentThreadId();
    RB_LOG("[present] first %s(sync=%u, flags=0x%x) on thread %lu", which, sync, flags, s.thread);
    diag::log_stack("present", 2);
    return;
  }

  const double ms = static_cast<double>(now.QuadPart - s.last.QuadPart) * 1000.0 / s.freq.QuadPart;
  s.last = now;
  ++s.total;
  ++s.frames;
  if (ms < s.min_ms) s.min_ms = ms;
  if (ms > s.max_ms) s.max_ms = ms;
  if (GetCurrentThreadId() != s.thread) s.thread_changed = true;

  const double window = static_cast<double>(now.QuadPart - s.window_start.QuadPart) / s.freq.QuadPart;
  if (window >= 5.0) {
    RB_LOG("[present] %llu total | %.1f fps | frame %.2f..%.2f ms | thread %lu%s | %s sync=%u",
           static_cast<unsigned long long>(s.total), s.frames / window, s.min_ms, s.max_ms, s.thread,
           s.thread_changed ? " (CHANGED)" : "", which, sync);
    s.window_start = now;
    s.frames = 0;
    s.min_ms = 1e9;
    s.max_ms = 0;
    s.thread = GetCurrentThreadId();
    s.thread_changed = false;
  }

  if (g_stack_requested.exchange(false)) {
    RB_LOG("[present] stack at frame %llu (thread %lu):", static_cast<unsigned long long>(s.total),
           GetCurrentThreadId());
    diag::log_stack("present", 2);
  }
}

// Frame budget timers: time inside Present, the render thread's time between Presents, sim end -> Present.
std::atomic<double> g_sim_end{0};
std::atomic<double> g_frame_start{0};
double g_last_exit = 0;  // Present calls come from one thread
double budget_enter() {
  const double t = perf::now_ms();
  if (g_last_exit > 0) perf::add(perf::kPresentGap, t - g_last_exit);
  if (const double s = g_sim_end.exchange(0); s > 0) perf::add(perf::kSimToPresent, t - s);
  if (const double s = g_frame_start.exchange(0); s > 0) perf::add(perf::kTlPresent, t - s);
  return t;
}
void budget_exit(double t0) {
  g_last_exit = perf::now_ms();
  perf::add(perf::kPresentCall, g_last_exit - t0);
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
  on_present("Present", sync, flags);
  const double t0 = budget_enter();
  const HRESULT hr = g_orig_present(sc, sync, flags);
  budget_exit(t0);
  return hr;
}

HRESULT STDMETHODCALLTYPE hook_present1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                        const DXGI_PRESENT_PARAMETERS* params) {
  on_present("Present1", sync, flags);
  const double t0 = budget_enter();
  const HRESULT hr = g_orig_present1(sc, sync, flags, params);
  budget_exit(t0);
  return hr;
}

template <class T>
void release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

// Throwaway swapchain, to read the dxgi.dll vtable (the swapchain class and its Present are dxgi's, the same for
// D3D11 and D3D12 devices, with or without a window).
// A D3D11 WARP (software) device first: it doesn't load the GPU driver. The D3D12 device used before
// loaded (and on release unloaded) the NVIDIA driver on our thread while the game was starting
// D3D12 and DLSS (NGX) on its own; the ~20% boot crash in the loader (LdrpPinNodeRecurse, called by
// NGX's 160_E658700.bin) happened in that window (docs/notes/00-game-build.md).
// No window first (a composition swapchain): with a hidden window, the other PC hung here in 3 of 5 starts
// (2026-12-25), likely a deadlock with the game creating its own window and device at the same moment: a message
// sent to our window waits for our thread, which waits inside DXGI. Without a window no message is sent to us.
// The hidden window stays as the fallback.
bool find_present(void** present, void** present1) {
  HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
  if (!dxgi) return false;
  auto create_factory =
      reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  if (!create_factory) return false;

  IDXGIFactory2* factory = nullptr;
  IDXGISwapChain1* swapchain = nullptr;
  IUnknown* device = nullptr;  // D3D11 device, or the D3D12 queue (the swapchain's "device")
  ID3D12Device* device12 = nullptr;
  HWND hwnd = nullptr;
  WNDCLASSEXW wc{sizeof(wc)};
  const char* how = "none";

  if (SUCCEEDED(create_factory(IID_PPV_ARGS(&factory)))) {
    if (HMODULE d3d11 = LoadLibraryW(L"d3d11.dll")) {
      auto create11 = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11CreateDevice"));
      ID3D11Device* dev11 = nullptr;
      if (create11 && SUCCEEDED(create11(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                         &dev11, nullptr, nullptr)))
        device = dev11;
    }
    RB_LOG("[diag] startup: dummy D3D11 WARP device %s", device ? "made" : "FAILED");
    if (device) {
      DXGI_SWAP_CHAIN_DESC1 cd{};
      cd.Width = cd.Height = 8;
      cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      cd.SampleDesc.Count = 1;
      cd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      cd.BufferCount = 2;
      cd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
      cd.Scaling = DXGI_SCALING_STRETCH;  // the only one a composition swapchain takes
      cd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
      if (SUCCEEDED(factory->CreateSwapChainForComposition(device, &cd, nullptr, &swapchain))) how = "D3D11 WARP, no window";
    }
    if (!swapchain) {  // fallback: a hidden window
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = L"rb_dummy_swapchain";
      RegisterClassExW(&wc);
      hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr, wc.hInstance,
                             nullptr);
      DXGI_SWAP_CHAIN_DESC1 sd{};
      sd.Width = sd.Height = 8;
      sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      sd.SampleDesc.Count = 1;
      sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      sd.BufferCount = 2;
      sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
      if (hwnd && device && SUCCEEDED(factory->CreateSwapChainForHwnd(device, hwnd, &sd, nullptr, nullptr, &swapchain)))
        how = "D3D11 WARP, hidden window (no window FAILED)";
      if (hwnd && !swapchain) {  // last: hardware D3D12 (loads the GPU driver)
        release(device);
        HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
        auto create12 = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
        ID3D12CommandQueue* queue = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (create12 && SUCCEEDED(create12(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12))) &&
            SUCCEEDED(device12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
          device = queue;
          if (SUCCEEDED(factory->CreateSwapChainForHwnd(device, hwnd, &sd, nullptr, nullptr, &swapchain))) how = "D3D12, hidden window";
        }
      }
    }
  }
  bool ok = false;
  if (swapchain) {
    void** vtable = *reinterpret_cast<void***>(swapchain);
    *present = vtable[8];    // IDXGISwapChain::Present
    *present1 = vtable[22];  // IDXGISwapChain1::Present1
    ok = true;
  }
  // Kept, never released: releasing them unloads the WARP rasterizer (d3d10warp.dll) and ends its threads, both through
  // the loader, while the game loads its own graphics DLLs. The other PC stopped there (2026-12-25: stuck in the release
  // once, and once the loader crash at ntdll+0x7abfb 0.7 s after it, the one in docs/notes/00-game-build.md). Only a
  // failed attempt is released.
  RB_LOG("[present] dummy swapchain: %s (kept until exit)", how);
  if (!swapchain) {
    release(factory);
    release(device);
    release(device12);
    if (hwnd) DestroyWindow(hwnd);
    if (wc.lpszClassName) UnregisterClassW(wc.lpszClassName, wc.hInstance);
  }
  return ok;
}
}  // namespace

bool install() {
  void* present = nullptr;
  void* present1 = nullptr;
  if (!find_present(&present, &present1)) {
    RB_LOG("[present] could not create a dummy swapchain");
    return false;
  }
  const bool a = MH_CreateHook(present, reinterpret_cast<void*>(hook_present),
                               reinterpret_cast<void**>(&g_orig_present)) == MH_OK &&
                 rb::hooking::enable(present) == MH_OK;
  const bool b = MH_CreateHook(present1, reinterpret_cast<void*>(hook_present1),
                               reinterpret_cast<void**>(&g_orig_present1)) == MH_OK &&
                 rb::hooking::enable(present1) == MH_OK;
  RB_LOG("[present] hooks: Present %s, Present1 %s", a ? "ok" : "FAILED", b ? "ok" : "FAILED");
  g_hooked = a || b;
  return a || b;
}

void request_stack() { g_stack_requested = true; }
uint64_t count() { return g_presents.load(std::memory_order_relaxed); }
bool hooked() { return g_hooked.load(); }
unsigned long thread_id() { return g_present_thread.load(std::memory_order_relaxed); }
void note_sim_end(double t_ms) { g_sim_end = t_ms; }
void note_frame_start(double t_ms) { g_frame_start = t_ms; }
}  // namespace rb::present
