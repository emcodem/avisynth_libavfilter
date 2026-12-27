// FFmpeg's Vulkan device, and copies between its frames and memory that another Vulkan device of the same GPU made.
#pragma once

#include "core/engine.h"

extern "C" {
#include <libavutil/buffer.h>
}

#include <cstdint>
#include <memory>
#include <string>

namespace lavfi {

struct BufferUnref {
  void operator()(AVBufferRef* b) const { av_buffer_unref(&b); }
};
using BufferPtr = std::unique_ptr<AVBufferRef, BufferUnref>;

struct GpuId {
  unsigned char uuid[16];  // VkPhysicalDeviceIDProperties::deviceUUID
  std::string name;
};

// One device per GPU and process while any filter uses it.
class VulkanDevice {
 public:
  // null: any GPU
  static std::shared_ptr<VulkanDevice> get(const GpuId* gpu = nullptr);
  virtual ~VulkanDevice() = default;
  virtual AVBufferRef* ref() const = 0;  // AVHWDeviceContext
  // a pool of Vulkan frames for pictures of this format
  BufferPtr frames(AVPixelFormat sw_format, int width, int height) const;
  // a system memory frame -> a new Vulkan frame of the pool (with the properties of the other)
  static FramePtr upload(AVBufferRef* frames, const AVFrame* f);
  // a new frame of the pool, without a picture
  static FramePtr empty(AVBufferRef* frames);
};

// A plane in memory that was exported as an opaque handle.
struct SharedPlane {
  uint64_t memory_id;  // of the allocation: never used twice by its owner
  void* handle;        // stays the caller's
  uint64_t memory_size;
  uint32_t memory_type;
  uint64_t offset;
  uint32_t pitch;
};

// Memory of one other device, imported here; kept for the next frames.
class SharedMemory {
 public:
  static std::shared_ptr<SharedMemory> create(std::shared_ptr<VulkanDevice> dev);
  virtual ~SharedMemory() = default;
  virtual uint64_t bytes() const = 0;  // imported now
};

// Copies pictures of one format between Vulkan frames and shared planes (in FFmpeg's order). Returns when the GPU has
// finished. One call at a time.
class SharedCopy {
 public:
  static std::unique_ptr<SharedCopy> create(std::shared_ptr<SharedMemory> memory, AVPixelFormat sw_format, int width,
                                            int height);
  virtual ~SharedCopy() = default;
  virtual void read(const SharedPlane planes[4], AVFrame* to) = 0;
  virtual void write(const AVFrame* from, const SharedPlane planes[4]) = 0;
};

}  // namespace lavfi
