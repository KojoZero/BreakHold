// Forwards the dinput8.dll exports to the real System32 copy.
// Windows searches the exe's folder first, so placing our build there as dinput8.dll
// gets us loaded on a stock install with no other loader.
//
// The real DLL is loaded lazily on first use, never from DllMain (loader lock).

#include <windows.h>
#include <unknwn.h>

#include <string>

namespace {
HMODULE g_real = nullptr;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK load_real(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t sys[MAX_PATH];
  const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return TRUE;
  std::wstring path(sys, n);
  path += L"\\dinput8.dll";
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

HRESULT WINAPI proxy_DirectInput8Create(HINSTANCE inst, DWORD version, REFIID riid, LPVOID* out,
                                        LPUNKNOWN outer) {
  using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
  auto fn = real<Fn>("DirectInput8Create");
  return fn ? fn(inst, version, riid, out, outer) : E_FAIL;
}

HRESULT WINAPI proxy_DllCanUnloadNow() {
  auto fn = real<HRESULT(WINAPI*)()>("DllCanUnloadNow");
  return fn ? fn() : S_FALSE;
}

HRESULT WINAPI proxy_DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* out) {
  auto fn = real<HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*)>("DllGetClassObject");
  return fn ? fn(clsid, riid, out) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI proxy_DllRegisterServer() {
  auto fn = real<HRESULT(WINAPI*)()>("DllRegisterServer");
  return fn ? fn() : E_FAIL;
}

HRESULT WINAPI proxy_DllUnregisterServer() {
  auto fn = real<HRESULT(WINAPI*)()>("DllUnregisterServer");
  return fn ? fn() : E_FAIL;
}

const void* WINAPI proxy_GetdfDIJoystick() {
  auto fn = real<const void*(WINAPI*)()>("GetdfDIJoystick");
  return fn ? fn() : nullptr;
}

}  // extern "C"
