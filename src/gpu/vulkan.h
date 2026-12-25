// FFmpeg's Vulkan device, and copies between its frames and the token frames of mvtools on the GPU.
#pragma once

#include "core/engine.h"
#include "gpu/mvtools_gpu.h"

extern "C" {
#include <libavutil/buffer.h>
}

#include <memory>

namespace lavfi {

struct BufferUnref {
  void operator()(AVBufferRef* b) const { av_buffer_unref(&b); }
};
using BufferPtr = std::unique_ptr<AVBufferRef, BufferUnref>;

// One device per process while any filter uses it.
class VulkanDevice {
 public:
  static std::shared_ptr<VulkanDevice> get();
  virtual ~VulkanDevice() = default;
  virtual AVBufferRef* ref() const = 0;  // AVHWDeviceContext
  // a pool of Vulkan frames for pictures of this format
  BufferPtr frames(AVPixelFormat sw_format, int width, int height) const;
  // a system memory frame -> a new Vulkan frame of the pool (with the properties of the other)
  static FramePtr upload(AVBufferRef* frames, const AVFrame* f);
};

// the token format of pictures; false when tokens cannot hold them (RGB, alpha, float, too narrow, ...)
bool token_format(AVPixelFormat sw_format, int width, int height, TokenFormat& f);

// Copies pictures of one format through a buffer that both devices see. Returns when the GPU has finished.
// One call at a time.
class TokenExchange {
 public:
  static std::unique_ptr<TokenExchange> create(std::shared_ptr<VulkanDevice> dev, AVPixelFormat sw_format, int width,
                                               int height);
  virtual ~TokenExchange() = default;
  virtual TokenHeader to_token(const AVFrame* vulkan_frame, unsigned long long producer, int n) = 0;
  // host: for the producer of a token that has to be made again
  virtual FramePtr from_token(const TokenHeader& h, AVBufferRef* frames, void* host) = 0;
};

}  // namespace lavfi
