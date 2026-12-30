// Forwards the dxgi.dll exports to the real System32 copy.
// Windows searches the exe's folder first, so placing our build there as dxgi.dll
// gets us loaded on a stock install with no other loader. The game imports
// CreateDXGIFactory and CreateDXGIFactory2 from dxgi; the rest are here for completeness.
//
// The real DLL is loaded lazily on first use, never from DllMain (loader lock).
// It is loaded by full System32 path, so the forwarder can't resolve back to us.

#include <windows.h>

#include <string>

namespace {
HMODULE g_real = nullptr;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK load_real(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t sys[MAX_PATH];
  const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return TRUE;
  std::wstring path(sys, n);
  path += L"\\dxgi.dll";
  g_real = LoadLibraryW(path.c_str());  // full path, so it can't resolve to us
  return TRUE;
}

template <class Fn>
Fn real(const char* name) {
  InitOnceExecuteOnce(&g_once, load_real, nullptr, nullptr);
  return g_real ? reinterpret_cast<Fn>(GetProcAddress(g_real, name)) : nullptr;
}
}  // namespace

extern "C" {

HRESULT WINAPI proxy_CreateDXGIFactory(REFIID riid, void** out) {
  using Fn = HRESULT(WINAPI*)(REFIID, void**);
  auto fn = real<Fn>("CreateDXGIFactory");
  return fn ? fn(riid, out) : E_FAIL;
}

HRESULT WINAPI proxy_CreateDXGIFactory1(REFIID riid, void** out) {
  using Fn = HRESULT(WINAPI*)(REFIID, void**);
  auto fn = real<Fn>("CreateDXGIFactory1");
  return fn ? fn(riid, out) : E_FAIL;
}

HRESULT WINAPI proxy_CreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
  using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
  auto fn = real<Fn>("CreateDXGIFactory2");
  return fn ? fn(flags, riid, out) : E_FAIL;
}

HRESULT WINAPI proxy_DXGIGetDebugInterface1(UINT flags, REFIID riid, void** out) {
  using Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
  auto fn = real<Fn>("DXGIGetDebugInterface1");
  return fn ? fn(flags, riid, out) : E_FAIL;
}

HRESULT WINAPI proxy_DXGIDeclareAdapterRemovalSupport() {
  auto fn = real<HRESULT(WINAPI*)()>("DXGIDeclareAdapterRemovalSupport");
  return fn ? fn() : E_FAIL;
}

}  // extern "C"
