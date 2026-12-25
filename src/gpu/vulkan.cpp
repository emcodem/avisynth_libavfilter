#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "gpu/vulkan.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/pixdesc.h>
}

#include <atomic>
#include <cstring>
#include <mutex>

#pragma warning(disable : 4996)  // lock_queue: deprecated, but needed as long as FFmpeg has it

namespace lavfi {

namespace {

[[noreturn]] void fail(const char* what, int r) {
  char b[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(r, b, sizeof(b));
  throw Error(std::string("Vulkan: ") + what + ": " + b);
}
void check(const char* what, VkResult r) {
  if (r != VK_SUCCESS) throw Error(std::string("Vulkan: ") + what + " failed (VkResult " + std::to_string(r) + ")");
}

#define LAVFI_VK_FUNCTIONS(F)                                                                                        \
  F(GetDeviceQueue2) F(CreateCommandPool) F(DestroyCommandPool) F(AllocateCommandBuffers) F(BeginCommandBuffer)      \
  F(EndCommandBuffer) F(ResetCommandPool) F(CmdPipelineBarrier2) F(CmdCopyImageToBuffer) F(CmdCopyBufferToImage)     \
  F(QueueSubmit2) F(CreateFence) F(DestroyFence) F(ResetFences) F(WaitForFences) F(CreateBuffer) F(DestroyBuffer)    \
  F(GetBufferMemoryRequirements) F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) F(GetMemoryWin32HandleKHR)

class Device : public VulkanDevice {
 public:
  Device() {
    // the GPU mvtools uses or would use, when it is there
    std::string name;
    if (const MvtoolsGpu* g = MvtoolsGpu::find()) {
      DeviceListInfo info{};
      std::vector<DeviceEntry> e(16);
      const int n = g->device_list(&info, e.data(), static_cast<int>(e.size()));
      if (info.chosen >= 0 && info.chosen < n && info.chosen < static_cast<int>(e.size())) name = e[info.chosen].name;
    }
    AVBufferRef* d = nullptr;
    int r = av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VULKAN, name.empty() ? nullptr : name.c_str(), nullptr, 0);
    if (r < 0 && !name.empty()) r = av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VULKAN, nullptr, nullptr, 0);
    if (r < 0) fail("no usable device", r);
    dev_.reset(d);
    ctx = reinterpret_cast<AVHWDeviceContext*>(d->data);
    vk = static_cast<AVVulkanDeviceContext*>(ctx->hwctx);
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr"));
#define F(n) n = reinterpret_cast<PFN_vk##n>(gdpa(vk->act_dev, "vk" #n));
    LAVFI_VK_FUNCTIONS(F)
#undef F
    for (int i = 0; i < vk->nb_qf && family == UINT32_MAX; ++i)
      if (vk->qf[i].num > 0 && (vk->qf[i].flags & VK_QUEUE_COMPUTE_BIT)) family = vk->qf[i].idx;
    if (family == UINT32_MAX) throw Error("Vulkan: the device has no compute queue");
    const VkDeviceQueueInfo2 qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, nullptr, vk->queue_flags, family, 0};
    GetDeviceQueue2(vk->act_dev, &qi, &queue);
    if (!queue) throw Error("Vulkan: no queue");
  }
  AVBufferRef* ref() const override { return dev_.get(); }

  // GPU name and UUID
  void identity(std::string& name, unsigned char uuid[16]) const {
    const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2"));
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    props(vk->phys_dev, &p);
    name = p.properties.deviceName;
    std::memcpy(uuid, id.deviceUUID, 16);
  }
  uint32_t memory_type(uint32_t bits) const {
    const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceMemoryProperties"));
    VkPhysicalDeviceMemoryProperties p;
    props(vk->phys_dev, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i)
      if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    throw Error("Vulkan: no device memory for the exchange buffer");
  }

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

// ids of our memory for the library: other exporters (VapourSynth cores in mvtools_vsbridge) count from 1
unsigned long long new_exporter() {
  static std::atomic<unsigned long long> n{0x4C41564649000000ULL};  // "LAVFI"
  return ++n;
}

class Exchange : public TokenExchange {
 public:
  Exchange(std::shared_ptr<Device> dev, AVPixelFormat sw, int w, int h)
      : lib_(MvtoolsGpu::get()), dev_(std::move(dev)), exporter_(new_exporter()) {
    if (!token_format(sw, w, h, fmt_))
      throw Error(std::string("GPU token frames cannot hold the format ") + av_get_pix_fmt_name(sw) +
                  " (only planar Y / YUV 4:2:0, 4:2:2, 4:4:4 with 8 to 16 bit): convert on the GPU, e.g. "
                  "libplacebo=format=yuv420p, or end the graph with hwdownload,format=" + av_get_pix_fmt_name(sw));
    std::string name;
    unsigned char uuid[16];
    dev_->identity(name, uuid);
    char err[512] = {};
    if (lib_.ext_open(uuid, name.c_str(), "avslavfi", err, sizeof(err)))
      throw Error("cannot share GPU frames with mvtools: " + std::string(err));
    try {
      make();
    } catch (...) {
      destroy();
      throw;
    }
  }
  ~Exchange() override { destroy(); }

  TokenHeader to_token(const AVFrame* f, unsigned long long producer, int n) override {
    copy(f, true);
    ExtPlane p[3];
    planes(p);
    TokenHeader h{};
    if (const int r = lib_.from_ext(&fmt_, p, producer, n, &h))
      throw Error("frame " + std::to_string(n) + " could not be made a GPU token frame (code " + std::to_string(r) + ")");
    return h;
  }

  FramePtr from_token(const TokenHeader& h, AVBufferRef* frames, void* host) override {
    if (h.layout != kTokenLayout) throw Error("an input frame is a GPU token frame of an unknown layout");
    if (std::memcmp(&h.format, &fmt_, sizeof(fmt_)) && !(fmt_.planes == 1 && same_luma(h.format)))
      throw Error("an input frame is a GPU token frame of another format than its clip");
    ExtPlane p[3];
    planes(p);
    int r = lib_.to_ext(h.token, &fmt_, p);
    if (r == kTokenGone && h.producer) {  // dropped by the registry: its filter makes it again
      TokenHeader fresh{};
      r = lib_.regenerate(h.producer, h.frame, host, &fresh);
      if (!r && !(r = lib_.pin(fresh.token))) {
        planes(p);
        r = lib_.to_ext(fresh.token, &fmt_, p);
        lib_.unpin(fresh.token);
      }
    }
    if (r) throw Error("a GPU token frame could not be read (code " + std::to_string(r) + ")");

    FramePtr f(av_frame_alloc());
    if (!f) throw Error("out of memory");
    if ((r = av_hwframe_get_buffer(frames, f.get(), 0)) < 0) fail("no frame", r);
    copy(f.get(), false);
    return f;
  }

 private:
  bool same_luma(const TokenFormat& t) const {
    return t.width == fmt_.width && t.height == fmt_.height && t.planes == 1 &&
           t.bytes_per_sample == fmt_.bytes_per_sample && t.bits_per_sample == fmt_.bits_per_sample;
  }

  void make() {
    VkDeviceSize size = 0;
    for (int i = 0; i < fmt_.planes; ++i) {
      width_[i] = i ? (fmt_.width + fmt_.x_ratio_uv - 1) / fmt_.x_ratio_uv : fmt_.width;
      height_[i] = i ? (fmt_.height + fmt_.y_ratio_uv - 1) / fmt_.y_ratio_uv : fmt_.height;
      pitch_[i] = (static_cast<VkDeviceSize>(width_[i]) * fmt_.bytes_per_sample + 255) & ~VkDeviceSize{255};
      offset_[i] = size;
      size = (size + pitch_[i] * height_[i] + 4095) & ~VkDeviceSize{4095};
    }
    VkDevice d = dev_->vk->act_dev;
    const VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext};
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check("vkCreateBuffer", dev_->CreateBuffer(d, &bi, dev_->vk->alloc, &buffer_));
    VkMemoryRequirements req;
    dev_->GetBufferMemoryRequirements(d, buffer_, &req);
    const VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr,
                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    memory_size_ = req.size;
    memory_type_ = dev_->memory_type(req.memoryTypeBits);
    const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ex, memory_size_, memory_type_};
    check("vkAllocateMemory", dev_->AllocateMemory(d, &ai, dev_->vk->alloc, &memory_));
    check("vkBindBufferMemory", dev_->BindBufferMemory(d, buffer_, memory_, 0));

    // Only once per memory (a rule of Vulkan): the driver may give the same handle again, and as the library closes what
    // it gets, a second close would hit whatever object of the process has the number by then. planes() duplicates it.
    const VkMemoryGetWin32HandleInfoKHR hi{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, nullptr, memory_,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    check("vkGetMemoryWin32HandleKHR", dev_->GetMemoryWin32HandleKHR(d, &hi, &handle_));

    const VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, dev_->family};
    check("vkCreateCommandPool", dev_->CreateCommandPool(d, &pi, dev_->vk->alloc, &pool_));
    const VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool_,
                                         VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    check("vkAllocateCommandBuffers", dev_->AllocateCommandBuffers(d, &ci, &cmd_));
    const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check("vkCreateFence", dev_->CreateFence(d, &fi, dev_->vk->alloc, &fence_));
  }

  void destroy() {
    lib_.ext_close(exporter_);
    VkDevice d = dev_->vk->act_dev;  // (nothing is queued: every copy is waited for)
    const VkAllocationCallbacks* a = dev_->vk->alloc;
    if (handle_) CloseHandle(handle_);
    if (fence_) dev_->DestroyFence(d, fence_, a);
    if (pool_) dev_->DestroyCommandPool(d, pool_, a);
    if (buffer_) dev_->DestroyBuffer(d, buffer_, a);
    if (memory_) dev_->FreeMemory(d, memory_, a);
  }

  // the buffer's planes with new handles, which the library takes over
  void planes(ExtPlane p[3]) {
    std::memset(p, 0, 3 * sizeof(ExtPlane));
    for (int i = 0; i < fmt_.planes; ++i) {
      HANDLE h = nullptr;
      if (!DuplicateHandle(GetCurrentProcess(), handle_, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        while (i-- > 0) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(p[i].handle)));
        throw Error("Vulkan: the memory handle could not be duplicated");
      }
      p[i].handle = reinterpret_cast<uintptr_t>(h);
      p[i].exporter = exporter_;
      p[i].memory_id = 1;
      p[i].memory_size = memory_size_;
      p[i].memory_type = memory_type_;
      p[i].offset = offset_[i];
      p[i].size = pitch_[i] * height_[i];
      p[i].pitch = static_cast<long long>(pitch_[i]);
    }
  }

  // frame -> buffer or buffer -> frame, and waits for it
  void copy(const AVFrame* f, bool to_buffer) {
    auto* vkf = reinterpret_cast<AVVkFrame*>(f->data[0]);
    auto* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
    auto* vfc = static_cast<AVVulkanFramesContext*>(fc->hwctx);
    int images = 0;
    while (images < AV_NUM_DATA_POINTERS && vkf->img[images]) ++images;
    if (images != 1 && images != fmt_.planes) throw Error("Vulkan: unexpected frame layout");
    const bool multiplane = images == 1 && fmt_.planes > 1;

    VkDevice d = dev_->vk->act_dev;
    check("vkResetCommandPool", dev_->ResetCommandPool(d, pool_, 0));
    check("vkResetFences", dev_->ResetFences(d, 1, &fence_));
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    check("vkBeginCommandBuffer", dev_->BeginCommandBuffer(cmd_, &begin));

    struct Unlock {
      AVHWFramesContext* fc;
      AVVulkanFramesContext* vfc;
      AVVkFrame* f;
      ~Unlock() { vfc->unlock_frame(fc, f); }
    };
    vfc->lock_frame(fc, vkf);
    {
      const Unlock unlock{fc, vfc, vkf};
      const VkImageLayout layout = to_buffer ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      const VkAccessFlags2 access = to_buffer ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT;
      VkImageMemoryBarrier2 ib[4];
      VkSemaphoreSubmitInfo wait[4], signal[4];
      for (int i = 0; i < images; ++i) {
        ib[i] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib[i].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib[i].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        ib[i].dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        ib[i].dstAccessMask = access;
        ib[i].oldLayout = vkf->layout[i];
        ib[i].newLayout = layout;
        const bool own = vkf->queue_family[i] == VK_QUEUE_FAMILY_IGNORED || vkf->queue_family[i] == dev_->family;
        ib[i].srcQueueFamilyIndex = own ? VK_QUEUE_FAMILY_IGNORED : vkf->queue_family[i];
        ib[i].dstQueueFamilyIndex = own ? VK_QUEUE_FAMILY_IGNORED : dev_->family;
        ib[i].image = vkf->img[i];
        ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        wait[i] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, vkf->sem[i], vkf->sem_value[i],
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        signal[i] = wait[i];
        signal[i].value++;
      }
      // the buffer goes back and forth between this device and mvtools' one
      buffer_barrier(VK_QUEUE_FAMILY_EXTERNAL, dev_->family, to_buffer, images, ib);
      for (int p = 0; p < fmt_.planes; ++p) {
        VkBufferImageCopy c{};
        c.bufferOffset = offset_[p];
        c.bufferRowLength = static_cast<uint32_t>(pitch_[p] / fmt_.bytes_per_sample);
        c.bufferImageHeight = height_[p];
        c.imageSubresource = {static_cast<VkImageAspectFlags>(multiplane ? VK_IMAGE_ASPECT_PLANE_0_BIT << p
                                                                        : VK_IMAGE_ASPECT_COLOR_BIT),
                              0, 0, 1};
        c.imageExtent = {width_[p], height_[p], 1};
        VkImage img = vkf->img[multiplane ? 0 : p];
        if (to_buffer)
          dev_->CmdCopyImageToBuffer(cmd_, img, layout, buffer_, 1, &c);
        else
          dev_->CmdCopyBufferToImage(cmd_, buffer_, img, layout, 1, &c);
      }
      buffer_barrier(dev_->family, VK_QUEUE_FAMILY_EXTERNAL, to_buffer, 0, nullptr);
      check("vkEndCommandBuffer", dev_->EndCommandBuffer(cmd_));

      const VkCommandBufferSubmitInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd_, 0};
      VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
      si.waitSemaphoreInfoCount = si.signalSemaphoreInfoCount = static_cast<uint32_t>(images);
      si.pWaitSemaphoreInfos = wait;
      si.pSignalSemaphoreInfos = signal;
      si.commandBufferInfoCount = 1;
      si.pCommandBufferInfos = &ci;
      if (dev_->vk->lock_queue) dev_->vk->lock_queue(dev_->ctx, dev_->family, 0);
      const VkResult r = dev_->QueueSubmit2(dev_->queue, 1, &si, fence_);
      if (dev_->vk->unlock_queue) dev_->vk->unlock_queue(dev_->ctx, dev_->family, 0);
      check("vkQueueSubmit2", r);
      for (int i = 0; i < images; ++i) {
        vkf->sem_value[i]++;
        vkf->layout[i] = layout;
        vkf->access[i] = static_cast<VkAccessFlagBits2>(access);
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED) vkf->queue_family[i] = dev_->family;
      }
    }
    check("vkWaitForFences", dev_->WaitForFences(d, 1, &fence_, VK_TRUE, 10'000'000'000ULL));
  }

  void buffer_barrier(uint32_t from, uint32_t to, bool write, int images, const VkImageMemoryBarrier2* ib) {
    const bool acquire = to == dev_->family;
    VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    const VkAccessFlags2 access = write ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_TRANSFER_READ_BIT;
    b.srcStageMask = acquire ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    b.srcAccessMask = acquire ? 0 : access;
    b.dstStageMask = acquire ? VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT : VK_PIPELINE_STAGE_2_NONE;
    b.dstAccessMask = acquire ? access : 0;
    b.srcQueueFamilyIndex = from;
    b.dstQueueFamilyIndex = to;
    b.buffer = buffer_;
    b.size = VK_WHOLE_SIZE;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.bufferMemoryBarrierCount = 1;
    di.pBufferMemoryBarriers = &b;
    di.imageMemoryBarrierCount = static_cast<uint32_t>(images);
    di.pImageMemoryBarriers = ib;
    dev_->CmdPipelineBarrier2(cmd_, &di);
  }

  const MvtoolsGpu& lib_;
  std::shared_ptr<Device> dev_;
  unsigned long long exporter_;
  TokenFormat fmt_{};
  uint32_t width_[3] = {}, height_[3] = {};
  VkDeviceSize pitch_[3] = {}, offset_[3] = {}, memory_size_ = 0;
  uint32_t memory_type_ = 0;
  VkBuffer buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory memory_ = VK_NULL_HANDLE;
  HANDLE handle_ = nullptr;  // of memory_
  VkCommandPool pool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
};

}  // namespace

std::shared_ptr<VulkanDevice> VulkanDevice::get() {
  static std::mutex m;
  static std::weak_ptr<VulkanDevice> current;
  std::lock_guard<std::mutex> l(m);
  std::shared_ptr<VulkanDevice> d = current.lock();
  if (!d) current = d = std::make_shared<Device>();
  return d;
}

BufferPtr VulkanDevice::frames(AVPixelFormat sw_format, int width, int height) const {
  BufferPtr b(av_hwframe_ctx_alloc(ref()));
  if (!b) throw Error("out of memory");
  auto* c = reinterpret_cast<AVHWFramesContext*>(b->data);
  c->format = AV_PIX_FMT_VULKAN;
  c->sw_format = sw_format;
  c->width = width;
  c->height = height;
  if (const int r = av_hwframe_ctx_init(b.get()); r < 0)
    fail((std::string("no frames of the format ") + av_get_pix_fmt_name(sw_format)).c_str(), r);
  return b;
}

FramePtr VulkanDevice::upload(AVBufferRef* frames, const AVFrame* f) {
  FramePtr g(av_frame_alloc());
  if (!g) throw Error("out of memory");
  int r = av_hwframe_get_buffer(frames, g.get(), 0);
  if (r >= 0) r = av_hwframe_transfer_data(g.get(), f, 0);
  if (r >= 0) r = av_frame_copy_props(g.get(), f);
  if (r < 0) fail("upload", r);
  return g;
}

bool token_format(AVPixelFormat sw_format, int width, int height, TokenFormat& f) {
  const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(sw_format);
  const int planes = av_pix_fmt_count_planes(sw_format);
  if (!d || (d->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BE |
                         AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_PAL)) ||
      d->nb_components != planes || (planes != 1 && planes != 3) || d->comp[0].shift || d->comp[0].depth < 8 ||
      d->comp[0].depth > 16 || d->log2_chroma_w > 1 || d->log2_chroma_h > 1)
    return false;
  const int bytes = d->comp[0].depth > 8 ? 2 : 1;
  f = {width, height, planes, bytes, d->comp[0].depth, planes == 3 ? 1 << d->log2_chroma_w : 1,
       planes == 3 ? 1 << d->log2_chroma_h : 1};
  return width * bytes >= static_cast<int>(sizeof(TokenHeader));
}

std::unique_ptr<TokenExchange> TokenExchange::create(std::shared_ptr<VulkanDevice> dev, AVPixelFormat sw_format,
                                                     int width, int height) {
  return std::make_unique<Exchange>(std::static_pointer_cast<Device>(std::move(dev)), sw_format, width, height);
}

}  // namespace lavfi
