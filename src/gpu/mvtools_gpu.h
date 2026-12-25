// The GPU library of the mvtools plugins (mvtools_gpu.dll) and its token frames: the few declarations used here, copied
// from Sources/cuda/mvcuda.h (API 44). A token frame is an ordinary AviSynth frame whose first luma bytes hold a
// TokenHeader; the picture is in GPU memory, in the library's registry.
#pragma once

#include <cstdint>
#include <string>

namespace lavfi {

constexpr unsigned long long kTokenMagic = 0x4B5441445543564DULL;  // "MVCUDATK"
constexpr int kTokenLayout = 1;
constexpr int kTokenGone = -6;

struct TokenFormat {
  int width, height;
  int planes;  // 1 or 3
  int bytes_per_sample;
  int bits_per_sample;
  int x_ratio_uv, y_ratio_uv;
};
struct TokenHeader {
  unsigned long long magic;
  int layout;
  int device;
  unsigned long long token;
  unsigned long long producer;
  int frame;
  int reserved;
  TokenFormat format;
};
static_assert(sizeof(TokenFormat) == 28 && sizeof(TokenHeader) == 72);

struct ExtPlane {
  unsigned long long handle;  // always taken over by the call
  unsigned long long exporter;
  unsigned long long memory_id;
  unsigned long long memory_size;
  unsigned long long offset, size;
  long long pitch;
  unsigned memory_type;
};

struct DeviceListInfo {
  char backend[16];
  char library[64];
  char version[128];
  int chosen;
  int in_use;
  char chosen_by[160];
  char error[512];
};
struct DeviceEntry {
  char name[256];
  char pci[16];
  char driver[64];
  char unusable[192];
  int type;
  unsigned long long vram_total, vram_free;
};

struct MvtoolsGpu {
  using RegenFn = int (*)(void* user, int frame, void* env, TokenHeader* out);
  int (*device_list)(DeviceListInfo*, DeviceEntry*, int) = nullptr;
  int (*ext_open)(const unsigned char uuid[16], const char* name, const char* who, char* err, int err_len) = nullptr;
  void (*ext_close)(unsigned long long exporter) = nullptr;
  int (*from_ext)(const TokenFormat*, const ExtPlane[3], unsigned long long producer, int frame, TokenHeader*) = nullptr;
  int (*to_ext)(unsigned long long token, const TokenFormat*, const ExtPlane[3]) = nullptr;
  unsigned long long (*producer_register)(RegenFn, void* user) = nullptr;
  void (*producer_unregister)(unsigned long long) = nullptr;
  int (*regenerate)(unsigned long long producer, int frame, void* env, TokenHeader*) = nullptr;
  int (*pin)(unsigned long long token) = nullptr;
  void (*unpin)(unsigned long long token) = nullptr;

  // The library the mvtools plugins of this process use, or the one next to this plugin. Throws Error when there is
  // none or it is of another version.
  static const MvtoolsGpu& get();
  // the same, null instead of an exception
  static const MvtoolsGpu* find(std::string* why = nullptr);
};

}  // namespace lavfi
