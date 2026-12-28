// AviSynth+ adapter: Lavfi(clips..., graph), LavfiSource(graph), LavfiVersion()
// LavfiVk(clips..., graph), LavfiVkSource(graph): the graph works on Vulkan frames; takes normal frames and the GPU token frames of mvtools,
// gives token frames
// LavfiDecodeFromPCM(clip): decodes data bursts in the PCM sound
//
// The k-th open video output and the k-th open audio output of a graph make the k-th clip. A graph with one output of a
// type gives it to every clip; without any, the picture / sound of the first input clip passes through.
#include "avs/capi.h"
#include "core/decode.h"
#include "core/engine.h"
#include "core/fields.h"
#include "core/trace.h"
#include "gpu/mvtools.h"
#include "gpu/vulkan.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/common.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace avs {
Api api;
bool Api::load(const void* caller) {
  HMODULE m = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<const wchar_t*>(caller), &m) ||
      !GetProcAddress(m, "avs_add_function"))
    m = GetModuleHandleW(L"avisynth.dll");
  if (!m) return false;
  bool all = true;
#define F(n) n = reinterpret_cast<n##_func>(reinterpret_cast<void*>(GetProcAddress(m, #n)));
  LAVFI_AVS_FUNCTIONS(F)
  LAVFI_AVS_NEWER_FUNCTIONS(F)
#undef F
#define F(n) all = all && n;
  LAVFI_AVS_FUNCTIONS(F)
#undef F
  return all;
}
}  // namespace avs

namespace {

using lavfi::Error;
using lavfi::FramePtr;
using PClip = avs::Clip;
using PVideoFrame = avs::Frame;
using avs::Env;
using avs::HostError;
using avs::VideoInfo;

struct Format {
  int avs;
  AVPixelFormat av;
};
// the first entry of an FFmpeg format is the one its output gets
constexpr Format kFormats[] = {
    {AVS_CS_YV12, AV_PIX_FMT_YUV420P},           {AVS_CS_I420, AV_PIX_FMT_YUV420P},
    {AVS_CS_YV16, AV_PIX_FMT_YUV422P},           {AVS_CS_YV24, AV_PIX_FMT_YUV444P},
    {AVS_CS_YV411, AV_PIX_FMT_YUV411P},          {AVS_CS_Y8, AV_PIX_FMT_GRAY8},
    {AVS_CS_YUV420P10, AV_PIX_FMT_YUV420P10LE},  {AVS_CS_YUV422P10, AV_PIX_FMT_YUV422P10LE},
    {AVS_CS_YUV444P10, AV_PIX_FMT_YUV444P10LE},  {AVS_CS_Y10, AV_PIX_FMT_GRAY10LE},
    {AVS_CS_YUV420P12, AV_PIX_FMT_YUV420P12LE},  {AVS_CS_YUV422P12, AV_PIX_FMT_YUV422P12LE},
    {AVS_CS_YUV444P12, AV_PIX_FMT_YUV444P12LE},  {AVS_CS_Y12, AV_PIX_FMT_GRAY12LE},
    {AVS_CS_YUV420P14, AV_PIX_FMT_YUV420P14LE},  {AVS_CS_YUV422P14, AV_PIX_FMT_YUV422P14LE},
    {AVS_CS_YUV444P14, AV_PIX_FMT_YUV444P14LE},  {AVS_CS_Y14, AV_PIX_FMT_GRAY14LE},
    {AVS_CS_YUV420P16, AV_PIX_FMT_YUV420P16LE},  {AVS_CS_YUV422P16, AV_PIX_FMT_YUV422P16LE},
    {AVS_CS_YUV444P16, AV_PIX_FMT_YUV444P16LE},  {AVS_CS_Y16, AV_PIX_FMT_GRAY16LE},
    {AVS_CS_Y32, AV_PIX_FMT_GRAYF32LE},
    {AVS_CS_YUVA420, AV_PIX_FMT_YUVA420P},       {AVS_CS_YUVA422, AV_PIX_FMT_YUVA422P},
    {AVS_CS_YUVA444, AV_PIX_FMT_YUVA444P},       {AVS_CS_YUVA420P10, AV_PIX_FMT_YUVA420P10LE},
    {AVS_CS_YUVA422P10, AV_PIX_FMT_YUVA422P10LE}, {AVS_CS_YUVA444P10, AV_PIX_FMT_YUVA444P10LE},
    {AVS_CS_YUVA422P12, AV_PIX_FMT_YUVA422P12LE}, {AVS_CS_YUVA444P12, AV_PIX_FMT_YUVA444P12LE},
    {AVS_CS_YUVA420P16, AV_PIX_FMT_YUVA420P16LE}, {AVS_CS_YUVA422P16, AV_PIX_FMT_YUVA422P16LE},
    {AVS_CS_YUVA444P16, AV_PIX_FMT_YUVA444P16LE},
    {AVS_CS_RGBP, AV_PIX_FMT_GBRP},             {AVS_CS_RGBP10, AV_PIX_FMT_GBRP10LE},
    {AVS_CS_RGBP12, AV_PIX_FMT_GBRP12LE},        {AVS_CS_RGBP14, AV_PIX_FMT_GBRP14LE},
    {AVS_CS_RGBP16, AV_PIX_FMT_GBRP16LE},        {AVS_CS_RGBPS, AV_PIX_FMT_GBRPF32LE},
    {AVS_CS_RGBAP, AV_PIX_FMT_GBRAP},           {AVS_CS_RGBAP10, AV_PIX_FMT_GBRAP10LE},
    {AVS_CS_RGBAP12, AV_PIX_FMT_GBRAP12LE},      {AVS_CS_RGBAP14, AV_PIX_FMT_GBRAP14LE},
    {AVS_CS_RGBAP16, AV_PIX_FMT_GBRAP16LE},      {AVS_CS_RGBAPS, AV_PIX_FMT_GBRAPF32LE},
    {AVS_CS_BGR24, AV_PIX_FMT_BGR24},            {AVS_CS_BGR32, AV_PIX_FMT_BGRA},
    {AVS_CS_BGR48, AV_PIX_FMT_BGR48LE},          {AVS_CS_BGR64, AV_PIX_FMT_BGRA64LE},
    {AVS_CS_YUY2, AV_PIX_FMT_YUYV422},
};

struct Planes {
  int count;
  int id[4];
  bool bottom_up;  // interleaved RGB
};
Planes planes_of(const VideoInfo& vi) {
  if (!vi.IsPlanar()) return {1, {AVS_DEFAULT_PLANE}, vi.IsRGB()};
  if (vi.IsRGB()) return {vi.NumComponents(), {AVS_PLANAR_G, AVS_PLANAR_B, AVS_PLANAR_R, AVS_PLANAR_A}, false};
  return {vi.NumComponents(), {AVS_PLANAR_Y, AVS_PLANAR_U, AVS_PLANAR_V, AVS_PLANAR_A}, false};
}

constexpr int kAlign = 64;  // what FFmpeg's SIMD code may expect of planes and strides

void release_frame(void* frame, uint8_t*) { delete static_cast<PVideoFrame*>(frame); }

AVBufferRef* hold(const PVideoFrame& f, const BYTE* data, size_t size) {
  auto* ref = new PVideoFrame(f);
  AVBufferRef* b = av_buffer_create(const_cast<BYTE*>(data), size, release_frame, ref, AV_BUFFER_FLAG_READONLY);
  if (!b) delete ref;
  return b;
}

bool prop_int(const AVS_Map* m, const char* key, int64_t& v, const Env& env) {
  int err = 0;
  const int64_t x = avs::api.avs_prop_get_int(env.c(), m, key, 0, &err);
  if (!err) v = x;
  return !err;
}

const int64_t kTag = 0x4956414C;  // marks our AVFrame::opaque_ref

// the plane with mvtools' mark
int mark_plane(const VideoInfo& vi) { return !vi.IsPlanar() ? AVS_DEFAULT_PLANE : vi.IsRGB() ? AVS_PLANAR_R : AVS_PLANAR_Y; }

bool is_token(const PVideoFrame& f, const VideoInfo& vi, MvgpuFrame& t) {
  const int p = mark_plane(vi);
  return lavfi::read_mark(f.GetReadPtr(p), static_cast<size_t>(f.GetRowSize(p)), t);
}

// what an AviSynth frame says besides its pixels
void describe(AVFrame* f, const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, int n, const Env& env) {
  // travels with the frame through the graph: the output frame takes over the other properties of its source
  if (!(f->opaque_ref = hold(src, reinterpret_cast<const BYTE*>(&kTag), sizeof(kTag)))) throw Error("out of memory");

  const AVS_Map* m = avs::api.avs_get_frame_props_ro(env.c(), src.c());
  int64_t v = 0;
  if (prop_int(m, "_Primaries", v, env)) f->color_primaries = static_cast<AVColorPrimaries>(v);
  if (prop_int(m, "_Transfer", v, env)) f->color_trc = static_cast<AVColorTransferCharacteristic>(v);

  // _FieldBased: 0 progressive, 1 bottom field first, 2 top field first. Without it, a clip with a parity is interlaced.
  // With 0 the parity still says which field comes first (separatefields wants to know); bottom field first is no
  // different from no parity then. A single field is progressive for FFmpeg; the flag says whether it is a top field.
  bool top = clip.GetParity(n), interlaced = false;
  if (!vi.IsFieldBased()) {
    if (!prop_int(m, "_FieldBased", v, env))
      interlaced = top || vi.IsBFF();
    else if (v == 1 || v == 2)
      interlaced = true, top = v == 2;
  }
  if (interlaced) f->flags |= AV_FRAME_FLAG_INTERLACED;
  if (top) f->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
}

FramePtr wrap(const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, AVPixelFormat fmt, int n,
              const Env& env) {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  f->format = fmt;
  f->width = vi.width;
  f->height = vi.height;

  const Planes pl = planes_of(vi);
  bool direct = !pl.bottom_up;  // FFmpeg reads AviSynth's memory in place
  for (int p = 0; p < pl.count; ++p)
    direct = direct && !(reinterpret_cast<uintptr_t>(src.GetReadPtr(pl.id[p])) % kAlign) &&
             !(src.GetPitch(pl.id[p]) % kAlign);
  if (!direct && av_frame_get_buffer(f.get(), 0) < 0) throw Error("out of memory");
  for (int p = 0; p < pl.count; ++p) {
    const BYTE* s = src.GetReadPtr(pl.id[p]);
    const int pitch = src.GetPitch(pl.id[p]), rows = src.GetHeight(pl.id[p]);
    if (direct) {
      f->data[p] = const_cast<BYTE*>(s);
      f->linesize[p] = pitch;
      if (!(f->buf[p] = hold(src, s, static_cast<size_t>(pitch) * rows))) throw Error("out of memory");
    } else {
      avs::api.avs_bit_blt(env.c(), f->data[p], f->linesize[p], pl.bottom_up ? s + static_cast<ptrdiff_t>(pitch) * (rows - 1) : s,
                  pl.bottom_up ? -pitch : pitch, src.GetRowSize(pl.id[p]), rows);
    }
  }
  describe(f.get(), src, clip, vi, n, env);
  return f;
}

// Input frames that were fetched, and uploaded for LavfiVk, before it was the turn of their request.
class ReadyFrames {
 public:
  using Key = std::pair<size_t, int64_t>;  // clip, frame
  void add(const Key& k, FramePtr f) {
    std::lock_guard<std::mutex> l(m_);
    frames_.emplace(k, std::move(f));
  }
  FramePtr take(const Key& k) {  // null: not there
    std::lock_guard<std::mutex> l(m_);
    const auto it = frames_.find(k);
    if (it == frames_.end()) return nullptr;
    FramePtr f = std::move(it->second);
    frames_.erase(it);
    return f;
  }

 private:
  std::mutex m_;
  std::multimap<Key, FramePtr> frames_;  // (two requests can bring the same one)
};

// the `host` of the engines
struct Host {
  const Env& env;
  ReadyFrames* ready = nullptr;

  FramePtr take(size_t index, int64_t n) const { return ready ? ready->take({index, n}) : nullptr; }
};

FramePtr to_ffmpeg(const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, AVPixelFormat fmt, int n,
                   const Env& env) {
  MvgpuFrame h;
  if (is_token(src, vi, h))
    throw Error("an input clip has GPU token frames: use LavfiVk, or put CudaDownload() in front of Lavfi");
  return wrap(src, clip, vi, fmt, n, env);
}

// token: write only this mark instead of pixels
PVideoFrame to_avs(const AVFrame* f, const VideoInfo& vi, const MvgpuFrame* token, const Env& env) {
  const PVideoFrame* origin = nullptr;
  if (f->opaque_ref && f->opaque_ref->data == reinterpret_cast<const uint8_t*>(&kTag))
    origin = static_cast<const PVideoFrame*>(av_buffer_get_opaque(f->opaque_ref));
  PVideoFrame dst = avs::new_frame(vi, origin, env);
  const Planes pl = planes_of(vi);
  if (token) {
    const int p = mark_plane(vi);
    if (lavfi::mvtools().frame_write(dst.GetWritePtr(p), static_cast<size_t>(dst.GetRowSize(p)), token))
      throw Error("the frame cannot hold mvtools' mark");
  }
  for (int p = 0; p < pl.count && !token; ++p) {
    BYTE* d = dst.GetWritePtr(pl.id[p]);
    const int pitch = dst.GetPitch(pl.id[p]), rows = dst.GetHeight(pl.id[p]);
    avs::api.avs_bit_blt(env.c(), pl.bottom_up ? d + static_cast<ptrdiff_t>(pitch) * (rows - 1) : d, pl.bottom_up ? -pitch : pitch,
                f->data[p], f->linesize[p], dst.GetRowSize(pl.id[p]), rows);
  }

  AVS_Map* m = avs::api.avs_get_frame_props_rw(env.c(), dst.c());
  const auto set = [&](const char* key, bool known, int64_t v) {
    if (known)
      avs::api.avs_prop_set_int(env.c(), m, key, v, AVS_PROPAPPENDMODE_REPLACE);
    else
      avs::api.avs_prop_delete_key(env.c(), m, key);
  };
  set("_Matrix", f->colorspace != AVCOL_SPC_UNSPECIFIED, f->colorspace);
  set("_Primaries", f->color_primaries != AVCOL_PRI_UNSPECIFIED && f->color_primaries, f->color_primaries);
  set("_Transfer", f->color_trc != AVCOL_TRC_UNSPECIFIED && f->color_trc, f->color_trc);
  set("_ColorRange", f->color_range != AVCOL_RANGE_UNSPECIFIED, f->color_range == AVCOL_RANGE_JPEG ? 0 : 1);
  set("_ChromaLocation", f->chroma_location != AVCHROMA_LOC_UNSPECIFIED, f->chroma_location - 1);
  if (!vi.IsFieldBased())  // (fields keep that of their frame, as after AviSynth's SeparateFields)
    set("_FieldBased", true,
        !(f->flags & AV_FRAME_FLAG_INTERLACED) ? 0 : f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? 2 : 1);
  set("_SARNum", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.num);
  set("_SARDen", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.den);
  set("_DurationNum", true, vi.fps_denominator);
  set("_DurationDen", true, vi.fps_numerator);

  // what the filters measured (signalstats, cropdetect, scdet, ...): lavfi.signalstats.YAVG -> lavfi_signalstats_YAVG
  for (const AVDictionaryEntry* e = nullptr; (e = av_dict_iterate(f->metadata, e));) {
    std::string key = e->key;
    for (char& c : key)
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = '_';
    if (key.empty() || (key[0] >= '0' && key[0] <= '9')) key.insert(0, "_");
    avs::api.avs_prop_set_data(env.c(), m, key.c_str(), e->value, -1, AVS_PROPAPPENDMODE_REPLACE);
  }
  return dst;
}

struct SampleFormat {
  int avs;
  AVSampleFormat av;
};
constexpr SampleFormat kSampleFormats[] = {
    {AVS_SAMPLE_INT16, AV_SAMPLE_FMT_S16},
    {AVS_SAMPLE_INT32, AV_SAMPLE_FMT_S32},
    {AVS_SAMPLE_FLOAT, AV_SAMPLE_FMT_FLT},
    {AVS_SAMPLE_INT8, AV_SAMPLE_FMT_U8},
};

// The frames of a clip as Vulkan frames; shared by the outputs of a graph.
class VulkanReader {
 public:
  VulkanReader(std::shared_ptr<lavfi::VulkanDevice> dev, AVPixelFormat fmt, int width, int height, uint64_t environment)
      : dev_(std::move(dev)), fmt_(fmt), width_(width), height_(height), environment_(environment),
        frames(dev_->frames(fmt, width, height).release(), lavfi::BufferUnref()) {}
  FramePtr read(const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, int n, const Env& env) {
    MvgpuFrame h;
    const bool token = is_token(src, vi, h);
    std::unique_lock<std::mutex> l(m_);  // one at a time; other requests can run the graph meanwhile
    if (!token) return lavfi::VulkanDevice::upload(frames.get(), wrap(src, clip, vi, fmt_, n, env).get());
    if (!exchange_) exchange_ = lavfi::TokenExchange::create(dev_, fmt_, width_, height_, environment_);
    FramePtr f = exchange_->from_token(h, frames.get(), env.script_environment());
    l.unlock();
    describe(f.get(), src, clip, vi, n, env);
    return f;
  }

 private:
  std::shared_ptr<lavfi::VulkanDevice> dev_;
  AVPixelFormat fmt_;
  int width_, height_;
  uint64_t environment_;
  std::mutex m_;
  std::unique_ptr<lavfi::TokenExchange> exchange_;

 public:
  const std::shared_ptr<AVBufferRef> frames;
};

// used: false when the graph reads no video; then only the duration counts
lavfi::VideoInput video_input(const PClip& clip, size_t index, bool used, const std::shared_ptr<lavfi::VulkanDevice>& vulkan,
                              const Env& env) {
  const VideoInfo vi = clip.GetVideoInfo();
  lavfi::VideoInput in;
  for (const Format& f : kFormats)
    if (vi.IsColorSpace(f.avs)) {
      in.format = f.av;
      break;
    }
  in.width = vi.width;
  in.height = vi.height;
  av_reduce(&in.fps.num, &in.fps.den, vi.fps_numerator, vi.fps_denominator, INT_MAX);
  if (in.fps.num <= 0 || in.fps.den <= 0) in.fps = {25, 1};
  in.frames = vi.num_frames;
  if (!used) return in;

  // a graph wants the colour description before the first frame: the properties of frame 0 count for the clip
  const PVideoFrame first = clip.GetFrame(0);
  const AVS_Map* m = avs::api.avs_get_frame_props_ro(env.c(), first.c());
  int64_t v = 0, w = 0;
  if (prop_int(m, "_Matrix", v, env) && v >= 0 && v < AVCOL_SPC_NB) in.matrix = static_cast<AVColorSpace>(v);
  if (prop_int(m, "_ColorRange", v, env)) in.range = v == 0 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  if (prop_int(m, "_ChromaLocation", v, env) && v >= 0 && v <= 5) in.chroma = static_cast<AVChromaLocation>(v + 1);
  if (prop_int(m, "_SARNum", v, env) && prop_int(m, "_SARDen", w, env) && v > 0 && w > 0)
    av_reduce(&in.sar.num, &in.sar.den, v, w, INT_MAX);
  if (vi.IsRGB()) in.matrix = AVCOL_SPC_RGB, in.range = AVCOL_RANGE_JPEG;

  if (vulkan && in.format != AV_PIX_FMT_NONE) {
    auto reader = std::make_shared<VulkanReader>(vulkan, in.format, in.width, in.height, env.address_of(MVGPU_ENVIRONMENT_VAR));
    in.format = AV_PIX_FMT_VULKAN;
    in.hw_frames = reader->frames;
    in.get = [clip, index, vi, reader](int64_t n, void* host) {
      const auto& h = *static_cast<Host*>(host);
      if (FramePtr f = h.take(index, n)) return f;
      const int i = static_cast<int>(n);
      return reader->read(clip.GetFrame(i), clip, vi, i, h.env);
    };
    return in;
  }
  in.get = [clip, index, vi, fmt = in.format](int64_t n, void* host) {
    const auto& h = *static_cast<Host*>(host);
    if (FramePtr f = h.take(index, n)) return f;
    const int i = static_cast<int>(n);
    return to_ffmpeg(clip.GetFrame(i), clip, vi, fmt, i, h.env);
  };
  return in;
}

lavfi::AudioInput audio_input(const PClip& clip) {
  const VideoInfo vi = clip.GetVideoInfo();
  lavfi::AudioInput in;
  in.rate = vi.audio_samples_per_second;
  in.channels = vi.AudioChannels();
  in.samples = vi.num_audio_samples;
  if (vi.IsChannelMaskKnown()) {
    const unsigned mask = vi.GetChannelMask() & 0x3FFFF;  // the speakers of WAVEFORMATEXTENSIBLE, numbered as in FFmpeg
    if (av_popcount(mask) == in.channels) in.mask = mask;
  }
  const bool packed24 = vi.SampleType() == AVS_SAMPLE_INT24;  // FFmpeg has no such filter format: as 32 bit
  in.format = AV_SAMPLE_FMT_S32;
  for (const SampleFormat& f : kSampleFormats)
    if (vi.SampleType() == f.avs) in.format = f.av;
  in.get = [clip, packed24, channels = in.channels](void* dst, int64_t start, int count, void*) {
    clip.GetAudio(dst, start, count);
    if (!packed24) return;
    const auto* s = static_cast<const uint8_t*>(dst);
    auto* d = static_cast<uint32_t*>(dst);
    for (int64_t i = static_cast<int64_t>(count) * channels - 1; i >= 0; --i)  // in place, from the end
      d[i] = static_cast<uint32_t>(s[3 * i]) << 8 | static_cast<uint32_t>(s[3 * i + 1]) << 16 |
             static_cast<uint32_t>(s[3 * i + 2]) << 24;
  };
  return in;
}

using lavfi::Fields;
using lavfi::Clock;

// where a stream writes its requests; nowhere without a file
struct Log {
  std::shared_ptr<lavfi::Trace> file;
  int filter = 0;
  void add(const lavfi::Trace::Request& r, const lavfi::Stats& s) const {
    if (file) file->add(filter, r, s);
  }
};

// An output of the graph. Several clips can share one, so it has a lock of its own.
struct AudioStream {
  std::mutex m;
  std::unique_ptr<lavfi::AudioEngine> engine;
  Log log;

  void get(void* buf, int64_t start, int64_t count, const Env& env) {
    lavfi::Trace::Request r{'A', start, Clock::now(), {}, {}, {}, {}};
    r.fetched = r.arrived;
    std::lock_guard<std::mutex> l(m);
    r.locked = Clock::now();
    engine->stats = {};
    Host host{env};
    engine->get(buf, start, count, &host);
    r.made = r.done = Clock::now();
    log.add(r, engine->stats);
  }
};

// Requests of several threads (Prefetch) come at the same time and not in order, but a graph only runs forwards. So the
// lowest frame that somebody waits for goes first; it counts from its arrival, while its input frames are still being
// fetched. Only the engine itself runs alone: fetching before it and copying after it overlap with other requests.
//
// No deadlock: whoever is waited for here is busy with filters before this one, never with this one or those after it.
class VideoStream {
 public:
  explicit VideoStream(std::unique_ptr<lavfi::VideoEngine> e) : engine_(std::move(e)), plan_(engine_->plan()) {}
  ~VideoStream() {
    if (producer_) lavfi::mvtools().producer_destroy(producer_);  // no regenerate() runs after this
  }
  VideoStream(const VideoStream&) = delete;
  VideoStream& operator=(const VideoStream&) = delete;

  Log log;
  Fields fields;

  // Before the first request. A graph that sets the field order is asked for frame 0, which stays in the cache.
  void set_fields(const Fields& f, const Env& env) {
    fields = f;
    if (!f.decided) return;
    try {
      Host host{env};
      const int flags = engine_->get(0, &host)->flags;
      fields.top = flags & AV_FRAME_FLAG_TOP_FIELD_FIRST;
      fields.interlaced = flags & AV_FRAME_FLAG_INTERLACED;
    } catch (...) {  // the error comes again with the first request
      fields.decided = false;
    }
  }

  const lavfi::VideoEngine& engine() const { return *engine_; }
  AVPixelFormat format() const { return exchange_ ? engine_->sw_format() : engine_->format(); }
  // output on the GPU: token frames
  void share(std::shared_ptr<lavfi::VulkanDevice> dev, uint64_t environment) {
    exchange_ = lavfi::TokenExchange::create(std::move(dev), engine_->sw_format(), engine_->width(), engine_->height(), environment);
    producer_ = lavfi::mvtools().producer_create(regenerate, this, environment);
    if (!producer_) throw Error("mvtools did not accept the filter");
  }
  void use_inputs(std::vector<lavfi::Clip> inputs) { inputs_ = std::move(inputs); }  // the engine's, to fetch ahead

  PVideoFrame get(int n, const VideoInfo& vi, const Env& env) {
    lavfi::Trace::Request r{'V', n, Clock::now(), {}, {}, {}, {}};
    threads_ = std::max(threads_.load(), static_cast<int64_t>(avs::api.avs_get_env_property(env.c(), AVS_AEP_FILTERCHAIN_THREADS)));
    Turn turn(*this, n);
    const Fetched fetched(*this, turn.wanted, env);
    r.fetched = Clock::now();
    turn.wait();
    r.locked = Clock::now();
    MvgpuFrame h;
    const FramePtr f = run(n, env, exchange_ ? &h : nullptr);
    const lavfi::Stats stats = engine_->stats;
    r.made = Clock::now();
    turn.end();
    PVideoFrame out = to_avs(f.get(), vi, exchange_ ? &h : nullptr, env);
    r.done = Clock::now();
    log.add(r, stats);
    return out;
  }

 private:
  // a request's place in the queue
  class Turn {
   public:
    // urgent: does not wait for lower frames
    Turn(VideoStream& s, int64_t n, bool urgent = false) : s_(s), n_(n), urgent_(urgent) {
      std::lock_guard<std::mutex> l(s_.m_);
      if (!urgent_) at_ = s_.waiting_.insert(n_);
      s_.overlap_ = std::max(s_.overlap_, s_.waiting_.size());
      wanted = s_.plan_.wanted(n_, s_.together());
    }
    ~Turn() { end(); }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;

    void wait() {
      std::unique_lock<std::mutex> l(s_.m_);
      s_.next_.wait(l, [this] {
        return !s_.busy_ && (urgent_ || n_ == *s_.waiting_.begin() || (n_ >= s_.plan_.first && n_ <= s_.plan_.last));
      });
      s_.busy_ = has_turn_ = true;
      s_.engine_->keep_unused(s_.unused_frames());
      s_.engine_->expect_disorder(s_.together() > 1 ? 2 * s_.together() : 0);
    }
    void end() {
      if (ended_) return;
      ended_ = true;
      {
        std::lock_guard<std::mutex> l(s_.m_);
        if (!urgent_) s_.waiting_.erase(at_);
        if (has_turn_) {
          s_.plan_ = s_.engine_->plan();
          s_.busy_ = false;
        }
      }
      s_.next_.notify_all();
    }

    std::vector<ReadyFrames::Key> wanted;  // input frames to fetch before

   private:
    VideoStream& s_;
    const int64_t n_;
    const bool urgent_;
    bool has_turn_ = false, ended_ = false;
    std::multiset<int64_t>::iterator at_;
  };

  // input frames, there for the engine as long as the request runs
  class Fetched {
   public:
    Fetched(VideoStream& s, const std::vector<ReadyFrames::Key>& wanted, const Env& env) : s_(s) {
      keys_.reserve(wanted.size());
      try {
        for (const ReadyFrames::Key& k : wanted) {
          if (k.first >= s_.inputs_.size() || !s_.inputs_[k.first].video) continue;
          Host host{env};
          s_.ready_.add(k, s_.inputs_[k.first].video->get(k.second, &host));
          keys_.push_back(k);
        }
      } catch (...) {  // only a guess: if the graph does want that frame, the error comes again
      }
    }
    ~Fetched() {
      for (const ReadyFrames::Key& k : keys_) s_.ready_.take(k);  // (what the engine did not want)
    }
    Fetched(const Fetched&) = delete;
    Fetched& operator=(const Fetched&) = delete;

   private:
    VideoStream& s_;
    std::vector<ReadyFrames::Key> keys_;
  };

  // only for the one whose turn it is
  FramePtr run(int64_t n, const Env& env, MvgpuFrame* token) {
    Host host{env, &ready_};
    engine_->stats = {};
    const AVFrame* f = engine_->get(n, &host);
    if (token) *token = exchange_->to_token(f, producer_, static_cast<int>(n));
    FramePtr ref(av_frame_clone(f));  // stays when the engine drops the frame
    if (!ref) throw Error("out of memory");
    return ref;
  }

  // requests at a time: as many as Prefetch has threads, or more when there are several of them; 1: no threads
  int64_t together() const { return std::max({threads_.load(), static_cast<int64_t>(overlap_), int64_t{1}}); }

  // Frames to keep until somebody asks for them. Prefetch works on twice as many frames as it has threads; without it
  // there is one request at a time, and nothing is kept.
  int64_t unused_frames() const {
    if (together() < 2) return 0;
    const int64_t most = (exchange_ || engine_->format() == AV_PIX_FMT_VULKAN ? int64_t{256} : int64_t{1024}) << 20;
    const int bytes = av_image_get_buffer_size(format(), engine_->width(), engine_->height(), 1);
    return std::min(together() * 2, most / std::max(bytes, 1));
  }

  // mvtools dropped the picture of a token and wants it again
  static int regenerate(void* user, int32_t n, void* env, MvgpuFrame* out) {
    try {
      auto& s = *static_cast<VideoStream*>(user);
      lavfi::Trace::Request r{'R', n, Clock::now(), {}, {}, {}, {}};
      r.fetched = r.arrived;
      Turn turn(s, n, true);  // (mvtools may hold locks of its own here: do not wait for more than needed)
      turn.wait();
      r.locked = Clock::now();
      s.run(n, Env(env), out);
      r.made = r.done = Clock::now();
      s.log.add(r, s.engine_->stats);
      return 0;
    } catch (...) {
      return MVGPU_E_DEVICE;
    }
  }

  const std::unique_ptr<lavfi::VideoEngine> engine_;
  std::unique_ptr<lavfi::TokenExchange> exchange_;
  uint64_t producer_ = 0;
  std::vector<lavfi::Clip> inputs_;
  ReadyFrames ready_;

  std::mutex m_;  // for the rest; not held while the engine runs
  std::condition_variable next_;
  bool busy_ = false;                 // somebody has the engine
  std::multiset<int64_t> waiting_;    // frames asked for and not made yet
  size_t overlap_ = 0;                // most requests at a time so far
  std::atomic<int64_t> threads_{1};   // of Prefetch
  lavfi::Plan plan_;                  // of the engine, after its last run
};

// A filter for AviSynth. Requests of several threads come at the same time.
class Filter {
 public:
  virtual ~Filter() = default;
  virtual PVideoFrame GetFrame(int n, const Env& env) = 0;
  virtual void GetAudio(void* buf, int64_t start, int64_t count, const Env& env) = 0;
  virtual bool GetParity(int n) const = 0;
  const VideoInfo& info() const { return vi_; }

  // name: for error messages. f belongs to the clip.
  static AVS_Value make(std::unique_ptr<Filter> f, const char* name, const Env& env) {
    AVS_FilterInfo* fi = nullptr;
    AVS_Clip* c = avs::api.avs_new_c_filter(env.c(), &fi, avs_void, 0);
    fi->vi = f->vi_;
    f->name_ = name;
    fi->user_data = f.release();
    fi->get_frame = [](AVS_FilterInfo* p, int n) -> AVS_VideoFrame* {
      const Env e(p->env);
      Filter& self = of(p);
      try {
        return self.GetFrame(n, e).release();
      } catch (...) {
        p->error = self.message(e);
      }
      // AviSynth+ up to 3.7.5 can lose the error when threads fail at the same time: it must not find a null then
      return avs::api.avs_new_video_frame_a(e.c(), &p->vi, AVS_FRAME_ALIGN);
    };
    fi->get_audio = [](AVS_FilterInfo* p, void* buf, int64_t start, int64_t count) {
      const Env e(p->env);
      try {
        of(p).GetAudio(buf, start, count, e);
      } catch (...) {
        p->error = of(p).message(e);
      }
      return 0;
    };
    fi->get_parity = [](AVS_FilterInfo* p, int n) -> int { return of(p).GetParity(n); };
    fi->set_cache_hints = [](AVS_FilterInfo*, int hint, int) -> int {
      return hint == AVS_CACHE_GET_MTMODE ? AVS_MT_NICE_FILTER : 0;
    };
    fi->free_filter = [](AVS_FilterInfo* p) { delete &of(p); };
    AVS_Value v;
    avs::api.avs_set_to_clip(&v, c);
    avs::api.avs_release_clip(c);
    return v;
  }

 protected:
  VideoInfo vi_;

 private:
  static Filter& of(AVS_FilterInfo* p) { return *static_cast<Filter*>(p->user_data); }
  // the text of the exception that is being handled
  const char* message(const Env& env) const {
    try {
      throw;
    } catch (const HostError& e) {
      return env.save(e.message);
    } catch (const std::exception& e) {
      return env.save(std::string(name_) + ": " + e.what());
    }
  }
  const char* name_ = "";
};

class Lavfi : public Filter {
 public:
  // source: the first input clip (or null)
  Lavfi(PClip source, std::shared_ptr<VideoStream> video, std::shared_ptr<AudioStream> audio)
      : source_(std::move(source)), video_(std::move(video)), audio_(std::move(audio)) {
    if (source_) vi_ = source_.GetVideoInfo();
    if (video_) {
      const lavfi::VideoEngine& e = video_->engine();
      same_frames_ = source_ && vi_.num_frames == e.frames();
      vi_.width = e.width();
      vi_.height = e.height();
      vi_.pixel_type = 0;
      for (const Format& f : kFormats)
        if (f.av == video_->format()) {
          vi_.pixel_type = f.avs;
          break;
        }
      vi_.SetFPS(e.fps().num, e.fps().den);
      vi_.num_frames = static_cast<int>(e.frames());
      const Fields& f = video_->fields;
      vi_.SetFieldBased(f.single);
      if (f.decided) {
        vi_.Clear(f.top ? AVS_IT_BFF : AVS_IT_TFF);
        if (f.top || f.interlaced || f.single) vi_.Set(f.top ? AVS_IT_TFF : AVS_IT_BFF);
      }
    }
    if (audio_) {
      const lavfi::AudioEngine& e = *audio_->engine;
      vi_.audio_samples_per_second = e.rate();
      vi_.nchannels = e.channels();
      vi_.num_audio_samples = e.samples();
      for (const SampleFormat& f : kSampleFormats)
        if (f.av == e.format()) vi_.sample_type = f.avs;
      const bool known = e.mask() && e.mask() <= 0x3FFFF;
      vi_.SetChannelMask(known, known ? static_cast<unsigned>(e.mask()) : 0);
    }
  }

  PVideoFrame GetFrame(int n, const Env& env) override { return video_ ? video_->get(n, vi_, env) : source_.GetFrame(n); }
  void GetAudio(void* buf, int64_t start, int64_t count, const Env& env) override {
    if (audio_)
      audio_->get(buf, start, count, env);
    else if (source_)
      source_.GetAudio(buf, start, count);
  }
  bool GetParity(int n) const override {
    if (!video_) return source_ && source_.GetParity(n);
    const Fields& f = video_->fields;
    if (!f.decided && same_frames_) return source_.GetParity(n);
    const bool first = f.decided ? f.top : source_ && source_.GetParity(0);
    return first != (f.alternate && (n & 1));
  }

 private:
  PClip source_;
  std::shared_ptr<VideoStream> video_;
  std::shared_ptr<AudioStream> audio_;
  bool same_frames_ = false;
};

// Sound that is data in PCM, decoded; the picture passes through.
class Decoded : public Filter {
 public:
  Decoded(PClip source, int channels)
      : source_(std::move(source)), decoder_(audio_input(source_), channels) {
    vi_ = source_.GetVideoInfo();
    vi_.sample_type = AVS_SAMPLE_FLOAT;
    vi_.nchannels = channels;
    vi_.SetChannelMask(false, 0);
  }
  PVideoFrame GetFrame(int n, const Env&) override { return source_.GetFrame(n); }
  void GetAudio(void* buf, int64_t start, int64_t count, const Env& env) override {
    std::lock_guard<std::mutex> l(m_);
    Host host{env};
    decoder_.get(static_cast<float*>(buf), start, count, &host);
  }
  bool GetParity(int n) const override { return source_.GetParity(n); }

 private:
  PClip source_;
  std::mutex m_;
  lavfi::BurstDecoder decoder_;
};

// on_gpu: the graph's video inputs and outputs are Vulkan frames
AVS_Value create(const std::vector<PClip>& clips, const char* graph, bool on_gpu, lavfi::Options opt,
                const std::shared_ptr<lavfi::Trace>& trace, const Env& env) {
  const auto start_log = [&](auto& stream, const std::string& what) {
    if (trace) stream.log = {trace, trace->add_filter(what)};
  };
  std::shared_ptr<lavfi::VulkanDevice> vulkan;
  if (on_gpu) {
    lavfi::GpuId gpu;
    vulkan = lavfi::VulkanDevice::get(lavfi::mvtools_gpu(gpu) ? &gpu : nullptr);
  }
  opt.hw_device = [vulkan]() mutable {
    if (!vulkan) vulkan = lavfi::VulkanDevice::get();
    return vulkan->ref();
  };
  const lavfi::Shape shape = lavfi::shape_of(graph, opt.hw_device);
  const std::vector<AVMediaType>& types = shape.outputs;
  std::vector<lavfi::Clip> inputs;
  for (const PClip& c : clips) {
    const VideoInfo vi = c.GetVideoInfo();
    lavfi::Clip in;
    if (vi.HasVideo() && vi.num_frames > 0) in.video = video_input(c, inputs.size(), shape.reads_video, vulkan, env);
    if (vi.HasAudio() && vi.num_audio_samples > 0) in.audio = audio_input(c);
    inputs.push_back(std::move(in));
  }
  std::vector<AVPixelFormat> pixel_formats;
  if (on_gpu) pixel_formats.push_back(AV_PIX_FMT_VULKAN);
  for (const Format& f : kFormats)
    if (pixel_formats.empty() || pixel_formats.back() != f.av) pixel_formats.push_back(f.av);
  std::vector<AVSampleFormat> sample_formats;
  for (const SampleFormat& f : kSampleFormats) sample_formats.push_back(f.av);

  Host host{env};
  std::vector<std::shared_ptr<VideoStream>> video;
  std::vector<std::shared_ptr<AudioStream>> audio;
  std::vector<Fields> fields;
  for (size_t i = 0; i < types.size(); ++i)
    if (types[i] == AVMEDIA_TYPE_VIDEO) {
      video.push_back(std::make_shared<VideoStream>(
          std::make_unique<lavfi::VideoEngine>(graph, static_cast<int>(i), inputs, pixel_formats, opt, &host)));
      if (video.back()->engine().format() == AV_PIX_FMT_VULKAN) video.back()->share(vulkan, env.address_of(MVGPU_ENVIRONMENT_VAR));
      video.back()->use_inputs(inputs);
      if (fields.empty()) {  // (the engine has checked the graph)
        std::vector<bool> single;
        for (const PClip& c : clips) single.push_back(c.GetVideoInfo().IsFieldBased());
        fields = lavfi::fields_of(graph, single);
      }
      if (!fields.empty()) video.back()->set_fields(fields[std::min(i, fields.size() - 1)], env);
      start_log(*video.back(), "video, " + video.back()->engine().settings());
    }
  if (opt.frames > 0 && !opt.duration.den) {  // for the sound: as long as the picture
    AVRational fps{0, 1};
    if (!video.empty())
      fps = video[0]->engine().fps();
    else if (!inputs.empty() && inputs[0].video)
      fps = inputs[0].video->fps;
    else if (!types.empty())
      throw Error("there is no picture: give the length with duration=seconds instead of frames");
    if (fps.num > 0) av_reduce(&opt.duration.num, &opt.duration.den, opt.frames * fps.den, fps.num, INT_MAX);
  }
  for (size_t i = 0; i < types.size(); ++i)
    if (types[i] == AVMEDIA_TYPE_AUDIO) {
      audio.push_back(std::make_shared<AudioStream>());
      audio.back()->engine =
          std::make_unique<lavfi::AudioEngine>(graph, static_cast<int>(i), inputs, sample_formats, opt, &host);
      start_log(*audio.back(), "audio, " + audio.back()->engine->settings());
    }
  if (types.empty()) throw Error("the graph has no open output");

  const auto pick = [](const auto& v, size_t i) { return v.empty() ? nullptr : v.size() == 1 ? v[0] : i < v.size() ? v[i] : nullptr; };
  const size_t count = std::max(video.size(), audio.size());
  if (count > 1 && !avs::api.avs_set_to_array) throw Error("a graph with several outputs needs AviSynth+ 3.7.4 or newer");
  std::vector<AVS_Value> out;
  for (size_t i = 0; i < count; ++i) {
    const bool lone = (video.size() > 1 && i >= video.size()) || (audio.size() > 1 && i >= audio.size());
    out.push_back(Filter::make(
        std::make_unique<Lavfi>(clips.empty() || lone ? PClip() : clips[0], pick(video, i), pick(audio, i)), "Lavfi", env));
  }
  if (count == 1) return out[0];
  AVS_Value v;
  avs::api.avs_set_to_array(&v, out.data(), static_cast<int>(count));  // (copies)
  for (const AVS_Value& o : out) avs::api.avs_release_value(o);
  return v;
}

lavfi::Options options(const avs::Arg& frames, const avs::Arg& count, const avs::Arg& preroll, const avs::Arg& cache,
                       const avs::Arg& threads, const avs::Arg& duration) {
  lavfi::Options o;
  if (frames.Defined() && frames.AsInt() <= 0) throw Error("frames must be at least 1");
  o.frames = frames.AsInt(-1);
  o.count = count.AsBool(false);
  if (duration.Defined()) {
    if (duration.AsFloat() <= 0) throw Error("duration must be greater than 0");
    o.duration = av_d2q(duration.AsFloat(), 1000000);
  }
  if (o.count + frames.Defined() + duration.Defined() > 1) throw Error("give only one of frames, duration and count=true");
  if (preroll.Defined()) o.preroll = std::max(preroll.AsInt(), -1);  // -1: always from frame 0
  o.cache = cache.AsInt(o.cache);
  if (o.cache < 1) throw Error("cache must be at least 1");
  o.threads = threads.AsInt(0);
  if (o.threads < 0) throw Error("threads must not be negative");
  return o;
}

std::shared_ptr<lavfi::Trace> log_file(const avs::Arg& log) {
  const char* everywhere = std::getenv("AVSLAVFI_LOG");  // for scripts that hide their Lavfi calls in functions
  const std::string path = log.AsString(everywhere ? everywhere : "");
  return path.empty() ? nullptr : lavfi::Trace::open(path);
}

// Calls make(args, env); an exception becomes the error of the script. name: in front of the message
template <class Make>
AVS_Value guarded(const char* name, AVS_ScriptEnvironment* e, AVS_Value args, Make make) {
  const Env env(e);
  try {
    return make(avs::Arg(args), env);
  } catch (const HostError& x) {
    return avs::error(x.message, env);
  } catch (const std::exception& x) {
    return avs::error(std::string(name) + ": " + x.what(), env);
  }
}

AVS_Value AVSC_CC create_filter(AVS_ScriptEnvironment* e, AVS_Value values, void* user) {
  const bool gpu = user != nullptr;
  return guarded(gpu ? "LavfiVk" : "Lavfi", e, values, [gpu](const avs::Arg& args, const Env& env) {
    try {
      std::vector<PClip> clips;
      for (int i = 0; i < args[0].size(); ++i) clips.push_back(args[0][i].AsClip(env));
      lavfi::Options opt = options(args[2], args[3], args[4], args[5], args[6], args[7]);
      if (gpu && !args[5].Defined()) opt.cache = 6;  // GPU memory
      return create(clips, args[1].AsString(), gpu, opt, log_file(args[8]), env);
    } catch (const Error& x) {
      const char* hint = "";
      if (!gpu && std::strstr(args[1].AsString(), "_vulkan"))
        hint = "\n(filters on Vulkan frames: use LavfiVk, or put them between hwupload and hwdownload,format=...)";
      else if (gpu && std::strstr(x.what(), "Impossible to convert"))
        hint = "\n(FFmpeg does not convert Vulkan frames by itself: do the clips differ in pixel format, _Matrix or "
               "_ColorRange? Is a filter in the graph that does not work on Vulkan frames?)";
      throw Error(std::string(x.what()) + hint);
    }
  });
}

AVS_Value AVSC_CC create_source(AVS_ScriptEnvironment* e, AVS_Value values, void* user) {
  return guarded(user ? "LavfiVkSource" : "LavfiSource", e, values, [user](const avs::Arg& args, const Env& env) {
    return create({}, args[0].AsString(), user != nullptr,
                  options(args[1], args[2], avs::Arg(), args[3], args[4], args[5]), log_file(args[6]), env);
  });
}

AVS_Value AVSC_CC create_decode(AVS_ScriptEnvironment* e, AVS_Value values, void*) {
  return guarded("LavfiDecodeFromPCM", e, values, [](const avs::Arg& args, const Env& env) {
    const PClip clip = args[0].AsClip(env);
    if (!clip.GetVideoInfo().HasAudio()) throw Error("the clip has no sound");
    return Filter::make(std::make_unique<Decoded>(clip, args[1].AsInt(8)), "LavfiDecodeFromPCM", env);
  });
}

AVS_Value AVSC_CC version(AVS_ScriptEnvironment* e, AVS_Value, void*) {
  const unsigned v = avfilter_version();
  char s[300];
  std::snprintf(s, sizeof(s), "avslavfi %s, FFmpeg %s, libavfilter %u.%u.%u, %s", PLUGIN_VERSION, av_version_info(), v >> 16,
                (v >> 8) & 255, v & 255, avfilter_license());
  return avs::text(s, Env(e));
}

const char* add_functions(AVS_ScriptEnvironment* e, const void* caller) {
  if (!avs::api.load(caller) || avs::api.avs_check_version(e, 8)) return "avslavfi needs AviSynth+ 3.6 or newer";
  const Env env(e);
  if (avs::api.avs_set_global_var && !env.address_of(MVGPU_ENVIRONMENT_VAR))  // (mvtools does the same; the first one counts)
    avs::api.avs_set_global_var(e, MVGPU_ENVIRONMENT_VAR, avs_new_value_string(env.save("mvtools")));
  static char gpu[] = "gpu";
  const auto add = avs::api.avs_add_function;
  add(e, "Lavfi", "c+s[frames]i[count]b[preroll]i[cache]i[threads]i[duration]f[log]s", create_filter, nullptr);
  add(e, "LavfiVk", "c+s[frames]i[count]b[preroll]i[cache]i[threads]i[duration]f[log]s", create_filter, gpu);
  add(e, "LavfiSource", "s[frames]i[count]b[cache]i[threads]i[duration]f[log]s", create_source, nullptr);
  add(e, "LavfiVkSource", "s[frames]i[count]b[cache]i[threads]i[duration]f[log]s", create_source, gpu);
  add(e, "LavfiDecodeFromPCM", "c[channels]i", create_decode, nullptr);
  add(e, "LavfiVersion", "", version, nullptr);
  return "FFmpeg filter graphs for AviSynth+";
}

}  // namespace

// The first name is for AviSynth+ with 64 bit numbers in scripts (3.7.4), the second for older ones.
extern "C" __declspec(dllexport) const char* AVSC_CC avisynth_c_plugin_init2(AVS_ScriptEnvironment* e) {
  return add_functions(e, __builtin_return_address(0));
}
extern "C" __declspec(dllexport) const char* AVSC_CC avisynth_c_plugin_init(AVS_ScriptEnvironment* e) {
  return add_functions(e, __builtin_return_address(0));
}
