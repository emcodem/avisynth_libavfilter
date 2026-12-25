#include "gpu/mvtools_gpu.h"

#include "core/engine.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <memory>
#include <mutex>

namespace lavfi {

namespace {

constexpr int kApi = 44, kTokenAbi = 1;  // the exchange calls have no version of their own: exactly this API
constexpr wchar_t kName[] = L"mvtools_gpu.dll";

std::wstring folder_of(HMODULE m) {
  wchar_t p[4096];
  const DWORD n = GetModuleFileNameW(m, p, 4096);
  const std::wstring s(p, n);
  return s.substr(0, s.find_last_of(L'\\') + 1);
}

HMODULE load() {
  // already in use by the mvtools plugins: a second copy would have another frame registry
  if (HMODULE m = GetModuleHandleW(kName)) return m;
  // else the copy the loaded mvtools plugins are going to use, then the one next to this plugin
  for (const wchar_t* p : {L"mvtools2.dll", L"cudafilters.dll", L"CudaConvolution.dll", L"nvencmv.dll"})
    if (HMODULE m = GetModuleHandleW(p))
      if (HMODULE g = LoadLibraryExW((folder_of(m) + kName).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return g;
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&kTokenAbi), &self);
  return LoadLibraryExW((folder_of(self) + kName).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

}  // namespace

const MvtoolsGpu* MvtoolsGpu::find(std::string* why) {
  static std::mutex m;
  static std::unique_ptr<MvtoolsGpu> lib;
  std::lock_guard<std::mutex> l(m);
  if (lib) return lib.get();
  const auto fail = [&](const std::string& s) {
    if (why) *why = s;
    return nullptr;
  };
  HMODULE dll = load();  // (stays loaded)
  if (!dll) return fail("mvtools_gpu.dll was not found: load mvtools2.dll or cudafilters.dll before, or put it next to avslavfi.dll");
  const auto version = reinterpret_cast<int (*)()>(GetProcAddress(dll, "mvcuda_api_version"));
  const auto abi = reinterpret_cast<int (*)()>(GetProcAddress(dll, "mvcuda_token_abi"));
  if (!version || !abi || version() != kApi || abi() != kTokenAbi)
    return fail("mvtools_gpu.dll has API version " + std::to_string(version ? version() : 0) + ", this plugin needs " +
                std::to_string(kApi));
  auto r = std::make_unique<MvtoolsGpu>();
  const auto get = [&](auto& f, const char* name) {
    f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(GetProcAddress(dll, name));
    return f != nullptr;
  };
  if (!get(r->device_list, "mvcuda_device_list") || !get(r->ext_open, "mvcuda_ext_open") ||
      !get(r->ext_close, "mvcuda_ext_close") || !get(r->from_ext, "mvcuda_frame_from_ext") ||
      !get(r->to_ext, "mvcuda_frame_to_ext") || !get(r->producer_register, "mvcuda_producer_register") ||
      !get(r->producer_unregister, "mvcuda_producer_unregister") || !get(r->regenerate, "mvcuda_token_regenerate") ||
      !get(r->pin, "mvcuda_token_pin") || !get(r->unpin, "mvcuda_token_unpin"))
    return fail("mvtools_gpu.dll lacks the functions for sharing frames");
  lib = std::move(r);
  return lib.get();
}

const MvtoolsGpu& MvtoolsGpu::get() {
  std::string why;
  const MvtoolsGpu* g = find(&why);
  if (!g) throw Error("GPU token frames need the mvtools GPU library: " + why);
  return *g;
}

}  // namespace lavfi
