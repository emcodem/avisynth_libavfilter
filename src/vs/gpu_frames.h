// VapourSynth's own GPU frames (Vulkan): R82 and newer, API 4.3. VapourSynth and FFmpeg have a Vulkan device each, on the
// same GPU: VapourSynth exports the memory of its planes, FFmpeg's device imports it and copies.
#pragma once

#include <VapourSynth4.h>

#include "gpu/vulkan.h"

#include <atomic>
#include <memory>
#include <string>

struct VSVULKANAPI;
struct VSGPUMemoryReservation;

namespace lavfi {

// FFmpeg's planes are G, B, R, VapourSynth's R, G, B
inline int vs_plane(int ffmpeg_plane, const VSVideoFormat& f) {
  return f.colorFamily == cfRGB ? (ffmpeg_plane + 1) % 3 : ffmpeg_plane;
}

// Shared by all filters of a core that use GPU frames; gone with the last of them, so before the core.
class GpuCore {
 public:
  // null: this VapourSynth has no GPU frames for us, `why` says the reason
  static std::shared_ptr<GpuCore> get(VSCore* core, const VSAPI* api, std::string& why);
  GpuCore(VSCore* core, const VSAPI* api, std::shared_ptr<VulkanDevice> dev);
  ~GpuCore();
  GpuCore(const GpuCore&) = delete;
  GpuCore& operator=(const GpuCore&) = delete;

  const std::shared_ptr<VulkanDevice> device;
  std::unique_ptr<SharedCopy> copier(AVPixelFormat sw_format, int width, int height) const;
  // an input frame that has come, for read(); once per request
  const VSFrame* take(int n, VSNode* node, VSFrameContext* ctx) const;
  void read(const VSFrame* from, SharedCopy& copy, AVFrame* to);
  // a new GPU frame with this picture and the properties of `origin` (may be null)
  VSFrame* write(const AVFrame* from, SharedCopy& copy, const VSVideoInfo& vi, const VSFrame* origin);

 private:
  struct Planes;
  void account();

  VSCore* const core_;
  const VSAPI* const api_;
  const VSVULKANAPI* const vk_;
  const std::shared_ptr<SharedMemory> memory_;
  VSGPUMemoryReservation* reserved_ = nullptr;
  std::atomic<uint64_t> declared_{0};
};

}  // namespace lavfi
