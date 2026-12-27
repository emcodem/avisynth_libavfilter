// VapourSynth adapter (namespace lavfi): Filter(clips, graph), Source(graph), Version(). Video only.
//
// VapourSynth does not let a filter wait for an input frame: it has to ask for frames and return. So a request asks for
// the frames the graph probably wants. If the graph wants another one all the same, the engine stops there (NotThere),
// the request asks for that one too, and goes on when it has come.
//
// Requests come in any order. A higher one runs the graph over the lower ones; their pictures stay in the engine's cache
// until they are asked for. VapourSynth runs one request at a time here (fmParallelRequests).
#include <VapourSynth4.h>

#include "core/engine.h"
#include "core/fields.h"
#include "core/trace.h"
#include "gpu/vulkan.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using lavfi::Clock;
using lavfi::Error;
using lavfi::FramePtr;
using Key = std::pair<size_t, int64_t>;  // clip, frame

const VSAPI* vsapi = nullptr;  // the same for the whole process
bool new_range = false;        // _Range (0 limited, 1 full) has replaced _ColorRange (0 full, 1 limited): API 4.2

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

// FFmpeg's planes are G, B, R, VapourSynth's R, G, B
int vs_plane(int ffmpeg_plane, const VSVideoFormat& f) { return f.colorFamily == cfRGB ? (ffmpeg_plane + 1) % 3 : ffmpeg_plane; }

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
  // travels with the frame through the graph: the output frame takes over the other properties of its source
  if (!(f->opaque_ref = hold(src, reinterpret_cast<const uint8_t*>(&kTag), sizeof(kTag)))) throw Error("out of memory");

  const VSMap* m = vsapi->getFramePropertiesRO(src);
  int64_t v = 0;
  if (prop_int(m, "_Primaries", v)) f->color_primaries = static_cast<AVColorPrimaries>(v);
  if (prop_int(m, "_Transfer", v)) f->color_trc = static_cast<AVColorTransferCharacteristic>(v);
  if (prop_int(m, "_Field", v)) {  // a single field (0 bottom, 1 top): progressive for FFmpeg
    if (v == 1) f->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
  } else if (prop_int(m, "_FieldBased", v) && (v == 1 || v == 2))
    f->flags |= AV_FRAME_FLAG_INTERLACED | (v == 2 ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
  return f;
}

const VSFrame* to_vs(const AVFrame* f, int n, const VSVideoInfo& vi, const lavfi::Fields& fields, VSCore* core) {
  const VSFrame* origin = nullptr;
  if (f->opaque_ref && f->opaque_ref->data == reinterpret_cast<const uint8_t*>(&kTag))
    origin = static_cast<const VSFrame*>(av_buffer_get_opaque(f->opaque_ref));
  VSFrame* dst = vsapi->newVideoFrame(&vi.format, vi.width, vi.height, origin, core);
  for (int p = 0; p < vi.format.numPlanes; ++p) {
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

  // what the filters measured: lavfi.signalstats.YAVG -> lavfi_signalstats_YAVG
  for (const AVDictionaryEntry* e = nullptr; (e = av_dict_iterate(f->metadata, e));) {
    std::string key = e->key;
    for (char& c : key)
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = '_';
    if (key.empty() || (key[0] >= '0' && key[0] <= '9')) key.insert(0, "_");
    vsapi->mapSetData(m, key.c_str(), e->value, -1, dtUtf8, maReplace);
  }
  return dst;
}

struct NotThere {  // an input frame that has not come yet
  Key key;
};

// A request for an output frame, between VapourSynth's calls.
struct Request {
  std::map<Key, Frame> frames;  // input frames that have come
  std::vector<Key> asked;       // and those on their way
  std::vector<Key> taken;       // by the graph, in this call
  lavfi::Trace::Request times{};
  lavfi::Stats stats;
};

// the `host` of the engine. No request: while the filter is made, when waiting is allowed
struct Host {
  Request* request = nullptr;
};

Frame wait_for(VSNode* node, int64_t n) {
  char err[512] = "";
  Frame f(vsapi->getFrame(static_cast<int>(n), node, err, sizeof(err)));
  if (!f) throw Error(std::string("input frame ") + std::to_string(n) + ": " + err);
  return f;
}

// used: false when the graph reads no video; then only the duration counts
lavfi::VideoInput video_input(const Node& node, size_t index, bool used) {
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

  in.get = [node, index, fmt = in.format](int64_t n, void* host) {
    Request* r = static_cast<Host*>(host)->request;
    if (!r) return to_ffmpeg(wait_for(node.get(), n).get(), fmt);
    const auto it = r->frames.find({index, n});
    if (it == r->frames.end()) throw NotThere{{index, n}};
    r->taken.push_back(it->first);
    return to_ffmpeg(it->second.get(), fmt);
  };
  return in;
}

class Stream {
 public:
  Stream(std::unique_ptr<lavfi::VideoEngine> e, std::vector<Node> nodes, VSCore* core)
      : nodes_(std::move(nodes)), engine_(std::move(e)), plan_(engine_->plan()) {
    vi_.width = engine_->width();
    vi_.height = engine_->height();
    AVRational fps;  // VapourSynth takes reduced fractions only
    av_reduce(&fps.num, &fps.den, engine_->fps().num, engine_->fps().den, INT_MAX);
    vi_.fpsNum = fps.num;
    vi_.fpsDen = fps.den;
    vi_.numFrames = static_cast<int>(engine_->frames());
    for (const Format& f : kFormats)
      if (f.av == engine_->format()) vsapi->queryVideoFormat(&vi_.format, f.family, f.type, f.bits, f.sub_w, f.sub_h, core);
    VSCoreInfo info;
    vsapi->getCoreInfo(core, &info);
    // about as many requests as threads are under way
    const int64_t bytes = av_image_get_buffer_size(engine_->format(), vi_.width, vi_.height, 1);
    engine_->keep_unused(std::min<int64_t>(int64_t{2} * info.numThreads, (int64_t{1} << 30) / std::max<int64_t>(bytes, 1)));
  }

  std::shared_ptr<lavfi::Trace> log;
  int log_number = 0;
  lavfi::Fields fields;

  VSNode* node(const char* name, VSCore* core) {
    std::vector<VSFilterDependency> deps;
    for (const auto& i : plan_.inputs) deps.push_back({nodes_[i.clip].get(), rpGeneral});
    source_ = deps.empty();
    return vsapi->createVideoFilter2(name, &vi_, get_frame, free, source_ ? fmUnordered : fmParallelRequests, deps.data(),
                                     static_cast<int>(deps.size()), this, core);
  }

 private:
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
      delete request;
      *data = nullptr;
    }
    return out;
  }

  // Both: true when the request is finished; false when it has asked for input frames.
  bool begin(int n, Request& r, VSFrameContext* ctx, VSCore* core, const VSFrame*& out) {
    r.times.kind = 'V';
    r.times.n = n;
    r.times.arrived = Clock::now();
    if (source_) return go_on(n, r, ctx, core, out);
    std::vector<Key> want;
    {
      std::lock_guard<std::mutex> l(plan_lock_);  // (another request may be running the engine)
      want = plan_.wanted(n);
      if (want.empty()) {  // probably made already; but a request has to ask for something before its turn
        const auto& i = plan_.inputs[0];
        want.emplace_back(i.clip, std::clamp<int64_t>(av_rescale_q(n, av_inv_q(plan_.fps), av_inv_q(i.rate)), 0, i.length - 1));
      }
    }
    ask(want, r, ctx);
    return false;
  }

  bool go_on(int n, Request& r, VSFrameContext* ctx, VSCore* core, const VSFrame*& out) {
    for (const Key& k : r.asked) {
      const int i = static_cast<int>(k.second);
      if (const VSFrame* f = vsapi->getFrameFilter(i, nodes_[k.first].get(), ctx)) r.frames[k] = Frame(f);
      vsapi->releaseFrameEarly(nodes_[k.first].get(), i, ctx);  // r has it
    }
    r.asked.clear();
    const Clock::time_point now = Clock::now();
    if (r.times.fetched == Clock::time_point{}) r.times.fetched = r.times.locked = now;

    engine_->stats = {};
    Host host{&r};
    FramePtr f;
    std::vector<Key> want;
    try {
      f.reset(av_frame_clone(engine_->get(n, &host)));
      if (!f) throw Error("out of memory");
    } catch (const NotThere& e) {
      want = engine_->missing(n);
      want.push_back(e.key);
    }
    add(r.stats, engine_->stats);
    {
      std::lock_guard<std::mutex> l(plan_lock_);
      plan_ = engine_->plan();
    }
    if (!f) {
      // What the graph has taken is not needed again, except when another request makes it start somewhere else
      // meanwhile. Two of those could go on forever if they had to fetch everything again; so they keep it. From the start
      // (that can be the whole clip) this cannot happen: only a lower request starts such a graph again.
      if (!engine_->started_late())
        for (const Key& k : r.taken) r.frames.erase(k);
      r.taken.clear();
      ask(want, r, ctx);
      return false;
    }
    r.times.made = Clock::now();
    out = to_vs(f.get(), n, vi_, fields, core);
    r.times.done = Clock::now();
    if (log) log->add(log_number, r.times, r.stats);
    return true;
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

  std::vector<Node> nodes_;
  std::unique_ptr<lavfi::VideoEngine> engine_;
  VSVideoInfo vi_{};
  bool source_ = false;
  std::mutex plan_lock_;
  lavfi::Plan plan_;  // of the engine, after its last run
};

// Arguments that were not given are left alone.
bool arg(const VSMap* in, const char* key, int64_t& v) { return prop_int(in, key, v); }

lavfi::Options options(const VSMap* in) {
  lavfi::Options o;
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
  return o;
}

void VS_CC create(const VSMap* in, VSMap* out, void*, VSCore* core, const VSAPI* api) {
  vsapi = api;
  int err = 0;
  const std::string graph = vsapi->mapGetData(in, "graph", 0, nullptr);
  const bool source = vsapi->mapNumElements(in, "clips") < 0;
  const char* name = source ? "Source" : "Filter";
  try {
    std::vector<Node> nodes;
    for (int i = 0; i < vsapi->mapNumElements(in, "clips"); ++i) nodes.emplace_back(vsapi->mapGetNode(in, "clips", i, nullptr), FreeNode());

    lavfi::Options opt = options(in);
    std::shared_ptr<lavfi::VulkanDevice> vulkan;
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
    if (std::count(shape.outputs.begin(), shape.outputs.end(), AVMEDIA_TYPE_AUDIO))
      throw Error("the graph gives sound: only pictures are supported under VapourSynth");
    std::vector<lavfi::Clip> inputs(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) inputs[i].video = video_input(nodes[i], i, shape.reads_video);
    std::vector<bool> single;  // clips of single fields
    for (size_t i = 0; i < nodes.size(); ++i) {
      int64_t v = 0;
      single.push_back(shape.reads_video && prop_int(vsapi->getFramePropertiesRO(wait_for(nodes[i].get(), 0).get()), "_Field", v));
    }
    const std::vector<lavfi::Fields> fields = lavfi::fields_of(graph, single);
    std::vector<AVPixelFormat> formats;
    for (const Format& f : kFormats) formats.push_back(f.av);

    Host host;
    std::vector<std::unique_ptr<Stream>> streams;  // all of them before the first node: an error leaves nothing behind
    for (size_t i = 0; i < shape.outputs.size(); ++i) {
      auto engine = std::make_unique<lavfi::VideoEngine>(graph, static_cast<int>(i), inputs, formats, opt, &host);
      const std::string what = "video, " + engine->settings();
      streams.push_back(std::make_unique<Stream>(std::move(engine), nodes, core));
      if (!fields.empty()) streams.back()->fields = fields[std::min(i, fields.size() - 1)];
      if (log) streams.back()->log = log, streams.back()->log_number = log->add_filter(what);
    }
    for (auto& s : streams) {
      VSNode* node = s->node(name, core);
      if (!node) throw Error("VapourSynth did not accept the filter");
      s.release();  // the node's
      vsapi->mapConsumeNode(out, "clip", node, maAppend);
    }
  } catch (const std::exception& e) {
    vsapi->mapSetError(out, (std::string(name) + ": " + e.what()).c_str());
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
  api->configPlugin("com.emcodem.avslavfi", "lavfi", "FFmpeg filter graphs", VS_MAKE_VERSION(0, 1), VAPOURSYNTH_API_VERSION, 0,
                    plugin);
#define COMMON "frames:int:opt;count:int:opt;cache:int:opt;threads:int:opt;duration:float:opt;log:data:opt;"
  api->registerFunction("Filter", "clips:vnode[];graph:data;preroll:int:opt;" COMMON, "clip:vnode[];", create, nullptr, plugin);
  api->registerFunction("Source", "graph:data;" COMMON, "clip:vnode[];", create, nullptr, plugin);
#undef COMMON
  api->registerFunction("Version", "", "version:data;", version, nullptr, plugin);
}
