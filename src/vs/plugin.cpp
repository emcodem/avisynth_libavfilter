// VapourSynth adapter (namespace lavfi): Filter(clips, graph, audio=...), Source(graph), DecodeFromPCM(audio), Version().
// FilterVk, SourceVk: the graph works on Vulkan frames; its clips and outputs can be GPU frames of VapourSynth.
//
// Sound has nodes of its own here, in frames of 3072 samples: audio[i] is the sound of input i. A graph with picture and
// sound gives "clip" and "audio".
//
// VapourSynth does not let a filter wait for an input frame: it has to ask for frames and return. So a request asks for
// the frames the graph probably wants. If the graph wants another one all the same, the engine stops there (NotThere),
// the request asks for that one too, and goes on when it has come. The sound works the same way.
//
// Requests come in any order. A higher one runs the graph over the lower ones; their pictures stay in the engine's cache
// until they are asked for, and the newest seconds of sound. VapourSynth runs one request at a time here (fmParallelRequests).
#include <VapourSynth4.h>

#include "core/decode.h"
#include "core/engine.h"
#include "core/fields.h"
#include "core/trace.h"
#include "gpu/vulkan.h"
#include "vs/gpu_frames.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

using lavfi::Clock;
using lavfi::Error;
using lavfi::FramePtr;
using lavfi::GpuCore;
using lavfi::vs_plane;
using Key = std::pair<size_t, int64_t>;  // node, frame

const VSAPI* vsapi = nullptr;  // the same for the whole process
bool new_range = false;        // _Range (0 limited, 1 full) has replaced _ColorRange (0 full, 1 limited): API 4.2
bool gpu_clips = false;        // there are GPU frames and the calls that tell: API 4.3

struct FreeFrame {
  void operator()(const VSFrame* f) const { vsapi->freeFrame(f); }
};
using Frame = std::unique_ptr<const VSFrame, FreeFrame>;
struct FreeNode {
  void operator()(VSNode* n) const { vsapi->freeNode(n); }
};
using Node = std::shared_ptr<VSNode>;

struct Format {
  int family, type, bits, sub_w, sub_h;
  AVPixelFormat av;
};
constexpr Format kFormats[] = {
    {cfYUV, stInteger, 8, 1, 1, AV_PIX_FMT_YUV420P},       {cfYUV, stInteger, 8, 1, 0, AV_PIX_FMT_YUV422P},
    {cfYUV, stInteger, 8, 0, 0, AV_PIX_FMT_YUV444P},       {cfYUV, stInteger, 8, 2, 0, AV_PIX_FMT_YUV411P},
    {cfYUV, stInteger, 8, 2, 2, AV_PIX_FMT_YUV410P},       {cfYUV, stInteger, 8, 0, 1, AV_PIX_FMT_YUV440P},
    {cfYUV, stInteger, 9, 1, 1, AV_PIX_FMT_YUV420P9LE},    {cfYUV, stInteger, 9, 1, 0, AV_PIX_FMT_YUV422P9LE},
    {cfYUV, stInteger, 9, 0, 0, AV_PIX_FMT_YUV444P9LE},    {cfYUV, stInteger, 10, 1, 1, AV_PIX_FMT_YUV420P10LE},
    {cfYUV, stInteger, 10, 1, 0, AV_PIX_FMT_YUV422P10LE},  {cfYUV, stInteger, 10, 0, 0, AV_PIX_FMT_YUV444P10LE},
    {cfYUV, stInteger, 12, 1, 1, AV_PIX_FMT_YUV420P12LE},  {cfYUV, stInteger, 12, 1, 0, AV_PIX_FMT_YUV422P12LE},
    {cfYUV, stInteger, 12, 0, 0, AV_PIX_FMT_YUV444P12LE},  {cfYUV, stInteger, 14, 1, 1, AV_PIX_FMT_YUV420P14LE},
    {cfYUV, stInteger, 14, 1, 0, AV_PIX_FMT_YUV422P14LE},  {cfYUV, stInteger, 14, 0, 0, AV_PIX_FMT_YUV444P14LE},
    {cfYUV, stInteger, 16, 1, 1, AV_PIX_FMT_YUV420P16LE},  {cfYUV, stInteger, 16, 1, 0, AV_PIX_FMT_YUV422P16LE},
    {cfYUV, stInteger, 16, 0, 0, AV_PIX_FMT_YUV444P16LE},  {cfGray, stInteger, 8, 0, 0, AV_PIX_FMT_GRAY8},
    {cfGray, stInteger, 9, 0, 0, AV_PIX_FMT_GRAY9LE},      {cfGray, stInteger, 10, 0, 0, AV_PIX_FMT_GRAY10LE},
    {cfGray, stInteger, 12, 0, 0, AV_PIX_FMT_GRAY12LE},    {cfGray, stInteger, 14, 0, 0, AV_PIX_FMT_GRAY14LE},
    {cfGray, stInteger, 16, 0, 0, AV_PIX_FMT_GRAY16LE},    {cfGray, stFloat, 32, 0, 0, AV_PIX_FMT_GRAYF32LE},
    {cfRGB, stInteger, 8, 0, 0, AV_PIX_FMT_GBRP},          {cfRGB, stInteger, 9, 0, 0, AV_PIX_FMT_GBRP9LE},
    {cfRGB, stInteger, 10, 0, 0, AV_PIX_FMT_GBRP10LE},     {cfRGB, stInteger, 12, 0, 0, AV_PIX_FMT_GBRP12LE},
    {cfRGB, stInteger, 14, 0, 0, AV_PIX_FMT_GBRP14LE},     {cfRGB, stInteger, 16, 0, 0, AV_PIX_FMT_GBRP16LE},
    {cfRGB, stFloat, 32, 0, 0, AV_PIX_FMT_GBRPF32LE},
};

bool on_gpu(VSNode* n) { return gpu_clips && vsapi->getNodeType(n) == mtVideo && vsapi->getNodeResidency(n) == nrGPU; }
bool on_gpu(const VSFrame* f) { return gpu_clips && vsapi->getFrameResidency(f) == nrGPU; }

constexpr int kAlign = 64;  // what FFmpeg's SIMD code may expect of planes and strides

bool prop_int(const VSMap* m, const char* key, int64_t& v) {
  int err = 0;
  const int64_t x = vsapi->mapGetInt(m, key, 0, &err);
  if (!err) v = x;
  return !err;
}

void release_frame(void* frame, uint8_t*) { vsapi->freeFrame(static_cast<const VSFrame*>(frame)); }

AVBufferRef* hold(const VSFrame* f, const uint8_t* data, size_t size) {
  const VSFrame* ref = vsapi->addFrameRef(f);
  AVBufferRef* b =
      av_buffer_create(const_cast<uint8_t*>(data), size, release_frame, const_cast<VSFrame*>(ref), AV_BUFFER_FLAG_READONLY);
  if (!b) vsapi->freeFrame(ref);
  return b;
}

const int64_t kTag = 0x53564C41;  // marks our AVFrame::opaque_ref

// What FFmpeg has to know about a frame. `src` travels with it through the graph: the output frame takes over the other
// properties of its source.
void describe(AVFrame* f, const VSFrame* src) {
  if (!(f->opaque_ref = hold(src, reinterpret_cast<const uint8_t*>(&kTag), sizeof(kTag)))) throw Error("out of memory");
  const VSMap* m = vsapi->getFramePropertiesRO(src);
  int64_t v = 0;
  if (prop_int(m, "_Primaries", v)) f->color_primaries = static_cast<AVColorPrimaries>(v);
  if (prop_int(m, "_Transfer", v)) f->color_trc = static_cast<AVColorTransferCharacteristic>(v);
  if (prop_int(m, "_Field", v)) {  // a single field (0 bottom, 1 top): progressive for FFmpeg
    if (v == 1) f->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
  } else if (prop_int(m, "_FieldBased", v) && (v == 1 || v == 2))
    f->flags |= AV_FRAME_FLAG_INTERLACED | (v == 2 ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
}

FramePtr to_ffmpeg(const VSFrame* src, AVPixelFormat fmt) {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  const VSVideoFormat& vf = *vsapi->getVideoFrameFormat(src);
  f->format = fmt;
  f->width = vsapi->getFrameWidth(src, 0);
  f->height = vsapi->getFrameHeight(src, 0);
  bool direct = true;  // FFmpeg reads VapourSynth's memory in place
  for (int p = 0; p < vf.numPlanes; ++p)
    direct = direct && !(reinterpret_cast<uintptr_t>(vsapi->getReadPtr(src, p)) % kAlign) && !(vsapi->getStride(src, p) % kAlign);
  if (!direct && av_frame_get_buffer(f.get(), 0) < 0) throw Error("out of memory");
  for (int p = 0; p < vf.numPlanes; ++p) {
    const int v = vs_plane(p, vf);
    const uint8_t* s = vsapi->getReadPtr(src, v);
    const ptrdiff_t stride = vsapi->getStride(src, v);
    const int rows = vsapi->getFrameHeight(src, v);
    if (direct) {
      f->data[p] = const_cast<uint8_t*>(s);
      f->linesize[p] = static_cast<int>(stride);
      if (!(f->buf[p] = hold(src, s, static_cast<size_t>(stride) * rows))) throw Error("out of memory");
    } else {
      av_image_copy_plane(f->data[p], f->linesize[p], s, static_cast<int>(stride),
                          vsapi->getFrameWidth(src, v) * vf.bytesPerSample, rows);
    }
  }
  describe(f.get(), src);
  return f;
}

// what the filters measured: lavfi.signalstats.YAVG -> lavfi_signalstats_YAVG
void set_measured(VSMap* m, const AVFrame& f) {
  for (const AVDictionaryEntry* e = nullptr; (e = av_dict_iterate(f.metadata, e));) {
    std::string key = e->key;
    for (char& c : key)
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = '_';
    if (key.empty() || (key[0] >= '0' && key[0] <= '9')) key.insert(0, "_");
    vsapi->mapSetData(m, key.c_str(), e->value, -1, dtUtf8, maReplace);
  }
}

// gpu, copy: for Vulkan frames, else null
const VSFrame* to_vs(const AVFrame* f, int n, const VSVideoInfo& vi, const lavfi::Fields& fields, GpuCore* gpu,
                     lavfi::SharedCopy* copy, VSCore* core) {
  const VSFrame* origin = nullptr;
  if (f->opaque_ref && f->opaque_ref->data == reinterpret_cast<const uint8_t*>(&kTag))
    origin = static_cast<const VSFrame*>(av_buffer_get_opaque(f->opaque_ref));
  VSFrame* dst = gpu ? gpu->write(f, *copy, vi, origin) : vsapi->newVideoFrame(&vi.format, vi.width, vi.height, origin, core);
  for (int p = 0; !gpu && p < vi.format.numPlanes; ++p) {
    const int v = vs_plane(p, vi.format);
    av_image_copy_plane(vsapi->getWritePtr(dst, v), static_cast<int>(vsapi->getStride(dst, v)), f->data[p], f->linesize[p],
                        vsapi->getFrameWidth(dst, v) * vi.format.bytesPerSample, vsapi->getFrameHeight(dst, v));
  }

  VSMap* m = vsapi->getFramePropertiesRW(dst);
  const auto set = [&](const char* key, bool known, int64_t v) {
    if (known)
      vsapi->mapSetInt(m, key, v, maReplace);
    else
      vsapi->mapDeleteKey(m, key);
  };
  const bool full = f->color_range == AVCOL_RANGE_JPEG;
  set("_Matrix", f->colorspace != AVCOL_SPC_UNSPECIFIED, f->colorspace);
  set("_Primaries", f->color_primaries != AVCOL_PRI_UNSPECIFIED && f->color_primaries, f->color_primaries);
  set("_Transfer", f->color_trc != AVCOL_TRC_UNSPECIFIED && f->color_trc, f->color_trc);
  // (the other key goes first: newer versions take both names for the same property)
  set(new_range ? "_ColorRange" : "_Range", false, 0);
  set(new_range ? "_Range" : "_ColorRange", f->color_range != AVCOL_RANGE_UNSPECIFIED, full == new_range);
  set("_ChromaLocation", f->chroma_location != AVCHROMA_LOC_UNSPECIFIED, f->chroma_location - 1);
  // After separatefields both fields of a frame have the flag of the frame; fields that only passed through have their own.
  const bool top = f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST;
  set("_Field", fields.single, top != (fields.decided && fields.alternate && (n & 1)));
  set("_FieldBased", !fields.single, !(f->flags & AV_FRAME_FLAG_INTERLACED) ? 0 : top ? 2 : 1);
  set("_SARNum", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.num);
  set("_SARDen", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.den);
  set("_DurationNum", true, vi.fpsDen);
  set("_DurationDen", true, vi.fpsNum);

  set_measured(m, *f);
  return dst;
}

struct NotThere {  // input frames that have not come yet
  std::vector<Key> keys;
};

// A request for an output frame, between VapourSynth's calls.
struct Request {
  std::map<Key, Frame> frames;  // input frames that have come; null: a GPU frame to be taken in this call, if it is needed
  std::vector<Key> asked;       // and those on their way
  std::vector<Key> taken;       // by the graph, in this call
  int64_t ahead = 0;            // sound frames to ask for beyond those the graph wants: grows while it reads ahead
  lavfi::Trace::Request times{};
  lavfi::Stats stats;
};

Frame wait_for(VSNode* node, int64_t n) {
  char err[512] = "";
  Frame f(vsapi->getFrame(static_cast<int>(n), node, err, sizeof(err)));
  if (!f) throw Error(std::string("input frame ") + std::to_string(n) + ": " + err);
  return f;
}

Node download(const Node& node, VSCore* core) {
  const std::unique_ptr<VSMap, void (*)(VSMap*)> in(vsapi->createMap(), [](VSMap* m) { vsapi->freeMap(m); });
  vsapi->mapSetNode(in.get(), "clip", node.get(), maReplace);
  const std::unique_ptr<VSMap, void (*)(VSMap*)> out(
      vsapi->invoke(vsapi->getPluginByID("com.vapoursynth.std", core), "GPUDownload", in.get()), [](VSMap* m) { vsapi->freeMap(m); });
  if (const char* e = vsapi->mapGetError(out.get())) throw Error(e);
  return Node(vsapi->mapGetNode(out.get(), "clip", 0, nullptr), FreeNode());
}

// the `host` of the engine
struct Host {
  VSCore* core;
  // no request: while the filter is made, when waiting is allowed
  Request* request = nullptr;
  VSFrameContext* ctx = nullptr;
  GpuCore* gpu = nullptr;
  std::map<size_t, Node> downloads{};  // of GPU clips: only a request can have the GPU frames themselves
  std::map<Key, Frame> sound{};        // without a request: the newest frame of every node

  // calls use(frame)
  template <class F>
  FramePtr input(const Node& node, size_t index, int64_t n, F use) {
    if (!request) {
      Node from = node;
      if (on_gpu(node.get())) {
        Node& d = downloads[index];
        if (!d) d = download(node, core);
        from = d;
      }
      return use(wait_for(from.get(), n).get());
    }
    const auto it = request->frames.find({index, n});
    if (it == request->frames.end()) throw NotThere{{{index, n}}};
    if (!it->second) it->second.reset(gpu->take(static_cast<int>(n), node.get(), ctx));
    request->taken.push_back(it->first);
    return use(it->second.get());
  }

  // samples start .. start + count - 1, interleaved
  template <class T>
  void samples(const Node& node, size_t index, T* dst, int64_t start, int count) {
    constexpr int64_t kFrame = VS_AUDIO_FRAME_SAMPLES;
    const int64_t end = start + count, last = (end - 1) / kFrame;
    if (request) {
      NotThere absent;
      for (int64_t n = start / kFrame; n <= last; ++n)
        if (!request->frames.count({index, n})) absent.keys.emplace_back(index, n);
      if (!absent.keys.empty()) throw absent;
    }
    const VSAudioInfo& ai = *vsapi->getAudioInfo(node.get());
    const int channels = ai.format.numChannels;
    for (int64_t n = start / kFrame; n <= last; ++n) {
      const VSFrame* f = request ? request->frames.at({index, n}).get() : read(node, {index, n});
      const int64_t from = std::max(start, n * kFrame), to = std::min(end, (n + 1) * kFrame);
      if (vsapi->getFrameLength(f) < to - n * kFrame) throw Error("sound frame " + std::to_string(n) + " is too short");
      for (int c = 0; c < channels; ++c) {
        const T* s = reinterpret_cast<const T*>(vsapi->getReadPtr(f, c)) + (from - n * kFrame);
        T* d = dst + (from - start) * channels + c;
        for (int64_t i = 0; i < to - from; ++i) d[i * channels] = s[i];
      }
      if (request && (to == (n + 1) * kFrame || to == ai.numSamples)) request->taken.emplace_back(index, n);
    }
  }

 private:
  const VSFrame* read(const Node& node, Key key) {
    Frame& f = sound[key];
    if (!f) {
      f = wait_for(node.get(), key.second);
      for (auto i = sound.begin(); i != sound.end();) i = i->first.first == key.first && i->first != key ? sound.erase(i) : std::next(i);
    }
    return f.get();
  }
};

// The frames of a clip as Vulkan frames; shared by the outputs of a graph.
class VulkanReader {
 public:
  VulkanReader(const lavfi::VulkanDevice& dev, std::shared_ptr<GpuCore> gpu, AVPixelFormat fmt, int width, int height)
      : gpu_(std::move(gpu)), fmt_(fmt), width_(width), height_(height),
        frames(dev.frames(fmt, width, height).release(), lavfi::BufferUnref()) {}
  FramePtr read(const VSFrame* src, VSCore* core) {
    std::lock_guard<std::mutex> l(m_);
    if (!on_gpu(src)) return lavfi::VulkanDevice::upload(frames.get(), to_ffmpeg(src, fmt_).get());
    if (!copy_) copy_ = gpu_->copier(fmt_, width_, height_);
    FramePtr f = lavfi::VulkanDevice::empty(frames.get());
    gpu_->read(src, *copy_, f.get());
    // only the properties go on: the graph may keep many frames
    VSVideoFormat gray;
    vsapi->queryVideoFormat(&gray, cfGray, stInteger, 8, 0, 0, core);
    describe(f.get(), Frame(vsapi->newVideoFrame(&gray, 1, 1, src, core)).get());
    return f;
  }

 private:
  const std::shared_ptr<GpuCore> gpu_;
  const AVPixelFormat fmt_;
  const int width_, height_;
  std::mutex m_;
  std::unique_ptr<lavfi::SharedCopy> copy_;

 public:
  const std::shared_ptr<AVBufferRef> frames;
};

// used: false when the graph reads no video; then only the duration counts
// vulkan: null for frames in system memory
lavfi::VideoInput video_input(const Node& node, size_t index, bool used, const lavfi::VulkanDevice* vulkan,
                              const std::shared_ptr<GpuCore>& gpu) {
  const VSVideoInfo& vi = *vsapi->getVideoInfo(node.get());
  if (vi.format.colorFamily == cfUndefined || !vi.width || !vi.height)
    throw Error("clip " + std::to_string(index) + " (counted from 0) changes its format or size: that is not possible here");
  lavfi::VideoInput in;
  for (const Format& f : kFormats)
    if (f.family == vi.format.colorFamily && f.type == vi.format.sampleType && f.bits == vi.format.bitsPerSample &&
        f.sub_w == vi.format.subSamplingW && f.sub_h == vi.format.subSamplingH)
      in.format = f.av;
  in.width = vi.width;
  in.height = vi.height;
  if (vi.fpsNum > 0 && vi.fpsDen > 0) av_reduce(&in.fps.num, &in.fps.den, vi.fpsNum, vi.fpsDen, INT_MAX);
  in.frames = vi.numFrames;
  if (!used) return in;

  // a graph wants the colour description before the first frame: the properties of frame 0 count for the clip
  const Frame first = wait_for(node.get(), 0);
  const VSMap* m = vsapi->getFramePropertiesRO(first.get());
  int64_t v = 0, w = 0;
  if (prop_int(m, "_Matrix", v) && v >= 0 && v < AVCOL_SPC_NB) in.matrix = static_cast<AVColorSpace>(v);
  if (prop_int(m, "_Range", v))
    in.range = v == 1 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  else if (prop_int(m, "_ColorRange", v))
    in.range = v == 0 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  if (prop_int(m, "_ChromaLocation", v) && v >= 0 && v <= 5) in.chroma = static_cast<AVChromaLocation>(v + 1);
  if (prop_int(m, "_SARNum", v) && prop_int(m, "_SARDen", w) && v > 0 && w > 0)
    av_reduce(&in.sar.num, &in.sar.den, v, w, INT_MAX);
  if (vi.format.colorFamily == cfRGB) in.matrix = AVCOL_SPC_RGB, in.range = AVCOL_RANGE_JPEG;

  if (vulkan && in.format != AV_PIX_FMT_NONE) {
    std::shared_ptr<VulkanReader> reader;
    try {
      reader = std::make_shared<VulkanReader>(*vulkan, gpu, in.format, in.width, in.height);
    } catch (const Error& e) {
      throw Error("clip " + std::to_string(index) + " (counted from 0): " + e.what() +
                  ". Convert it first, e.g. to YUV444P8, or use Filter");
    }
    in.format = AV_PIX_FMT_VULKAN;
    in.hw_frames = reader->frames;
    in.get = [node, index, reader](int64_t n, void* host) {
      Host& h = *static_cast<Host*>(host);
      return h.input(node, index, n, [&](const VSFrame* f) { return reader->read(f, h.core); });
    };
    return in;
  }
  in.get = [node, index, fmt = in.format](int64_t n, void* host) {
    return static_cast<Host*>(host)->input(node, index, n, [&](const VSFrame* f) { return to_ffmpeg(f, fmt); });
  };
  return in;
}

// index: of the node in Key
lavfi::AudioInput audio_input(const Node& node, size_t index) {
  const VSAudioInfo& ai = *vsapi->getAudioInfo(node.get());
  lavfi::AudioInput in;
  in.rate = ai.sampleRate;
  in.channels = ai.format.numChannels;
  in.samples = ai.numSamples;
  in.mask = ai.format.channelLayout;  // (the same bits and the same order as in FFmpeg)
  // 17 to 31 bit are at the top of 32
  in.format = ai.format.sampleType == stFloat ? AV_SAMPLE_FMT_FLT : ai.format.bytesPerSample == 2 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
  in.get = [node, index, small = ai.format.bytesPerSample == 2](void* dst, int64_t start, int count, void* host) {
    Host& h = *static_cast<Host*>(host);
    if (small)
      h.samples(node, index, static_cast<uint16_t*>(dst), start, count);
    else
      h.samples(node, index, static_cast<uint32_t*>(dst), start, count);
  };
  return in;
}

// An output: a node of its own.
class Stream {
 public:
  explicit Stream(std::vector<Node> nodes, size_t videos = 0) : nodes_(std::move(nodes)), videos_(videos) {}
  virtual ~Stream() = default;
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;

  std::shared_ptr<lavfi::Trace> log;
  int log_number = 0;

  // null: VapourSynth did not accept it; otherwise the node owns this
  VSNode* node(const char* name, VSCore* core) {
    std::vector<VSFilterDependency> deps;
    std::vector<size_t> seen;
    for (const auto& i : plan_.inputs) {
      const size_t k = key(i.clip, i.video);
      if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
      seen.push_back(k);
      deps.push_back({nodes_[k].get(), rpGeneral});
    }
    source_ = deps.empty();
    return create(name, source_ ? fmUnordered : fmParallelRequests, deps, core);
  }

 protected:
  virtual VSNode* create(const char* name, int mode, const std::vector<VSFilterDependency>& deps, VSCore* core) = 0;
  virtual std::pair<int64_t, int64_t> range(int n) const { return {n, n}; }  // of the output, in units of the plan
  // The output frame; throws NotThere. The time when the graph was done goes to made.
  virtual const VSFrame* make(int n, Host& host, Clock::time_point& made) = 0;
  virtual std::vector<lavfi::Span> missing(int64_t last) const = 0;
  virtual lavfi::Plan plan() const = 0;
  virtual lavfi::Stats& stats() = 0;
  // whether a request keeps the input frames that were taken, see go_on()
  virtual bool keep_taken() const = 0;

  static void VS_CC free(void* instance, VSCore*, const VSAPI*) { delete static_cast<Stream*>(instance); }

  static const VSFrame* VS_CC get_frame(int n, int reason, void* instance, void** data, VSFrameContext* ctx, VSCore* core,
                                        const VSAPI*) {
    auto& s = *static_cast<Stream*>(instance);
    auto* request = static_cast<Request*>(*data);
    if (reason == arInitial) *data = request = new Request;
    const VSFrame* out = nullptr;
    bool done = true;
    try {
      if (reason == arInitial)
        done = s.begin(n, *request, ctx, core, out);
      else if (reason == arAllFramesReady)
        done = s.go_on(n, *request, ctx, core, out);
    } catch (const std::exception& e) {
      vsapi->setFilterError((std::string("lavfi: ") + e.what()).c_str(), ctx);
    }
    if (done) {
      s.finish(n);
      delete request;
      *data = nullptr;
    }
    return out;
  }

  std::vector<int64_t> open_requests() {
    std::lock_guard<std::mutex> l(plan_lock_);
    return {open_.begin(), open_.end()};
  }

  std::vector<Node> nodes_;  // the clips, then the sounds
  const size_t videos_;      // so many clips
  std::shared_ptr<GpuCore> gpu_;
  lavfi::Plan plan_;  // of the engine, after its last run
  char kind_ = 'V';   // in the log
  bool read_on_ = true;  // see Request::ahead
  int64_t reach_ = INT64_MAX / 4;  // clips: so far ahead of the engine a filter before this one surely keeps its frames

 private:
  void finish(int n) {
    std::lock_guard<std::mutex> l(plan_lock_);
    if (const auto i = open_.find(n); i != open_.end()) open_.erase(i);
  }

  // Both: true when the request is finished; false when it has asked for input frames.
  bool begin(int n, Request& r, VSFrameContext* ctx, VSCore* core, const VSFrame*& out) {
    const auto [from, to] = range(n);
    r.times.kind = kind_;
    r.times.n = from;
    r.times.arrived = Clock::now();
    {
      std::lock_guard<std::mutex> l(plan_lock_);
      open_.insert(n);
    }
    if (source_) return go_on(n, r, ctx, core, out);
    std::vector<Key> want;
    {
      std::lock_guard<std::mutex> l(plan_lock_);  // (another request may be running the engine)
      const auto had = [&](size_t clip) {
        int64_t m = 0;
        for (const auto& i : plan_.inputs)
          if (i.video && i.clip == clip && plan_.last >= 0) m = std::max(m, av_rescale_q(plan_.last, av_inv_q(plan_.rate), av_inv_q(i.rate)) + i.ahead);
        return m;
      };
      std::vector<lavfi::Span> spans = plan_.spans(from, to);
      spans.erase(std::remove_if(spans.begin(), spans.end(), [&](const lavfi::Span& s) { return s.video && s.to > had(s.clip) + reach_; }), spans.end());
      want = keys(spans, 8, true);
      if (want.empty()) {  // probably made already; but a request has to ask for something before its turn
        const auto& i = plan_.inputs[0];
        int64_t at = av_rescale_q(from, av_inv_q(plan_.rate), av_inv_q(i.rate));
        if (i.video) at = std::min(at, had(i.clip) + 1);  // (the next one the graph takes)
        at = std::clamp<int64_t>(at, 0, i.length - 1);
        want = keys({{i.clip, i.video, at, at}}, 1, true);
      }
    }
    ask(want, r, ctx);
    return false;
  }

  bool go_on(int n, Request& r, VSFrameContext* ctx, VSCore* core, const VSFrame*& out) {
    for (const Key& k : r.asked) {
      if (on_gpu(nodes_[k.first].get())) {
        r.frames[k];
        continue;
      }
      const int i = static_cast<int>(k.second);
      if (const VSFrame* f = vsapi->getFrameFilter(i, nodes_[k.first].get(), ctx)) r.frames[k] = Frame(f);
      vsapi->releaseFrameEarly(nodes_[k.first].get(), i, ctx);  // r has it
    }
    r.asked.clear();
    const Clock::time_point now = Clock::now();
    if (r.times.fetched == Clock::time_point{}) r.times.fetched = r.times.locked = now;

    stats() = {};
    Host host{core, &r, ctx, gpu_.get()};
    std::vector<Key> want;
    try {
      out = make(n, host, r.times.made);
    } catch (const NotThere& e) {
      want = keys(missing(range(n).second), 16, false);
      want.insert(want.end(), e.keys.begin(), e.keys.end());
      const Key k = e.keys.back();
      if (k.first >= videos_ && read_on_) {
        const int64_t last = vsapi->getAudioInfo(nodes_[k.first].get())->numFrames - 1;
        for (int64_t i = 1; i <= r.ahead && k.second + i <= last; ++i) want.emplace_back(k.first, k.second + i);
        r.ahead = std::min<int64_t>(2 * r.ahead + 1, 15);
      }
    }
    add(r.stats, stats());
    {
      std::lock_guard<std::mutex> l(plan_lock_);
      plan_ = plan();
    }
    if (!out) {
      // What the graph has taken is not needed again, except when another request makes it start somewhere else
      // meanwhile. Two of those could go on forever if they had to fetch everything again; so they keep it. From the start
      // (that can be the whole clip) this cannot happen: only a lower request starts such a graph again.
      if (!keep_taken())
        for (const Key& k : r.taken) r.frames.erase(k);
      r.taken.clear();
      for (auto& [k, waiting] : r.frames)
        if (!waiting) waiting.reset(gpu_->take(static_cast<int>(k.second), nodes_[k.first].get(), ctx));
      ask(want, r, ctx);
      return false;
    }
    r.times.done = Clock::now();
    if (log) log->add(log_number, r.times, r.stats);
    return true;
  }

  size_t key(size_t clip, bool video) const { return video ? clip : videos_ + clip; }

  // the frames with these inputs; at most so many of each, the last or the first ones
  std::vector<Key> keys(const std::vector<lavfi::Span>& spans, int64_t most, bool last) const {
    std::vector<Key> out;
    for (const lavfi::Span& s : spans) {
      const int unit = s.video ? 1 : VS_AUDIO_FRAME_SAMPLES;
      const int64_t a = s.from / unit, b = s.to / unit;
      for (int64_t i = last ? std::max(a, b - most + 1) : a; i <= (last ? b : std::min(b, a + most - 1)); ++i) out.emplace_back(key(s.clip, s.video), i);
    }
    return out;
  }

  void ask(const std::vector<Key>& want, Request& r, VSFrameContext* ctx) {
    for (const Key& k : want) {
      if (r.frames.count(k) || std::find(r.asked.begin(), r.asked.end(), k) != r.asked.end()) continue;
      vsapi->requestFrameFilter(static_cast<int>(k.second), nodes_[k.first].get(), ctx);
      r.asked.push_back(k);
    }
  }

  static void add(lavfi::Stats& sum, const lavfi::Stats& s) {
    sum.input += s.input;
    sum.open += s.open;
    sum.made += s.made;
    sum.fed += s.fed;
    sum.opens += s.opens;
  }

  bool source_ = false;
  std::mutex plan_lock_;  // also of open_
  std::multiset<int64_t> open_;  // requests that are not finished
};

class VideoStream : public Stream {
 public:
  // gpu: null without GPU frames, then no_gpu says why
  VideoStream(std::unique_ptr<lavfi::VideoEngine> e, std::vector<Node> nodes, size_t videos, std::shared_ptr<GpuCore> gpu,
              const std::string& no_gpu, VSCore* core)
      : Stream(std::move(nodes), videos), engine_(std::move(e)) {
    gpu_ = std::move(gpu);
    plan_ = engine_->plan();
    const bool vulkan = engine_->format() == AV_PIX_FMT_VULKAN;
    const AVPixelFormat format = vulkan ? engine_->sw_format() : engine_->format();
    vi_.width = engine_->width();
    vi_.height = engine_->height();
    AVRational fps;  // VapourSynth takes reduced fractions only
    av_reduce(&fps.num, &fps.den, engine_->fps().num, engine_->fps().den, INT_MAX);
    vi_.fpsNum = fps.num;
    vi_.fpsDen = fps.den;
    vi_.numFrames = static_cast<int>(engine_->frames());
    for (const Format& f : kFormats)
      if (f.av == format) vsapi->queryVideoFormat(&vi_.format, f.family, f.type, f.bits, f.sub_w, f.sub_h, core);
    if (vulkan) {
      const std::string name = av_get_pix_fmt_name(format);
      if (!vi_.format.numPlanes)
        throw Error("the graph ends in Vulkan frames of the format " + name +
                    ", which VapourSynth does not have: end it with libplacebo=format=yuv420p (or another planar format) or hwdownload,format=" + name);
      if (!gpu_) throw Error("the graph ends in Vulkan frames: " + no_gpu + ". End it with hwdownload,format=" + name);
      copy_ = gpu_->copier(format, vi_.width, vi_.height);
    }
    VSCoreInfo info;
    vsapi->getCoreInfo(core, &info);
    // about as many requests as threads are under way
    const int64_t bytes = av_image_get_buffer_size(format, vi_.width, vi_.height, 1);
    const int64_t most = int64_t{vulkan ? 256 : 1024} << 20;
    engine_->expect_disorder(int64_t{2} * info.numThreads);
    reach_ = info.numThreads;
    engine_->keep_unused(std::min<int64_t>(int64_t{2} * info.numThreads, most / std::max<int64_t>(bytes, 1)));
  }

  lavfi::Fields fields;

 private:
  VSNode* create(const char* name, int mode, const std::vector<VSFilterDependency>& deps, VSCore* core) override {
    const int n = static_cast<int>(deps.size());
    if (copy_) return vsapi->createVideoFilterEx2(name, &vi_, get_frame, free, mode, ffGPUOutput, deps.data(), n, this, core);
    return vsapi->createVideoFilter2(name, &vi_, get_frame, free, mode, deps.data(), n, this, core);
  }
  const VSFrame* make(int n, Host& host, Clock::time_point& made) override {
    engine_->expect(open_requests());
    const FramePtr f(av_frame_clone(engine_->get(n, &host)));
    if (!f) throw Error("out of memory");
    made = Clock::now();
    return to_vs(f.get(), n, vi_, fields, copy_ ? gpu_.get() : nullptr, copy_.get(), host.core);
  }
  std::vector<lavfi::Span> missing(int64_t last) const override { return engine_->missing(last); }
  lavfi::Plan plan() const override { return engine_->plan(); }
  lavfi::Stats& stats() override { return engine_->stats; }
  bool keep_taken() const override { return engine_->started_late(); }

  std::unique_ptr<lavfi::SharedCopy> copy_;  // of the output, when that is on the GPU
  std::unique_ptr<lavfi::VideoEngine> engine_;
  VSVideoInfo vi_{};
};

// The speakers of an output. FFmpeg may not know them, or name some that VapourSynth lacks: then the usual ones for this
// number of channels, or else the first ones.
uint64_t layout_for(uint64_t mask, int channels) {
  constexpr uint64_t kKnown = 0x3FFFF | uint64_t{0x7F} << acStereoLeft;  // VSAudioChannels
  if (mask && !(mask & ~kKnown)) return mask;
  AVChannelLayout l{};
  av_channel_layout_default(&l, channels);
  mask = l.order == AV_CHANNEL_ORDER_NATIVE ? l.u.mask : 0;
  av_channel_layout_uninit(&l);
  if (mask && !(mask & ~kKnown)) return mask;
  mask = 0;
  for (int bit = 0; bit < 64 && channels > 0; ++bit)
    if (kKnown >> bit & 1) mask |= uint64_t{1} << bit, --channels;
  if (channels) throw Error("VapourSynth has at most 25 channels, the sound has " + std::to_string(25 + channels));
  return mask;
}

class SoundStream : public Stream {
 protected:
  SoundStream(std::vector<Node> nodes, size_t videos, AVSampleFormat format, int rate, uint64_t mask, int channels, int64_t samples,
              VSCore* core)
      : Stream(std::move(nodes), videos) {
    kind_ = 'A';
    const int bits = format == AV_SAMPLE_FMT_S16 ? 16 : 32;
    if (!vsapi->queryAudioFormat(&ai_.format, format == AV_SAMPLE_FMT_FLT ? stFloat : stInteger, bits, layout_for(mask, channels), core))
      throw Error("VapourSynth does not have the format of the sound");
    if (samples > int64_t{INT_MAX} * VS_AUDIO_FRAME_SAMPLES) throw Error("the output has too many samples");
    ai_.sampleRate = rate;
    ai_.numSamples = samples;
  }

  // start and count: of the frame
  virtual void get(void* dst, int64_t start, int count, Host& host) = 0;
  virtual void properties(VSMap*, int64_t, int) const {}

  VSAudioInfo ai_{};

 private:
  VSNode* create(const char* name, int mode, const std::vector<VSFilterDependency>& deps, VSCore* core) override {
    return vsapi->createAudioFilter2(name, &ai_, get_frame, free, mode, deps.data(), static_cast<int>(deps.size()), this, core);
  }
  std::pair<int64_t, int64_t> range(int n) const override {
    const int64_t start = int64_t{n} * VS_AUDIO_FRAME_SAMPLES;
    return {start, std::min(start + VS_AUDIO_FRAME_SAMPLES, ai_.numSamples) - 1};
  }
  const VSFrame* make(int n, Host& host, Clock::time_point& made) override {
    const auto [start, last] = range(n);
    const int count = static_cast<int>(last - start + 1);
    std::vector<uint32_t> packed(static_cast<size_t>(VS_AUDIO_FRAME_SAMPLES) * ai_.format.numChannels);
    get(packed.data(), start, count, host);
    made = Clock::now();
    VSFrame* f = vsapi->newAudioFrame(&ai_.format, count, nullptr, host.core);
    if (ai_.format.bytesPerSample == 2)
      split(f, reinterpret_cast<const uint16_t*>(packed.data()), count);
    else
      split(f, packed.data(), count);
    properties(vsapi->getFramePropertiesRW(f), start, count);
    return f;
  }
  template <class T>
  void split(VSFrame* f, const T* s, int count) const {
    const int channels = ai_.format.numChannels;
    for (int c = 0; c < channels; ++c) {
      T* d = reinterpret_cast<T*>(vsapi->getWritePtr(f, c));
      for (int i = 0; i < count; ++i) d[i] = s[static_cast<int64_t>(i) * channels + c];
    }
  }
};

class AudioStream : public SoundStream {
 public:
  AudioStream(std::unique_ptr<lavfi::AudioEngine> e, std::vector<Node> nodes, size_t videos, VSCore* core)
      : SoundStream(std::move(nodes), videos, e->format(), e->rate(), e->mask(), e->channels(), e->samples(), core), engine_(std::move(e)) {
    plan_ = engine_->plan();
    VSCoreInfo info;
    vsapi->getCoreInfo(core, &info);
    engine_->expect_disorder((int64_t{2} * info.numThreads + 1) * VS_AUDIO_FRAME_SAMPLES);
  }

 private:
  void get(void* dst, int64_t start, int count, Host& host) override { engine_->get(dst, start, count, &host); }
  void properties(VSMap* m, int64_t start, int count) const override {
    engine_->pieces(start, count, [m](const AVFrame& f) { set_measured(m, f); });
  }
  std::vector<lavfi::Span> missing(int64_t last) const override { return engine_->missing(last); }
  lavfi::Plan plan() const override { return engine_->plan(); }
  lavfi::Stats& stats() override { return engine_->stats; }
  bool keep_taken() const override { return engine_->started_late(); }

  std::unique_ptr<lavfi::AudioEngine> engine_;
};

// Sound that is data in PCM, decoded.
class DecodedStream : public SoundStream {
 public:
  DecodedStream(const Node& node, const lavfi::AudioInput& in, int channels, VSCore* core)
      : SoundStream({node}, 0, AV_SAMPLE_FMT_FLT, in.rate, 0, channels, in.samples, core), decoder_(in, channels) {
    plan_.rate = {in.rate, 1};
    plan_.inputs.push_back({0, false, plan_.rate, in.samples, 2048});  // (about a burst)
    read_on_ = false;
  }

 private:
  void get(void* dst, int64_t start, int count, Host& host) override {
    decoder_.get(static_cast<float*>(dst), start, count, &host);
  }
  std::vector<lavfi::Span> missing(int64_t) const override { return {}; }  // (the decoder asks for all it needs)
  lavfi::Plan plan() const override { return plan_; }
  lavfi::Stats& stats() override { return stats_; }
  // Two requests at different places take the window of the decoder from each other: each has to have all it needs in the end.
  bool keep_taken() const override { return true; }

  lavfi::BurstDecoder decoder_;
  lavfi::Stats stats_;
};

// Arguments that were not given are left alone.
bool arg(const VSMap* in, const char* key, int64_t& v) { return prop_int(in, key, v); }

void options(const VSMap* in, lavfi::Options& o) {
  int64_t v = 0;
  int err = 0;
  int lengths = 0;
  if (arg(in, "frames", v)) {
    if (v <= 0) throw Error("frames must be at least 1");
    o.frames = v;
    ++lengths;
  }
  if (arg(in, "count", v) && v) {
    o.count = true;
    ++lengths;
  }
  const double duration = vsapi->mapGetFloat(in, "duration", 0, &err);
  if (!err) {
    if (!(duration > 0)) throw Error("duration must be greater than 0");
    o.duration = av_d2q(duration, 1000000);
    ++lengths;
  }
  if (lengths > 1) throw Error("give only one of frames, duration and count=True");
  if (arg(in, "preroll", v)) o.preroll = std::max<int64_t>(v, -1);  // -1: always from frame 0
  if (arg(in, "cache", v)) {
    if (v < 1 || v > INT_MAX) throw Error("cache must be at least 1");
    o.cache = static_cast<int>(v);
  }
  if (arg(in, "threads", v)) {
    if (v < 0 || v > INT_MAX) throw Error("threads must not be negative");
    o.threads = static_cast<int>(v);
  }
}

struct Function {
  const char* name;
  bool vulkan;  // the graph's inputs and outputs are Vulkan frames
};
Function kFilter{"Filter", false}, kSource{"Source", false}, kFilterVk{"FilterVk", true}, kSourceVk{"SourceVk", true};

void VS_CC create(const VSMap* in, VSMap* out, void* function, VSCore* core, const VSAPI* api) {
  vsapi = api;
  int err = 0;
  const char* text = vsapi->mapGetData(in, "graph", 0, &err);
  const std::string graph = text ? text : "";
  const auto [name, on_vulkan] = *static_cast<const Function*>(function);
  try {
    if (!text) throw Error("the argument graph is missing");
    std::vector<Node> nodes, sounds;
    for (int i = 0; i < vsapi->mapNumElements(in, "clips"); ++i) nodes.emplace_back(vsapi->mapGetNode(in, "clips", i, nullptr), FreeNode());
    for (int i = 0; i < vsapi->mapNumElements(in, "audio"); ++i) sounds.emplace_back(vsapi->mapGetNode(in, "audio", i, nullptr), FreeNode());

    lavfi::Options opt;
    if (on_vulkan) opt.cache = 6;
    options(in, opt);
    std::shared_ptr<lavfi::VulkanDevice> vulkan;
    std::shared_ptr<GpuCore> gpu;
    std::string no_gpu;
    if (on_vulkan) {
      gpu = GpuCore::get(core, vsapi, no_gpu);
      vulkan = gpu ? gpu->device : lavfi::VulkanDevice::get();
      for (Node& n : nodes)
        if (!gpu && on_gpu(n.get())) n = download(n, core);
    }
    opt.hw_device = [vulkan]() mutable {
      if (!vulkan) vulkan = lavfi::VulkanDevice::get();
      return vulkan->ref();
    };
    const char* everywhere = std::getenv("AVSLAVFI_LOG");
    const char* given = vsapi->mapGetData(in, "log", 0, &err);
    const std::string path = given ? given : everywhere ? everywhere : "";
    const std::shared_ptr<lavfi::Trace> log = path.empty() ? nullptr : lavfi::Trace::open(path);

    const lavfi::Shape shape = lavfi::shape_of(graph, opt.hw_device);
    if (shape.outputs.empty()) throw Error("the graph has no open output");
    std::vector<lavfi::Clip> inputs(std::max(nodes.size(), sounds.size()));
    for (size_t i = 0; i < nodes.size(); ++i) inputs[i].video = video_input(nodes[i], i, shape.reads_video, on_vulkan ? vulkan.get() : nullptr, gpu);
    std::vector<bool> single;  // clips of single fields
    for (size_t i = 0; i < nodes.size(); ++i) {
      int64_t v = 0;
      single.push_back(shape.reads_video && prop_int(vsapi->getFramePropertiesRO(wait_for(nodes[i].get(), 0).get()), "_Field", v));
    }
    const size_t videos = nodes.size();
    for (size_t i = 0; i < sounds.size(); ++i) inputs[i].audio = audio_input(sounds[i], videos + i);
    nodes.insert(nodes.end(), sounds.begin(), sounds.end());
    const std::vector<lavfi::Fields> fields = lavfi::fields_of(graph, single);
    std::vector<AVPixelFormat> formats;
    if (on_vulkan) formats.push_back(AV_PIX_FMT_VULKAN);
    for (const Format& f : kFormats) formats.push_back(f.av);

    Host host{core};
    std::vector<std::unique_ptr<Stream>> streams;  // all of them before the first node: an error leaves nothing behind
    const auto add = [&](std::unique_ptr<Stream> s, const std::string& what) {
      if (log) s->log = log, s->log_number = log->add_filter(what);
      streams.push_back(std::move(s));
    };
    AVRational fps{0, 1};
    for (size_t i = 0; i < shape.outputs.size(); ++i) {
      if (shape.outputs[i] != AVMEDIA_TYPE_VIDEO) continue;
      auto engine = std::make_unique<lavfi::VideoEngine>(graph, static_cast<int>(i), inputs, formats, opt, &host);
      if (!fps.num) fps = engine->fps();
      const std::string what = "video, " + engine->settings();
      auto s = std::make_unique<VideoStream>(std::move(engine), nodes, videos, gpu, no_gpu, core);
      if (!fields.empty()) s->fields = fields[std::min(i, fields.size() - 1)];
      add(std::move(s), what);
    }
    const size_t pictures = streams.size();
    if (opt.frames > 0) {  // for the sound: as long as the picture
      if (!pictures && !videos) throw Error("there is no picture: give the length with duration=seconds instead of frames");
      if (!pictures) fps = inputs[0].video->fps;
      av_reduce(&opt.duration.num, &opt.duration.den, opt.frames * fps.den, fps.num, INT_MAX);
    }
    const std::vector<AVSampleFormat> sample_formats{AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_FLT};
    for (size_t i = 0; i < shape.outputs.size(); ++i) {
      if (shape.outputs[i] != AVMEDIA_TYPE_AUDIO) continue;
      auto engine = std::make_unique<lavfi::AudioEngine>(graph, static_cast<int>(i), inputs, sample_formats, opt, &host);
      const std::string what = "audio, " + engine->settings();
      add(std::make_unique<AudioStream>(std::move(engine), nodes, videos, core), what);
    }
    for (size_t i = 0; i < streams.size(); ++i) {
      VSNode* node = streams[i]->node(name, core);
      if (!node) throw Error("VapourSynth did not accept the filter");
      streams[i].release();  // the node's
      vsapi->mapConsumeNode(out, i < pictures ? "clip" : "audio", node, maAppend);
    }
  } catch (const std::exception& e) {
    const char* hint = "";
    if (!on_vulkan && graph.find("_vulkan") != std::string::npos)
      hint = "\n(filters on Vulkan frames: use FilterVk or SourceVk, or put them between hwupload and hwdownload,format=...)";
    else if (on_vulkan && std::strstr(e.what(), "Impossible to convert"))
      hint = "\n(FFmpeg does not convert Vulkan frames by itself: do the clips differ in format, _Matrix or _Range? Is a "
             "filter in the graph that does not work on Vulkan frames?)";
    vsapi->mapSetError(out, (std::string(name) + ": " + e.what() + hint).c_str());
  }
}

void VS_CC create_decode(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* api) {
  vsapi = api;
  try {
    const Node node(vsapi->mapGetNode(in, "audio", 0, nullptr), FreeNode());
    int64_t channels = 8;
    prop_int(in, "channels", channels);
    if (channels < 1 || channels > 25) throw Error("channels must be 1 to 25");
    const lavfi::AudioInput sound = audio_input(node, 0);
    if (sound.channels != 2)
      throw Error("the sound must have the 2 channels that carry the data together, not " + std::to_string(sound.channels) + " (std.ShuffleChannels)");
    auto s = std::make_unique<DecodedStream>(node, sound, static_cast<int>(channels), core);
    VSNode* result = s->node("DecodeFromPCM", core);
    if (!result) throw Error("VapourSynth did not accept the filter");
    s.release();  // the node's
    vsapi->mapConsumeNode(out, "audio", result, maAppend);
  } catch (const std::exception& e) {
    vsapi->mapSetError(out, (std::string("DecodeFromPCM: ") + e.what()).c_str());
  }
}

void VS_CC version(const VSMap*, VSMap* out, void*, VSCore*, const VSAPI* api) {
  const unsigned v = avfilter_version();
  const std::string s = std::string("avslavfi " PLUGIN_VERSION ", FFmpeg ") + av_version_info() + ", libavfilter " +
                        std::to_string(v >> 16) + "." + std::to_string((v >> 8) & 255) + "." + std::to_string(v & 255) + ", " +
                        avfilter_license();
  api->mapSetData(out, "version", s.c_str(), -1, dtUtf8, maReplace);
}

}  // namespace

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin* plugin, const VSPLUGINAPI* api) {
  new_range = api->getAPIVersion() >= VS_MAKE_VERSION(4, 2);
  gpu_clips = api->getAPIVersion() >= VS_MAKE_VERSION(4, 3);
  // the members of newer APIs are not touched in an older VapourSynth
  api->configPlugin("com.emcodem.avslavfi", "lavfi", "FFmpeg filter graphs", VS_MAKE_VERSION(0, 1),
                    gpu_clips ? VS_MAKE_VERSION(4, 3) : VS_MAKE_VERSION(4, 0), 0, plugin);
#define COMMON "frames:int:opt;count:int:opt;cache:int:opt;threads:int:opt;duration:float:opt;log:data:opt;"
#define FILTER ":opt;graph:data:opt;preroll:int:opt;" COMMON "audio:anode[]:opt;"  // (Python wants no argument without a default after clips)
  const char *plain = "clip:vnode[]:opt;audio:anode[]:opt;", *vulkan = gpu_clips ? "clip:vnode[]:all:opt;audio:anode[]:opt;" : plain;
  api->registerFunction("Filter", "clips:vnode[]" FILTER, plain, create, &kFilter, plugin);
  api->registerFunction("Source", "graph:data;" COMMON, plain, create, &kSource, plugin);
  api->registerFunction("FilterVk", gpu_clips ? "clips:vnode[]:all" FILTER : "clips:vnode[]" FILTER, vulkan, create, &kFilterVk, plugin);
  api->registerFunction("SourceVk", "graph:data;" COMMON, vulkan, create, &kSourceVk, plugin);
#undef FILTER
#undef COMMON
  api->registerFunction("DecodeFromPCM", "audio:anode;channels:int:opt;", "audio:anode;", create_decode, nullptr, plugin);
  api->registerFunction("Version", "", "version:data;", version, nullptr, plugin);
}
