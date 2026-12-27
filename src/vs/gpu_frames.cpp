#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "vs/gpu_frames.h"

#include <VSVulkan4.h>

#include <cstring>
#include <map>
#include <mutex>

namespace lavfi {

std::shared_ptr<GpuCore> GpuCore::get(VSCore* core, const VSAPI* api, std::string& why) {
  // R81 has API 4.3 too, but its GPU frames end up in system memory. The Vulkan table has no version of its own and its
  // layout changes, so another API version is refused.
  VSCoreInfo info;
  api->getCoreInfo(core, &info);
  if (info.core < 82) {
    why = "GPU frames need VapourSynth R82 or newer, this is R" + std::to_string(info.core);
    return nullptr;
  }
  if (const int v = api->getAPIVersion(); v != VS_MAKE_VERSION(4, 3)) {
    why = "this plugin knows the GPU frames of API 4.3 (VapourSynth R82), this VapourSynth has API " + std::to_string(v >> 16) +
          "." + std::to_string(v & 0xffff);
    return nullptr;
  }
  static std::mutex m;
  static std::map<VSCore*, std::weak_ptr<GpuCore>> cores;
  std::lock_guard<std::mutex> l(m);
  for (auto i = cores.begin(); i != cores.end();) i = i->second.expired() ? cores.erase(i) : std::next(i);
  if (const auto i = cores.find(core); i != cores.end())
    if (auto p = i->second.lock()) return p;

  VSVulkanCoreInfo vi{};
  char err[512] = "";
  if (api->getVulkanAPI()->getVulkanCoreInfo(core, &vi, err, sizeof(err))) {
    why = std::string("VapourSynth has no Vulkan device: ") + err;
    return nullptr;
  }
  if (vi.exportHandleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT) {
    why = std::string("VapourSynth cannot share the memory of ") + vi.deviceName;
    return nullptr;
  }
  GpuId id;
  std::memcpy(id.uuid, vi.deviceUUID, sizeof(id.uuid));
  id.name = vi.deviceName;
  auto p = std::make_shared<GpuCore>(core, api, VulkanDevice::get(&id));
  cores[core] = p;
  return p;
}

GpuCore::GpuCore(VSCore* core, const VSAPI* api, std::shared_ptr<VulkanDevice> dev)
    : device(std::move(dev)), core_(core), api_(api), vk_(api->getVulkanAPI()), memory_(SharedMemory::create(device)) {
  char err[256] = "";
  if (VS_GPU_IMPORT_CHARGED_AGAIN) reserved_ = vk_->reserveGPUMemory(core, 0, err, sizeof(err));  // (null: not declared)
}

GpuCore::~GpuCore() {
  if (reserved_) vk_->releaseGPUMemoryReservation(reserved_);
}

std::unique_ptr<SharedCopy> GpuCore::copier(AVPixelFormat sw_format, int width, int height) const {
  return SharedCopy::create(memory_, sw_format, width, height);
}

void GpuCore::account() {
  const uint64_t now = memory_->bytes();
  if (reserved_ && declared_.exchange(now) != now) vk_->updateGPUMemoryReservation(reserved_, static_cast<int64_t>(now));
}

// the planes of a frame, exported, in FFmpeg's order
struct GpuCore::Planes {
  SharedPlane at[4]{};
  Planes(const VSVULKANAPI& vk, const VSAPI& api, const VSFrame* f) {
    const VSVideoFormat& vf = *api.getVideoFrameFormat(f);
    for (int p = 0; p < vf.numPlanes; ++p) {
      const int v = vs_plane(p, vf);
      VSVulkanExportedMemory e{};
      char err[512] = "";
      if (vk.exportGPUPlane(f, v, &e, err, sizeof(err))) {
        close();
        throw Error(std::string("VapourSynth does not share a GPU frame: ") + err);
      }
      at[p] = {e.memoryId, reinterpret_cast<void*>(e.handle), e.memorySize, e.memoryTypeIndex, e.offset,
               static_cast<uint32_t>(api.getStride(f, v))};
    }
  }
  ~Planes() { close(); }
  Planes(const Planes&) = delete;
  Planes& operator=(const Planes&) = delete;

 private:
  void close() {
    for (SharedPlane& p : at)
      if (p.handle) CloseHandle(p.handle);
  }
};

const VSFrame* GpuCore::take(int n, VSNode* node, VSFrameContext* ctx) const {
  char err[512] = "";
  const VSFrame* f = vk_->getExportableFrameFilter(n, node, ctx, err, sizeof(err));
  if (!f) throw Error("input frame " + std::to_string(n) + ": " + err);
  return f;
}

void GpuCore::read(const VSFrame* from, SharedCopy& copy, AVFrame* to) {
  char err[512] = "";
  if (vk_->waitGPUFrame(from, err, sizeof(err))) throw Error(std::string("waiting for a GPU frame: ") + err);
  const Planes planes(*vk_, *api_, from);
  copy.read(planes.at, to);
  account();
}

VSFrame* GpuCore::write(const AVFrame* from, SharedCopy& copy, const VSVideoInfo& vi, const VSFrame* origin) {
  VSFrame* f = vk_->newGPUVideoFrame(&vi.format, vi.width, vi.height, origin, core_);
  if (!f) throw Error("VapourSynth has no memory for a GPU frame");
  try {
    const Planes planes(*vk_, *api_, f);
    copy.write(from, planes.at);
  } catch (...) {
    api_->freeFrame(f);
    throw;
  }
  account();
  return f;
}

}  // namespace lavfi
