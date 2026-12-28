#include "gpu/vulkan_internal.h"

extern "C" {
#include <libavutil/pixdesc.h>
}

#include <cstring>
#include <list>
#include <mutex>
#include <vector>

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"  // lock_queue: deprecated, but needed as long as FFmpeg has it

namespace lavfi {

namespace {

[[noreturn]] void fail(const char* what, int r) {
  char b[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(r, b, sizeof(b));
  throw Error(std::string("Vulkan: ") + what + ": " + b);
}

}  // namespace

void check(const char* what, VkResult r) {
  if (r != VK_SUCCESS) throw Error(std::string("Vulkan: ") + what + " failed (VkResult " + std::to_string(r) + ")");
}

// ---- one submission at a time
//
// Where the device has VK_KHR_internally_synchronized_queues, FFmpeg hands work to a queue from several threads at once and
// leaves the locking to the driver. NVIDIA's (616.92) loses the device then, for every program on the GPU, when many filters
// are made and dropped meanwhile. FFmpeg still calls lock_queue around each submission: so there is a real lock again.

namespace {

constexpr VkDeviceQueueCreateFlags kDriverLocks = 4;  // VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR

std::mutex submitting;

void lock_submissions(AVVulkanDeviceContext* vk) {
  if (!(vk->queue_flags & kDriverLocks)) return;  // (FFmpeg locks)
  vk->lock_queue = [](AVHWDeviceContext*, uint32_t, uint32_t) { submitting.lock(); };
  vk->unlock_queue = [](AVHWDeviceContext*, uint32_t, uint32_t) { submitting.unlock(); };
}

}  // namespace

// ---- the device

Device::Device(const char* which) {
  AVBufferRef* d = nullptr;
  if (const int r = av_hwdevice_ctx_create(&d, AV_HWDEVICE_TYPE_VULKAN, which, nullptr, 0); r < 0) fail("no usable device", r);
  dev_.reset(d);
  ctx = reinterpret_cast<AVHWDeviceContext*>(d->data);
  vk = static_cast<AVVulkanDeviceContext*>(ctx->hwctx);
  lock_submissions(vk);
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

  const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2"));
  VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
  props(vk->phys_dev, &p);
  id.name = p.properties.deviceName;
  std::memcpy(id.uuid, ids.deviceUUID, 16);
}

uint32_t Device::memory_type(uint32_t bits) const {
  const auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceMemoryProperties"));
  VkPhysicalDeviceMemoryProperties p;
  props(vk->phys_dev, &p);
  for (uint32_t i = 0; i < p.memoryTypeCount; ++i)
    if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
  throw Error("Vulkan: no device memory for the exchange buffer");
}

std::shared_ptr<VulkanDevice> VulkanDevice::get(const GpuId* gpu) {
  static std::mutex m;
  static std::list<std::weak_ptr<Device>> devices;
  std::lock_guard<std::mutex> l(m);
  const auto right = [&](const Device& d) { return !gpu || !std::memcmp(d.id.uuid, gpu->uuid, 16); };
  for (auto i = devices.begin(); i != devices.end();) {
    if (const auto d = i->lock()) {
      if (right(*d)) return d;
      ++i;
    } else {
      i = devices.erase(i);
    }
  }
  std::shared_ptr<Device> d;
  if (!gpu) {
    d = std::make_shared<Device>(nullptr);
  } else {
    try {
      d = std::make_shared<Device>(gpu->name.c_str());
    } catch (const Error&) {
    }
    // several GPUs of the same name: one after the other
    for (int i = 0; (!d || !right(*d)) && i < 16; ++i) {
      d.reset();
      try {
        d = std::make_shared<Device>(std::to_string(i).c_str());
      } catch (const Error&) {
      }
    }
    if (!d || !right(*d)) throw Error("Vulkan: FFmpeg cannot use the GPU " + gpu->name);
  }
  devices.push_back(d);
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

FramePtr VulkanDevice::empty(AVBufferRef* frames) {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  if (const int r = av_hwframe_get_buffer(frames, f.get(), 0); r < 0) fail("no frame", r);
  return f;
}

FramePtr VulkanDevice::upload(AVBufferRef* frames, const AVFrame* f) {
  FramePtr g = empty(frames);
  int r = av_hwframe_transfer_data(g.get(), f, 0);
  if (r >= 0) r = av_frame_copy_props(g.get(), f);
  if (r < 0) fail("upload", r);
  return g;
}

// ---- frame <-> buffers

FrameCopy::FrameCopy(std::shared_ptr<Device> dev, AVPixelFormat sw_format, int w, int h) : dev_(std::move(dev)) {
  const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(sw_format);
  planes = av_pix_fmt_count_planes(sw_format);
  if (!d || d->nb_components != planes || d->comp[0].shift)  // (one component per plane, in the low bits)
    throw Error(std::string("GPU frames cannot be shared in the format ") + av_get_pix_fmt_name(sw_format));
  bytes = d->comp[0].step;
  for (int p = 0; p < planes; ++p) {
    const bool chroma = (p == 1 || p == 2) && !(d->flags & AV_PIX_FMT_FLAG_RGB);
    width[p] = chroma ? AV_CEIL_RSHIFT(w, d->log2_chroma_w) : w;
    height[p] = chroma ? AV_CEIL_RSHIFT(h, d->log2_chroma_h) : h;
  }
  try {
    const VkDevice v = dev_->vk->act_dev;
    const VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, dev_->family};
    check("vkCreateCommandPool", dev_->CreateCommandPool(v, &pi, dev_->vk->alloc, &pool_));
    const VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool_,
                                         VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    check("vkAllocateCommandBuffers", dev_->AllocateCommandBuffers(v, &ci, &cmd_));
    const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check("vkCreateFence", dev_->CreateFence(v, &fi, dev_->vk->alloc, &fence_));
  } catch (...) {
    if (pool_) dev_->DestroyCommandPool(dev_->vk->act_dev, pool_, dev_->vk->alloc);
    throw;
  }
}

FrameCopy::~FrameCopy() {  // (nothing is queued: every copy is waited for)
  dev_->DestroyFence(dev_->vk->act_dev, fence_, dev_->vk->alloc);
  dev_->DestroyCommandPool(dev_->vk->act_dev, pool_, dev_->vk->alloc);
}

void FrameCopy::run(const AVFrame* f, const BufferPlane at[4], bool to_buffer) {
  auto* vkf = reinterpret_cast<AVVkFrame*>(f->data[0]);
  auto* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
  auto* vfc = static_cast<AVVulkanFramesContext*>(fc->hwctx);
  int images = 0;
  while (images < AV_NUM_DATA_POINTERS && vkf->img[images]) ++images;
  if (images != 1 && images != planes) throw Error("Vulkan: unexpected frame layout");
  const bool multiplane = images == 1 && planes > 1;

  const VkDevice d = dev_->vk->act_dev;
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
    // the buffers go back and forth between this device and the other one
    barrier(at, true, to_buffer, images, ib);
    for (int p = 0; p < planes; ++p) {
      VkBufferImageCopy c{};
      c.bufferOffset = at[p].offset;
      c.bufferRowLength = at[p].pitch / bytes;
      c.bufferImageHeight = height[p];
      c.imageSubresource = {
          static_cast<VkImageAspectFlags>(multiplane ? VK_IMAGE_ASPECT_PLANE_0_BIT << p : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
      c.imageExtent = {width[p], height[p], 1};
      const VkImage img = vkf->img[multiplane ? 0 : p];
      if (to_buffer)
        dev_->CmdCopyImageToBuffer(cmd_, img, layout, at[p].buffer, 1, &c);
      else
        dev_->CmdCopyBufferToImage(cmd_, at[p].buffer, img, layout, 1, &c);
    }
    barrier(at, false, to_buffer, 0, nullptr);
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

void FrameCopy::barrier(const BufferPlane at[4], bool acquire, bool write, int images, const VkImageMemoryBarrier2* ib) {
  const VkAccessFlags2 access = write ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_TRANSFER_READ_BIT;
  VkBufferMemoryBarrier2 b[4];
  for (int p = 0; p < planes; ++p) {
    b[p] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    b[p].srcStageMask = acquire ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    b[p].srcAccessMask = acquire ? 0 : access;
    b[p].dstStageMask = acquire ? VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT : VK_PIPELINE_STAGE_2_NONE;
    b[p].dstAccessMask = acquire ? access : 0;
    b[p].srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : dev_->family;
    b[p].dstQueueFamilyIndex = acquire ? dev_->family : VK_QUEUE_FAMILY_EXTERNAL;
    b[p].buffer = at[p].buffer;
    b[p].offset = at[p].offset;
    b[p].size = VkDeviceSize{at[p].pitch} * height[p];
  }
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.bufferMemoryBarrierCount = static_cast<uint32_t>(planes);
  di.pBufferMemoryBarriers = b;
  di.imageMemoryBarrierCount = static_cast<uint32_t>(images);
  di.pImageMemoryBarriers = ib;
  dev_->CmdPipelineBarrier2(cmd_, &di);
}

// ---- memory of another device

namespace {

class Imports : public SharedMemory {
 public:
  explicit Imports(std::shared_ptr<Device> d) : dev(std::move(d)) {}

  struct Import {
    std::shared_ptr<Device> dev;
    uint64_t id = 0, size = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    ~Import() {
      if (buffer) dev->DestroyBuffer(dev->vk->act_dev, buffer, dev->vk->alloc);
      if (memory) dev->FreeMemory(dev->vk->act_dev, memory, dev->vk->alloc);
    }
  };

  std::shared_ptr<Import> get(const SharedPlane& p) {
    std::lock_guard<std::mutex> l(m_);
    for (auto i = used_.begin(); i != used_.end(); ++i)
      if ((*i)->id == p.memory_id) {
        used_.splice(used_.begin(), used_, i);
        return used_.front();
      }
    auto n = std::make_shared<Import>();
    n->dev = dev;
    n->id = p.memory_id;
    n->size = p.memory_size;
    const VkDevice d = dev->vk->act_dev;
    const VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                               VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext};
    bi.size = p.memory_size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check("vkCreateBuffer", dev->CreateBuffer(d, &bi, dev->vk->alloc, &n->buffer));
    VkMemoryRequirements req;
    dev->GetBufferMemoryRequirements(d, n->buffer, &req);
    if (req.size > p.memory_size || !(req.memoryTypeBits >> p.memory_type & 1))
      throw Error("Vulkan: the memory of the other device does not fit");
    VkImportMemoryWin32HandleInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, nullptr,
                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, p.handle, nullptr};
    const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &im, p.memory_size, p.memory_type};
    check("vkAllocateMemory (import)", dev->AllocateMemory(d, &ai, dev->vk->alloc, &n->memory));
    check("vkBindBufferMemory", dev->BindBufferMemory(d, n->buffer, n->memory, 0));
    used_.push_front(n);
    bytes_ += n->size;
    // An import keeps memory alive that its owner has given up. (Whoever still copies has a reference.)
    while (used_.size() > 4 && (used_.size() > 64 || bytes_ > uint64_t{1} << 30)) {
      bytes_ -= used_.back()->size;
      used_.pop_back();
    }
    return n;
  }
  uint64_t bytes() const override {
    std::lock_guard<std::mutex> l(m_);
    return bytes_;
  }

  const std::shared_ptr<Device> dev;

 private:
  mutable std::mutex m_;
  std::list<std::shared_ptr<Import>> used_;  // the latest first
  uint64_t bytes_ = 0;
};

class ImportCopy : public SharedCopy {
 public:
  ImportCopy(std::shared_ptr<Imports> memory, AVPixelFormat sw, int w, int h) : memory_(std::move(memory)), copy_(memory_->dev, sw, w, h) {}
  void read(const SharedPlane p[4], AVFrame* to) override { run(to, p, false); }
  void write(const AVFrame* from, const SharedPlane p[4]) override { run(from, p, true); }

 private:
  void run(const AVFrame* f, const SharedPlane p[4], bool to_buffer) {
    std::shared_ptr<Imports::Import> in[4];
    BufferPlane b[4];
    for (int i = 0; i < copy_.planes; ++i) {
      in[i] = memory_->get(p[i]);
      b[i] = {in[i]->buffer, p[i].offset, p[i].pitch};
    }
    copy_.run(f, b, to_buffer);
  }
  std::shared_ptr<Imports> memory_;
  FrameCopy copy_;
};

}  // namespace

std::shared_ptr<SharedMemory> SharedMemory::create(std::shared_ptr<VulkanDevice> dev) {
  return std::make_shared<Imports>(std::static_pointer_cast<Device>(std::move(dev)));
}
std::unique_ptr<SharedCopy> SharedCopy::create(std::shared_ptr<SharedMemory> memory, AVPixelFormat sw_format, int width,
                                               int height) {
  return std::make_unique<ImportCopy>(std::static_pointer_cast<Imports>(std::move(memory)), sw_format, width, height);
}

}  // namespace lavfi
