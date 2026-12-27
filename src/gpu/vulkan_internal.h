// What the files in this folder share.
#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "gpu/vulkan.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

namespace lavfi {

void check(const char* what, VkResult r);  // throws

#define LAVFI_VK_FUNCTIONS(F)                                                                                        \
  F(GetDeviceQueue2) F(CreateCommandPool) F(DestroyCommandPool) F(AllocateCommandBuffers) F(BeginCommandBuffer)      \
  F(EndCommandBuffer) F(ResetCommandPool) F(CmdPipelineBarrier2) F(CmdCopyImageToBuffer) F(CmdCopyBufferToImage)     \
  F(QueueSubmit2) F(CreateFence) F(DestroyFence) F(ResetFences) F(WaitForFences) F(CreateBuffer) F(DestroyBuffer)    \
  F(GetBufferMemoryRequirements) F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) F(GetMemoryWin32HandleKHR)

class Device : public VulkanDevice {
 public:
  explicit Device(const char* which);  // FFmpeg's device string, null: its choice
  AVBufferRef* ref() const override { return dev_.get(); }
  uint32_t memory_type(uint32_t bits) const;  // in device memory

  GpuId id;
  AVHWDeviceContext* ctx = nullptr;
  AVVulkanDeviceContext* vk = nullptr;
  uint32_t family = UINT32_MAX;
  VkQueue queue = VK_NULL_HANDLE;
#define F(n) PFN_vk##n n = nullptr;
  LAVFI_VK_FUNCTIONS(F)
#undef F

 private:
  BufferPtr dev_;
};

struct BufferPlane {
  VkBuffer buffer;
  VkDeviceSize offset;
  uint32_t pitch;
};

// Copies between Vulkan frames of one format and buffers in shared memory, and waits for it. One call at a time.
class FrameCopy {
 public:
  FrameCopy(std::shared_ptr<Device> dev, AVPixelFormat sw_format, int width, int height);
  ~FrameCopy();
  FrameCopy(const FrameCopy&) = delete;
  FrameCopy& operator=(const FrameCopy&) = delete;
  void run(const AVFrame* f, const BufferPlane planes[4], bool to_buffer);

  int planes = 0, bytes = 0;  // bytes: per sample
  uint32_t width[4] = {}, height[4] = {};

 private:
  void barrier(const BufferPlane planes[4], bool acquire, bool write, int images, const VkImageMemoryBarrier2* ib);

  std::shared_ptr<Device> dev_;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
};

}  // namespace lavfi
