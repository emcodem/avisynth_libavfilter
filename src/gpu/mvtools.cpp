#include "gpu/vulkan_internal.h"

#include "gpu/mvtools.h"

#include <mvgpu_helper.hpp>

extern "C" {
#include <libavutil/pixdesc.h>
}

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace lavfi {

namespace {

const std::string kNeeded = "an mvtools with the public GPU interface " + std::to_string(MVGPU_VERSION >> 16) + "." +
                            std::to_string(MVGPU_VERSION & 0xffff);

// The mark of every mvtools so far, also of those without the public interface, begins with these bytes. Only to refuse
// such a frame: the rest of the mark is private.
bool begins_like_mark(const void* row, size_t bytes) {
  return bytes >= 72 && !std::memcmp(row, "MVCUDATK", 8);  // (72: the whole mark)
}

}  // namespace

const MvgpuApi* find_mvtools(std::string* why) {
  static std::mutex m;
  static std::atomic<const MvgpuApi*> api{nullptr};
  if (const MvgpuApi* a = api) return a;
  std::lock_guard<std::mutex> l(m);
  // (not mvgpu::api(): it would remember a failure, but the next script of the program may load mvtools)
  const mvgpu::detail::Loaded r;
  if (!r.api && why) *why = r.why;
  return api = r.api;
}

const MvgpuApi& mvtools() {
  std::string why;
  const MvgpuApi* a = find_mvtools(&why);
  if (!a) throw Error("GPU token frames need " + kNeeded + ": " + why);
  return *a;
}

bool mvtools_gpu(GpuId& id) {
  const MvgpuApi* a = find_mvtools();
  MvgpuDevice d{};
  d.size = sizeof(d);
  if (!a || a->device_info(&d) != MVGPU_OK) return false;
  std::memcpy(id.uuid, d.uuid, 16);
  id.name = d.name;
  return true;
}

bool read_mark(const void* row, size_t bytes, MvgpuFrame& f) {
  // (no library in the process: nobody can have made such a frame)
  if (!GetModuleHandleW(L"mvtools_gpu.dll")) return false;
  std::string why;
  const MvgpuApi* a = find_mvtools(&why);
  if (!a) {
    if (!begins_like_mark(row, bytes)) return false;
    throw Error("an input frame is a GPU frame of an mvtools that is not supported (" + why + "). Use " + kNeeded +
                ", or put CudaDownload() before this filter");
  }
  const int r = a->frame_read(row, bytes, &f);
  if (r == MVGPU_E_UNKNOWN) throw Error("an input frame is a GPU frame of an unknown version of mvtools");
  return r == 1;
}

namespace {

bool format_of(AVPixelFormat sw, int width, int height, MvgpuFormat& f) {
  const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(sw);
  const int planes = av_pix_fmt_count_planes(sw);
  if (!d || (d->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_PAL)) || d->nb_components != planes ||
      planes == 2 || d->comp[0].shift)
    return false;
  const bool rgb = d->flags & AV_PIX_FMT_FLAG_RGB;
  f = {};
  f.width = width;
  f.height = height;
  f.planes = planes;
  f.color = rgb ? MVGPU_COLOR_RGB : MVGPU_COLOR_YUV;
  f.sample_type = d->flags & AV_PIX_FMT_FLAG_FLOAT ? MVGPU_SAMPLE_FLOAT : MVGPU_SAMPLE_UINT;
  f.bits = d->comp[0].depth;
  f.bytes = d->comp[0].step;
  f.sub_x = planes >= 3 && !rgb ? d->log2_chroma_w : 0;
  f.sub_y = planes >= 3 && !rgb ? d->log2_chroma_h : 0;
  return true;
}

#define LAVFI_THEIR_FUNCTIONS(F)                                                                                      \
  F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements) F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) \
  F(CmdCopyBuffer) F(CmdPipelineBarrier)

class Exchange : public TokenExchange {
 public:
  Exchange(std::shared_ptr<Device> dev, AVPixelFormat sw, int w, int h, uint64_t environment)
      : api_(mvtools()), dev_(std::move(dev)), environment_(environment) {
    if (!format_of(sw, w, h, fmt_) || !api_.format_ok(&fmt_))
      throw Error(std::string("GPU token frames cannot hold the format ") + av_get_pix_fmt_name(sw) + " in " +
                  std::to_string(w) + "x" + std::to_string(h) + " (only planar ones, not too narrow): convert on the GPU, e.g. "
                  "libplacebo=format=yuv420p, or end the graph with hwdownload,format=" + av_get_pix_fmt_name(sw));
    copy_ = std::make_unique<FrameCopy>(dev_, sw, w, h);
    MvgpuDevice d{};
    d.size = sizeof(d);
    if (api_.device_info(&d) != MVGPU_OK) throw Error(std::string("mvtools has no GPU: ") + api_.reason());
    if (std::memcmp(d.uuid, dev_->id.uuid, 16))
      throw Error("cannot share GPU frames with mvtools: it uses another GPU (" + std::string(d.name) + ")");
    bool can = false;
    for (uint32_t i = 0; i < d.extension_count; ++i) can = can || !std::strcmp(d.extensions[i], VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
    if (!can) throw Error("cannot share GPU frames with mvtools: its Vulkan device does not import memory");
    if (!dev_->GetMemoryWin32HandleKHR) throw Error("cannot share GPU frames with mvtools: FFmpeg's Vulkan device does not export memory");
    theirs_.dev = static_cast<VkDevice>(d.device);
    theirs_.family = d.queue_family;
    const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(d.get_instance_proc_addr);
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(static_cast<VkInstance>(d.instance), "vkGetDeviceProcAddr"));
#define F(n) theirs_.n = reinterpret_cast<PFN_vk##n>(gdpa(theirs_.dev, "vk" #n));
    LAVFI_THEIR_FUNCTIONS(F)
#undef F
    try {
      make();
    } catch (...) {
      destroy();
      throw;
    }
  }
  ~Exchange() override { destroy(); }

  MvgpuFrame to_token(const AVFrame* f, uint64_t producer, int n) override {
    copy_->run(f, planes_, true);
    MvgpuRun r = job();
    r.number = n;
    r.out_format = &fmt_;
    r.producer = producer;
    MvgpuFrame out{};
    if (const int rc = api_.run(&r, &out))
      throw Error("frame " + std::to_string(n) + " could not be made a GPU token frame (code " + std::to_string(rc) + ")");
    adapt();
    return out;
  }

  FramePtr from_token(const MvgpuFrame& t, AVBufferRef* frames, void* host) override {
    if (!fits(t.format)) throw Error("an input frame is a GPU token frame of another format than its clip");
    MvgpuRun r = job();
    r.in = &t;
    r.n_in = 1;
    const int rc = mvgpu::run(&api_, r, nullptr, [&](int, MvgpuFrame& f) -> int {  // dropped: its filter makes it again
      if (!f.producer) return MVGPU_E_GONE;
      const MvgpuFrame old = f;
      const int e = api_.remake(&old, host, environment_, &f);
      return e ? e : fits(f.format) ? 0 : MVGPU_E_ARG;
    });
    if (rc == MVGPU_E_ENVIRONMENT) throw Error("a GPU token frame of another script is no longer in GPU memory: put CudaDownload() at its end");
    if (rc) throw Error("a GPU token frame could not be read (code " + std::to_string(rc) + ")");
    FramePtr f = VulkanDevice::empty(frames);
    copy_->run(f.get(), planes_, false);
    adapt();
    return f;
  }

 private:
  struct Theirs {  // mvtools' device, and the buffer there
    VkDevice dev = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
#define F(n) PFN_vk##n n = nullptr;
    LAVFI_THEIR_FUNCTIONS(F)
#undef F
  };

  // (a clip with luma only can come as a frame that has the chroma too)
  bool fits(const MvgpuFormat& t) const {
    return t.width == fmt_.width && t.height == fmt_.height && t.color == fmt_.color && t.sample_type == fmt_.sample_type &&
           t.bits == fmt_.bits && t.bytes == fmt_.bytes && t.packing == fmt_.packing &&
           (fmt_.planes == 1 ? t.planes >= 1
                             : t.planes == fmt_.planes && t.sub_x == fmt_.sub_x && t.sub_y == fmt_.sub_y);
  }
  // mvtools' number of FFmpeg's plane p: R, G, B, A, not G, B, R, A
  int their_plane(int p) const { return fmt_.color == MVGPU_COLOR_RGB && p < 3 ? (p + 1) % 3 : p; }

  MvgpuRun job() {
    MvgpuRun r{};
    r.size = sizeof(r);
    r.record = record;
    r.user = this;
    return r;
  }

  // Theirs -> buffer (an input) or buffer -> theirs (an output). In a thread of mvtools, while ours waits.
  static int record(void* user, void* command_buffer, int32_t n_in, const MvgpuImage* const* in, const MvgpuImage* out) {
    auto& e = *static_cast<Exchange*>(user);
    const auto cmd = static_cast<VkCommandBuffer>(command_buffer);
    const bool write = n_in > 0;  // the buffer
    const MvgpuImage& im = write ? *in[0] : *out;
    e.barrier(cmd, true, write);
    for (int p = 0; p < e.fmt_.planes; ++p) {
      const MvgpuPlane& t = im.plane[e.their_plane(p)];
      const BufferPlane& o = e.planes_[p];
      const VkDeviceSize row = VkDeviceSize{e.copy_->width[p]} * e.copy_->bytes;
      const uint32_t rows = e.copy_->height[p];
      e.their_pitch_[p] = t.pitch;
      e.regions_.clear();
      if (t.pitch == o.pitch) {
        e.regions_.push_back({t.offset, o.offset, VkDeviceSize{t.pitch} * (rows - 1) + row});
      } else {
        for (uint32_t y = 0; y < rows; ++y)
          e.regions_.push_back({t.offset + VkDeviceSize{t.pitch} * y, o.offset + VkDeviceSize{o.pitch} * y, row});
      }
      if (!write)
        for (VkBufferCopy& c : e.regions_) std::swap(c.srcOffset, c.dstOffset);
      const VkBuffer theirs = (VkBuffer)t.buffer;
      e.theirs_.CmdCopyBuffer(cmd, write ? theirs : e.theirs_.buffer, write ? e.theirs_.buffer : theirs,
                              static_cast<uint32_t>(e.regions_.size()), e.regions_.data());
    }
    e.barrier(cmd, false, write);
    return 0;
  }
  void barrier(VkCommandBuffer cmd, bool acquire, bool write) const {
    const VkAccessFlags access = write ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
    VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    b.srcAccessMask = acquire ? 0 : access;
    b.dstAccessMask = acquire ? access : 0;
    b.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : theirs_.family;
    b.dstQueueFamilyIndex = acquire ? theirs_.family : VK_QUEUE_FAMILY_EXTERNAL;
    b.buffer = theirs_.buffer;
    b.size = VK_WHOLE_SIZE;
    theirs_.CmdPipelineBarrier(cmd, acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                               acquire ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                               1, &b, 0, nullptr);
  }

  bool lay_out(const uint32_t pitch[4]) {
    BufferPlane b[4]{};
    VkDeviceSize size = 0;
    for (int p = 0; p < fmt_.planes; ++p) {
      if (pitch[p] % fmt_.bytes) return false;
      b[p] = {buffer_, size, pitch[p]};
      size = (size + VkDeviceSize{pitch[p]} * copy_->height[p] + 4095) & ~VkDeviceSize{4095};
    }
    if (capacity_ && size > capacity_) return false;
    std::memcpy(planes_, b, sizeof(b));
    size_ = size;
    return true;
  }
  // rows as far apart as in mvtools' frames: a plane is one piece to copy then, not one per row
  void adapt() {
    bool same = true;
    for (int p = 0; p < fmt_.planes; ++p) same = same && their_pitch_[p] == planes_[p].pitch;
    if (!same) lay_out(their_pitch_);
  }

  void make() {
    uint32_t pitch[4] = {};
    for (int p = 0; p < fmt_.planes; ++p) pitch[p] = (copy_->width[p] * copy_->bytes + 511) & ~511u;
    lay_out(pitch);
    const VkDevice d = dev_->vk->act_dev;
    const VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext};
    bi.size = capacity_ = size_;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check("vkCreateBuffer", dev_->CreateBuffer(d, &bi, dev_->vk->alloc, &buffer_));
    for (BufferPlane& p : planes_) p.buffer = buffer_;
    VkMemoryRequirements req;
    dev_->GetBufferMemoryRequirements(d, buffer_, &req);
    const VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr,
                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ex, req.size, dev_->memory_type(req.memoryTypeBits)};
    check("vkAllocateMemory", dev_->AllocateMemory(d, &ai, dev_->vk->alloc, &memory_));
    check("vkBindBufferMemory", dev_->BindBufferMemory(d, buffer_, memory_, 0));

    const VkMemoryGetWin32HandleInfoKHR hi{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, nullptr, memory_,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    HANDLE h = nullptr;
    check("vkGetMemoryWin32HandleKHR", dev_->GetMemoryWin32HandleKHR(d, &hi, &h));
    struct Close {
      HANDLE h;
      ~Close() { CloseHandle(h); }
    } close{h};  // (an import does not take it)
    check("vkCreateBuffer (mvtools)", theirs_.CreateBuffer(theirs_.dev, &bi, nullptr, &theirs_.buffer));
    const VkImportMemoryWin32HandleInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, nullptr,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, h, nullptr};
    const VkMemoryAllocateInfo ti{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &im, req.size, ai.memoryTypeIndex};
    check("vkAllocateMemory (mvtools)", theirs_.AllocateMemory(theirs_.dev, &ti, nullptr, &theirs_.memory));
    check("vkBindBufferMemory (mvtools)", theirs_.BindBufferMemory(theirs_.dev, theirs_.buffer, theirs_.memory, 0));
  }

  void destroy() {  // (nothing is queued, on neither device: every copy is waited for)
    if (theirs_.buffer) theirs_.DestroyBuffer(theirs_.dev, theirs_.buffer, nullptr);
    if (theirs_.memory) theirs_.FreeMemory(theirs_.dev, theirs_.memory, nullptr);
    if (buffer_) dev_->DestroyBuffer(dev_->vk->act_dev, buffer_, dev_->vk->alloc);
    if (memory_) dev_->FreeMemory(dev_->vk->act_dev, memory_, dev_->vk->alloc);
  }

  const MvgpuApi& api_;
  std::shared_ptr<Device> dev_;
  const uint64_t environment_;
  std::unique_ptr<FrameCopy> copy_;
  MvgpuFormat fmt_{};
  Theirs theirs_;
  BufferPlane planes_[4]{};
  uint32_t their_pitch_[4] = {};
  std::vector<VkBufferCopy> regions_;
  VkDeviceSize size_ = 0, capacity_ = 0;
  VkBuffer buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
};

}  // namespace

std::unique_ptr<TokenExchange> TokenExchange::create(std::shared_ptr<VulkanDevice> dev, AVPixelFormat sw_format,
                                                     int width, int height, uint64_t environment) {
  return std::make_unique<Exchange>(std::static_pointer_cast<Device>(std::move(dev)), sw_format, width, height, environment);
}

}  // namespace lavfi
