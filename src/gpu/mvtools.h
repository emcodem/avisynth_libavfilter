// The GPU frames of the mvtools plugins, by their public interface (third_party/mvtools/mvgpu_frames.h): an ordinary
// AviSynth frame with a mark in it, the picture is in GPU memory, held by mvtools.
#pragma once

#include "gpu/vulkan.h"

#include <mvgpu_frames.h>

#include <memory>
#include <string>

namespace lavfi {

// The library the mvtools plugins of this process use, or the one next to this plugin; null: none, or of another version.
const MvgpuApi* find_mvtools(std::string* why = nullptr);
const MvgpuApi& mvtools();  // the same, throws Error instead

// the GPU mvtools uses; false: none
bool mvtools_gpu(GpuId& id);

// A mark in the first row of plane 0 (planar RGB: of R)? Throws when it is one of a kind this plugin cannot read.
bool read_mark(const void* row, size_t bytes, MvgpuFrame& f);

// Copies pictures of one format through a buffer that both devices see. Returns when the GPU has finished.
// One call at a time.
class TokenExchange {
 public:
  // environment: MVGPU_ENVIRONMENT_VAR of the script the filter is in
  static std::unique_ptr<TokenExchange> create(std::shared_ptr<VulkanDevice> dev, AVPixelFormat sw_format, int width,
                                               int height, uint64_t environment);
  virtual ~TokenExchange() = default;
  virtual MvgpuFrame to_token(const AVFrame* vulkan_frame, uint64_t producer, int n) = 0;
  // host: for the producer of a frame that has to be made again
  virtual FramePtr from_token(const MvgpuFrame& t, AVBufferRef* frames, void* host) = 0;
};

}  // namespace lavfi
