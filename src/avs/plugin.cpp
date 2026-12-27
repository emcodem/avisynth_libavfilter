// AviSynth+ adapter: Lavfi(clips..., graph), LavfiSource(graph), LavfiVersion()
// LavfiVk(clips..., graph), LavfiVkSource(graph): the graph works on Vulkan frames; takes normal frames and the GPU token frames of mvtools,
// gives token frames
// LavfiDecodeFromPCM(clip): decodes data bursts in the PCM sound
//
// The k-th open video output and the k-th open audio output of a graph make the k-th clip. A graph with one output of a
// type gives it to every clip; without any, the picture / sound of the first input clip passes through.
#include <avisynth.h>

#include "core/decode.h"
#include "core/engine.h"
#include "core/trace.h"
#include "gpu/vulkan.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/common.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

const AVS_Linkage* AVS_linkage = nullptr;

namespace {

using lavfi::Error;
using lavfi::FramePtr;

struct Format {
  int avs;
  AVPixelFormat av;
};
// the first entry of an FFmpeg format is the one its output gets
constexpr Format kFormats[] = {
    {VideoInfo::CS_YV12, AV_PIX_FMT_YUV420P},           {VideoInfo::CS_I420, AV_PIX_FMT_YUV420P},
    {VideoInfo::CS_YV16, AV_PIX_FMT_YUV422P},           {VideoInfo::CS_YV24, AV_PIX_FMT_YUV444P},
    {VideoInfo::CS_YV411, AV_PIX_FMT_YUV411P},          {VideoInfo::CS_Y8, AV_PIX_FMT_GRAY8},
    {VideoInfo::CS_YUV420P10, AV_PIX_FMT_YUV420P10LE},  {VideoInfo::CS_YUV422P10, AV_PIX_FMT_YUV422P10LE},
    {VideoInfo::CS_YUV444P10, AV_PIX_FMT_YUV444P10LE},  {VideoInfo::CS_Y10, AV_PIX_FMT_GRAY10LE},
    {VideoInfo::CS_YUV420P12, AV_PIX_FMT_YUV420P12LE},  {VideoInfo::CS_YUV422P12, AV_PIX_FMT_YUV422P12LE},
    {VideoInfo::CS_YUV444P12, AV_PIX_FMT_YUV444P12LE},  {VideoInfo::CS_Y12, AV_PIX_FMT_GRAY12LE},
    {VideoInfo::CS_YUV420P14, AV_PIX_FMT_YUV420P14LE},  {VideoInfo::CS_YUV422P14, AV_PIX_FMT_YUV422P14LE},
    {VideoInfo::CS_YUV444P14, AV_PIX_FMT_YUV444P14LE},  {VideoInfo::CS_Y14, AV_PIX_FMT_GRAY14LE},
    {VideoInfo::CS_YUV420P16, AV_PIX_FMT_YUV420P16LE},  {VideoInfo::CS_YUV422P16, AV_PIX_FMT_YUV422P16LE},
    {VideoInfo::CS_YUV444P16, AV_PIX_FMT_YUV444P16LE},  {VideoInfo::CS_Y16, AV_PIX_FMT_GRAY16LE},
    {VideoInfo::CS_Y32, AV_PIX_FMT_GRAYF32LE},
    {VideoInfo::CS_YUVA420, AV_PIX_FMT_YUVA420P},       {VideoInfo::CS_YUVA422, AV_PIX_FMT_YUVA422P},
    {VideoInfo::CS_YUVA444, AV_PIX_FMT_YUVA444P},       {VideoInfo::CS_YUVA420P10, AV_PIX_FMT_YUVA420P10LE},
    {VideoInfo::CS_YUVA422P10, AV_PIX_FMT_YUVA422P10LE}, {VideoInfo::CS_YUVA444P10, AV_PIX_FMT_YUVA444P10LE},
    {VideoInfo::CS_YUVA422P12, AV_PIX_FMT_YUVA422P12LE}, {VideoInfo::CS_YUVA444P12, AV_PIX_FMT_YUVA444P12LE},
    {VideoInfo::CS_YUVA420P16, AV_PIX_FMT_YUVA420P16LE}, {VideoInfo::CS_YUVA422P16, AV_PIX_FMT_YUVA422P16LE},
    {VideoInfo::CS_YUVA444P16, AV_PIX_FMT_YUVA444P16LE},
    {VideoInfo::CS_RGBP8, AV_PIX_FMT_GBRP},             {VideoInfo::CS_RGBP10, AV_PIX_FMT_GBRP10LE},
    {VideoInfo::CS_RGBP12, AV_PIX_FMT_GBRP12LE},        {VideoInfo::CS_RGBP14, AV_PIX_FMT_GBRP14LE},
    {VideoInfo::CS_RGBP16, AV_PIX_FMT_GBRP16LE},        {VideoInfo::CS_RGBPS, AV_PIX_FMT_GBRPF32LE},
    {VideoInfo::CS_RGBAP8, AV_PIX_FMT_GBRAP},           {VideoInfo::CS_RGBAP10, AV_PIX_FMT_GBRAP10LE},
    {VideoInfo::CS_RGBAP12, AV_PIX_FMT_GBRAP12LE},      {VideoInfo::CS_RGBAP14, AV_PIX_FMT_GBRAP14LE},
    {VideoInfo::CS_RGBAP16, AV_PIX_FMT_GBRAP16LE},      {VideoInfo::CS_RGBAPS, AV_PIX_FMT_GBRAPF32LE},
    {VideoInfo::CS_BGR24, AV_PIX_FMT_BGR24},            {VideoInfo::CS_BGR32, AV_PIX_FMT_BGRA},
    {VideoInfo::CS_BGR48, AV_PIX_FMT_BGR48LE},          {VideoInfo::CS_BGR64, AV_PIX_FMT_BGRA64LE},
    {VideoInfo::CS_YUY2, AV_PIX_FMT_YUYV422},
};

struct Planes {
  int count;
  int id[4];
  bool bottom_up;  // interleaved RGB
};
Planes planes_of(const VideoInfo& vi) {
  if (!vi.IsPlanar()) return {1, {DEFAULT_PLANE}, vi.IsRGB()};
  if (vi.IsRGB()) return {vi.NumComponents(), {PLANAR_G, PLANAR_B, PLANAR_R, PLANAR_A}, false};
  return {vi.NumComponents(), {PLANAR_Y, PLANAR_U, PLANAR_V, PLANAR_A}, false};
}

constexpr int kAlign = 64;  // what FFmpeg's SIMD code may expect of planes and strides

void release_frame(void* frame, uint8_t*) { delete static_cast<PVideoFrame*>(frame); }

AVBufferRef* hold(const PVideoFrame& f, const BYTE* data, size_t size) {
  auto* ref = new PVideoFrame(f);
  AVBufferRef* b = av_buffer_create(const_cast<BYTE*>(data), size, release_frame, ref, AV_BUFFER_FLAG_READONLY);
  if (!b) delete ref;
  return b;
}

bool prop_int(const AVSMap* m, const char* key, int64_t& v, IScriptEnvironment* env) {
  int err = 0;
  const int64_t x = env->propGetInt(m, key, 0, &err);
  if (!err) v = x;
  return !err;
}

const int64_t kTag = 0x4956414C;  // marks our AVFrame::opaque_ref

bool is_token(const PVideoFrame& f, const VideoInfo& vi, lavfi::TokenHeader& h) {
  if (!vi.IsPlanar() || vi.IsRGB() || f->GetRowSize(PLANAR_Y) < static_cast<int>(sizeof(h))) return false;
  std::memcpy(&h, f->GetReadPtr(PLANAR_Y), sizeof(h));
  return h.magic == lavfi::kTokenMagic;
}

// what an AviSynth frame says besides its pixels
void describe(AVFrame* f, const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, int n, IScriptEnvironment* env) {
  // travels with the frame through the graph: the output frame takes over the other properties of its source
  if (!(f->opaque_ref = hold(src, reinterpret_cast<const BYTE*>(&kTag), sizeof(kTag)))) throw Error("out of memory");

  const AVSMap* m = env->getFramePropsRO(src);
  int64_t v = 0;
  if (prop_int(m, "_Primaries", v, env)) f->color_primaries = static_cast<AVColorPrimaries>(v);
  if (prop_int(m, "_Transfer", v, env)) f->color_trc = static_cast<AVColorTransferCharacteristic>(v);

  // _FieldBased: 0 progressive, 1 bottom field first, 2 top field first. Without it, a clip with a parity is interlaced.
  // With 0 the parity still says which field comes first (separatefields wants to know); bottom field first is no
  // different from no parity then. A single field is progressive for FFmpeg; the flag says whether it is a top field.
  bool top = clip->GetParity(n), interlaced = false;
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
              IScriptEnvironment* env) {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  f->format = fmt;
  f->width = vi.width;
  f->height = vi.height;

  const Planes pl = planes_of(vi);
  bool direct = !pl.bottom_up;  // FFmpeg reads AviSynth's memory in place
  for (int p = 0; p < pl.count; ++p)
    direct = direct && !(reinterpret_cast<uintptr_t>(src->GetReadPtr(pl.id[p])) % kAlign) &&
             !(src->GetPitch(pl.id[p]) % kAlign);
  if (!direct && av_frame_get_buffer(f.get(), 0) < 0) throw Error("out of memory");
  for (int p = 0; p < pl.count; ++p) {
    const BYTE* s = src->GetReadPtr(pl.id[p]);
    const int pitch = src->GetPitch(pl.id[p]), rows = src->GetHeight(pl.id[p]);
    if (direct) {
      f->data[p] = const_cast<BYTE*>(s);
      f->linesize[p] = pitch;
      if (!(f->buf[p] = hold(src, s, static_cast<size_t>(pitch) * rows))) throw Error("out of memory");
    } else {
      env->BitBlt(f->data[p], f->linesize[p], pl.bottom_up ? s + static_cast<ptrdiff_t>(pitch) * (rows - 1) : s,
                  pl.bottom_up ? -pitch : pitch, src->GetRowSize(pl.id[p]), rows);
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
  IScriptEnvironment* env;
  ReadyFrames* ready = nullptr;

  FramePtr take(size_t index, int64_t n) const { return ready ? ready->take({index, n}) : nullptr; }
};

FramePtr to_ffmpeg(const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, AVPixelFormat fmt, int n,
                   IScriptEnvironment* env) {
  lavfi::TokenHeader h;
  if (is_token(src, vi, h))
    throw Error("an input clip has GPU token frames: use LavfiVk, or put CudaDownload() in front of Lavfi");
  return wrap(src, clip, vi, fmt, n, env);
}

// token: write only this header instead of pixels
PVideoFrame to_avs(const AVFrame* f, const VideoInfo& vi, const lavfi::TokenHeader* token, IScriptEnvironment* env) {
  const PVideoFrame* origin = nullptr;
  if (f->opaque_ref && f->opaque_ref->data == reinterpret_cast<const uint8_t*>(&kTag))
    origin = static_cast<const PVideoFrame*>(av_buffer_get_opaque(f->opaque_ref));
  PVideoFrame source = origin ? *origin : PVideoFrame();
  PVideoFrame dst = origin ? env->NewVideoFrameP(vi, &source) : env->NewVideoFrame(vi);
  const Planes pl = planes_of(vi);
  if (token) std::memcpy(dst->GetWritePtr(PLANAR_Y), token, sizeof(*token));
  for (int p = 0; p < pl.count && !token; ++p) {
    BYTE* d = dst->GetWritePtr(pl.id[p]);
    const int pitch = dst->GetPitch(pl.id[p]), rows = dst->GetHeight(pl.id[p]);
    env->BitBlt(pl.bottom_up ? d + static_cast<ptrdiff_t>(pitch) * (rows - 1) : d, pl.bottom_up ? -pitch : pitch,
                f->data[p], f->linesize[p], dst->GetRowSize(pl.id[p]), rows);
  }

  AVSMap* m = env->getFramePropsRW(dst);
  const auto set = [&](const char* key, bool known, int64_t v) {
    if (known)
      env->propSetInt(m, key, v, AVSPropAppendMode::PROPAPPENDMODE_REPLACE);
    else
      env->propDeleteKey(m, key);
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
    env->propSetData(m, key.c_str(), e->value, -1, AVSPropAppendMode::PROPAPPENDMODE_REPLACE);
  }
  return dst;
}

struct SampleFormat {
  int avs;
  AVSampleFormat av;
};
constexpr SampleFormat kSampleFormats[] = {
    {SAMPLE_INT16, AV_SAMPLE_FMT_S16},
    {SAMPLE_INT32, AV_SAMPLE_FMT_S32},
    {SAMPLE_FLOAT, AV_SAMPLE_FMT_FLT},
    {SAMPLE_INT8, AV_SAMPLE_FMT_U8},
};

// The frames of a clip as Vulkan frames; shared by the outputs of a graph.
class VulkanReader {
 public:
  VulkanReader(std::shared_ptr<lavfi::VulkanDevice> dev, AVPixelFormat fmt, int width, int height)
      : dev_(std::move(dev)), fmt_(fmt), width_(width), height_(height),
        frames(dev_->frames(fmt, width, height).release(), lavfi::BufferUnref()) {}
  FramePtr read(const PVideoFrame& src, const PClip& clip, const VideoInfo& vi, int n, IScriptEnvironment* env) {
    lavfi::TokenHeader h;
    const bool token = is_token(src, vi, h);
    std::unique_lock<std::mutex> l(m_);  // one at a time; other requests can run the graph meanwhile
    if (!token) return lavfi::VulkanDevice::upload(frames.get(), wrap(src, clip, vi, fmt_, n, env).get());
    if (!exchange_) exchange_ = lavfi::TokenExchange::create(dev_, fmt_, width_, height_);
    FramePtr f = exchange_->from_token(h, frames.get(), env);
    l.unlock();
    describe(f.get(), src, clip, vi, n, env);
    return f;
  }

 private:
  std::shared_ptr<lavfi::VulkanDevice> dev_;
  AVPixelFormat fmt_;
  int width_, height_;
  std::mutex m_;
  std::unique_ptr<lavfi::TokenExchange> exchange_;

 public:
  const std::shared_ptr<AVBufferRef> frames;
};

// used: false when the graph reads no video; then only the duration counts
lavfi::VideoInput video_input(const PClip& clip, size_t index, bool used, const std::shared_ptr<lavfi::VulkanDevice>& vulkan,
                              IScriptEnvironment* env) {
  const VideoInfo vi = clip->GetVideoInfo();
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
  const PVideoFrame first = clip->GetFrame(0, env);
  const AVSMap* m = env->getFramePropsRO(first);
  int64_t v = 0, w = 0;
  if (prop_int(m, "_Matrix", v, env) && v >= 0 && v < AVCOL_SPC_NB) in.matrix = static_cast<AVColorSpace>(v);
  if (prop_int(m, "_ColorRange", v, env)) in.range = v == 0 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  if (prop_int(m, "_ChromaLocation", v, env) && v >= 0 && v <= 5) in.chroma = static_cast<AVChromaLocation>(v + 1);
  if (prop_int(m, "_SARNum", v, env) && prop_int(m, "_SARDen", w, env) && v > 0 && w > 0)
    av_reduce(&in.sar.num, &in.sar.den, v, w, INT_MAX);
  if (vi.IsRGB()) in.matrix = AVCOL_SPC_RGB, in.range = AVCOL_RANGE_JPEG;

  if (vulkan && in.format != AV_PIX_FMT_NONE) {
    auto reader = std::make_shared<VulkanReader>(vulkan, in.format, in.width, in.height);
    in.format = AV_PIX_FMT_VULKAN;
    in.hw_frames = reader->frames;
    in.get = [clip, index, vi, reader](int64_t n, void* host) {
      const auto& h = *static_cast<Host*>(host);
      if (FramePtr f = h.take(index, n)) return f;
      const int i = static_cast<int>(n);
      return reader->read(clip->GetFrame(i, h.env), clip, vi, i, h.env);
    };
    return in;
  }
  in.get = [clip, index, vi, fmt = in.format](int64_t n, void* host) {
    const auto& h = *static_cast<Host*>(host);
    if (FramePtr f = h.take(index, n)) return f;
    const int i = static_cast<int>(n);
    return to_ffmpeg(clip->GetFrame(i, h.env), clip, vi, fmt, i, h.env);
  };
  return in;
}

lavfi::AudioInput audio_input(const PClip& clip) {
  const VideoInfo vi = clip->GetVideoInfo();
  lavfi::AudioInput in;
  in.rate = vi.audio_samples_per_second;
  in.channels = vi.AudioChannels();
  in.samples = vi.num_audio_samples;
  if (vi.IsChannelMaskKnown()) {
    const unsigned mask = vi.GetChannelMask() & 0x3FFFF;  // the speakers of WAVEFORMATEXTENSIBLE, numbered as in FFmpeg
    if (av_popcount(mask) == in.channels) in.mask = mask;
  }
  const bool packed24 = vi.SampleType() == SAMPLE_INT24;  // FFmpeg has no such filter format: as 32 bit
  in.format = AV_SAMPLE_FMT_S32;
  for (const SampleFormat& f : kSampleFormats)
    if (vi.SampleType() == f.avs) in.format = f.av;
  in.get = [clip, packed24, channels = in.channels](void* dst, int64_t start, int count, void* host) {
    IScriptEnvironment* env = static_cast<Host*>(host)->env;
    clip->GetAudio(dst, start, count, env);
    if (!packed24) return;
    const auto* s = static_cast<const uint8_t*>(dst);
    auto* d = static_cast<uint32_t*>(dst);
    for (int64_t i = static_cast<int64_t>(count) * channels - 1; i >= 0; --i)  // in place, from the end
      d[i] = static_cast<uint32_t>(s[3 * i]) << 8 | static_cast<uint32_t>(s[3 * i + 1]) << 16 |
             static_cast<uint32_t>(s[3 * i + 2]) << 24;
  };
  return in;
}

// What the pictures of an output are to AviSynth: frames or single fields, and which field comes first.
struct Fields {
  bool single = false;      // field-based
  bool alternate = false;   // the parity changes from frame to frame
  bool decided = false;     // the graph can set the field order: the next two count, not the parity of the clip
  bool top = false;         // frame 0 is a top field / has its top field first
  bool interlaced = false;  // frame 0 is interlaced
};

bool one_of(const char* name, std::initializer_list<const char*> names) {
  return std::any_of(names.begin(), names.end(), [&](const char* n) { return !std::strcmp(n, name); });
}

// The fields after a filter of the graph. FFmpeg does not mark single fields, so this goes by the names of the filters,
// back along their first inputs.
Fields fields_after(const AVFilterGraphSegment& s, size_t chain, size_t filter, const std::vector<PClip>& clips) {
  const AVFilterParams& p = *s.chains[chain]->filters[filter];
  const AVFilter* def = avfilter_get_by_name(p.filter_name);
  Fields f;
  if (def && !avfilter_filter_pad_count(def, 0) && !(def->flags & AVFILTER_FLAG_DYNAMIC_INPUTS)) {
    f.decided = true;  // a source
    return f;
  }
  const char* label = p.nb_inputs ? p.inputs[0]->label : nullptr;
  bool found = false;
  if (!label && filter > 0) {
    f = fields_after(s, chain, filter - 1, clips);
    found = true;
  }
  for (size_t c = 0; label && c < s.nb_chains; ++c)
    for (size_t i = 0; i < s.chains[c]->nb_filters && !found; ++i)
      for (unsigned o = 0; o < s.chains[c]->filters[i]->nb_outputs && !found; ++o)
        if (const char* l = s.chains[c]->filters[i]->outputs[o]->label; l && !std::strcmp(l, label)) {
          f = fields_after(s, c, i, clips);
          found = true;
        }
  if (!found && !clips.empty()) {  // a clip: "0", "0:v", or no label
    const size_t n = label ? std::strtoul(label, nullptr, 10) : 0;
    f.single = f.alternate = clips[std::min(n, clips.size() - 1)]->GetVideoInfo().IsFieldBased();
  }

  if (one_of(p.filter_name, {"separatefields"}))
    f.single = f.alternate = true;
  else if (one_of(p.filter_name, {"doubleweave"}))
    f.single = false, f.alternate = true;
  else if (one_of(p.filter_name, {"weave", "tinterlace", "interlace", "interlace_vulkan", "yadif", "yadif_cuda", "bwdif",
                                  "bwdif_cuda", "bwdif_vulkan", "w3fdif", "estdif", "kerndeint", "mcdeint", "nnedi"}))
    f.single = f.alternate = false;
  if (one_of(p.filter_name, {"separatefields", "weave", "doubleweave", "tinterlace", "interlace", "interlace_vulkan",
                             "setfield", "setparams", "fieldorder", "fieldmatch", "telecine", "idet"}))
    f.decided = true;
  return f;
}

// The fields of the open outputs, in their order. Unlabelled outputs of one filter count as one.
std::vector<Fields> fields_of(const char* graph, const std::vector<PClip>& clips) {
  std::unique_ptr<AVFilterGraph, void (*)(AVFilterGraph*)> g(avfilter_graph_alloc(),
                                                            [](AVFilterGraph* p) { avfilter_graph_free(&p); });
  AVFilterGraphSegment* s = nullptr;
  std::vector<Fields> out;
  if (!g || avfilter_graph_segment_parse(g.get(), graph, 0, &s) < 0) return out;
  const std::unique_ptr<AVFilterGraphSegment, void (*)(AVFilterGraphSegment*)> free(
      s, [](AVFilterGraphSegment* p) { avfilter_graph_segment_free(&p); });
  const auto linked = [&](const char* label) {
    for (size_t c = 0; c < s->nb_chains; ++c)
      for (size_t i = 0; i < s->chains[c]->nb_filters; ++i)
        for (unsigned k = 0; k < s->chains[c]->filters[i]->nb_inputs; ++k)
          if (const char* l = s->chains[c]->filters[i]->inputs[k]->label; l && !std::strcmp(l, label)) return true;
    return false;
  };
  for (size_t c = 0; c < s->nb_chains; ++c)
    for (size_t i = 0; i < s->chains[c]->nb_filters; ++i) {
      const AVFilterParams& p = *s->chains[c]->filters[i];
      for (unsigned o = 0; o < p.nb_outputs; ++o)
        if (const char* l = p.outputs[o]->label; l && !linked(l)) out.push_back(fields_after(*s, c, i, clips));
      const AVFilter* def = avfilter_get_by_name(p.filter_name);
      const bool sink = def && !avfilter_filter_pad_count(def, 1) && !(def->flags & AVFILTER_FLAG_DYNAMIC_OUTPUTS);
      if (!p.nb_outputs && i + 1 == s->chains[c]->nb_filters && !sink) out.push_back(fields_after(*s, c, i, clips));
    }
  return out;
}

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

  void get(void* buf, int64_t start, int64_t count, IScriptEnvironment* env) {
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
    if (producer_) lavfi::MvtoolsGpu::get().producer_unregister(producer_);  // no regenerate() runs after this
  }
  VideoStream(const VideoStream&) = delete;
  VideoStream& operator=(const VideoStream&) = delete;

  Log log;
  Fields fields;

  // Before the first request. A graph that sets the field order is asked for frame 0, which stays in the cache.
  void set_fields(const Fields& f, IScriptEnvironment* env) {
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
  void share(std::shared_ptr<lavfi::VulkanDevice> dev) {
    exchange_ = lavfi::TokenExchange::create(std::move(dev), engine_->sw_format(), engine_->width(), engine_->height());
    producer_ = lavfi::MvtoolsGpu::get().producer_register(regenerate, this);
  }
  void use_inputs(std::vector<lavfi::Clip> inputs) { inputs_ = std::move(inputs); }  // the engine's, to fetch ahead

  PVideoFrame get(int n, const VideoInfo& vi, IScriptEnvironment* env) {
    lavfi::Trace::Request r{'V', n, Clock::now(), {}, {}, {}, {}};
    Turn turn(*this, n);
    const Fetched fetched(*this, turn.wanted, env);
    r.fetched = Clock::now();
    turn.wait();
    r.locked = Clock::now();
    lavfi::TokenHeader h;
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
      wanted = s_.plan_.wanted(n_);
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
    Fetched(VideoStream& s, const std::vector<ReadyFrames::Key>& wanted, IScriptEnvironment* env) : s_(s) {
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
  FramePtr run(int64_t n, IScriptEnvironment* env, lavfi::TokenHeader* token) {
    Host host{env, &ready_};
    engine_->stats = {};
    const AVFrame* f = engine_->get(n, &host);
    if (token) *token = exchange_->to_token(f, producer_, static_cast<int>(n));
    FramePtr ref(av_frame_clone(f));  // stays when the engine drops the frame
    if (!ref) throw Error("out of memory");
    return ref;
  }

  // Frames to keep until somebody asks for them. Prefetch works on twice as many frames as it has threads; without it
  // there is one request at a time, and nothing is kept.
  int64_t unused_frames() const {
    if (overlap_ < 2) return 0;
    const int64_t most = (exchange_ || engine_->format() == AV_PIX_FMT_VULKAN ? int64_t{256} : int64_t{1024}) << 20;
    const int bytes = av_image_get_buffer_size(format(), engine_->width(), engine_->height(), 1);
    return std::min(static_cast<int64_t>(overlap_) * 2, most / std::max(bytes, 1));
  }

  // mvtools dropped the picture of a token and wants it again
  static int regenerate(void* user, int n, void* env, lavfi::TokenHeader* out) {
    try {
      auto& s = *static_cast<VideoStream*>(user);
      lavfi::Trace::Request r{'R', n, Clock::now(), {}, {}, {}, {}};
      r.fetched = r.arrived;
      Turn turn(s, n, true);  // (mvtools may hold locks of its own here: do not wait for more than needed)
      turn.wait();
      r.locked = Clock::now();
      s.run(n, static_cast<IScriptEnvironment*>(env), out);
      r.made = r.done = Clock::now();
      s.log.add(r, s.engine_->stats);
      return 0;
    } catch (...) {
      return -2;
    }
  }

  const std::unique_ptr<lavfi::VideoEngine> engine_;
  std::unique_ptr<lavfi::TokenExchange> exchange_;
  unsigned long long producer_ = 0;
  std::vector<lavfi::Clip> inputs_;
  ReadyFrames ready_;

  std::mutex m_;  // for the rest; not held while the engine runs
  std::condition_variable next_;
  bool busy_ = false;                 // somebody has the engine
  std::multiset<int64_t> waiting_;    // frames asked for and not made yet
  size_t overlap_ = 0;                // most requests at a time so far
  lavfi::Plan plan_;                  // of the engine, after its last run
};

class Lavfi : public IClip {
 public:
  // source: the first input clip (or null)
  Lavfi(PClip source, std::shared_ptr<VideoStream> video, std::shared_ptr<AudioStream> audio)
      : source_(std::move(source)), video_(std::move(video)), audio_(std::move(audio)) {
    if (source_) vi_ = source_->GetVideoInfo();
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
        vi_.Clear(f.top ? VideoInfo::IT_BFF : VideoInfo::IT_TFF);
        if (f.top || f.interlaced || f.single) vi_.Set(f.top ? VideoInfo::IT_TFF : VideoInfo::IT_BFF);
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

  PVideoFrame __stdcall GetFrame(int n, IScriptEnvironment* env) override {
    if (!video_) return source_->GetFrame(n, env);
    try {
      return video_->get(n, vi_, env);
    } catch (const Error& e) {
      env->ThrowError("Lavfi: %s", env->SaveString(e.what()));
    }
    return nullptr;  // (not reached)
  }
  void __stdcall GetAudio(void* buf, int64_t start, int64_t count, IScriptEnvironment* env) override {
    if (!audio_) {
      if (source_) source_->GetAudio(buf, start, count, env);
      return;
    }
    try {
      audio_->get(buf, start, count, env);
    } catch (const Error& e) {
      env->ThrowError("Lavfi: %s", env->SaveString(e.what()));
    }
  }
  bool __stdcall GetParity(int n) override {
    if (!video_) return source_ && source_->GetParity(n);
    const Fields& f = video_->fields;
    if (!f.decided && same_frames_) return source_->GetParity(n);
    const bool first = f.decided ? f.top : source_ && source_->GetParity(0);
    return first != (f.alternate && (n & 1));
  }
  int __stdcall SetCacheHints(int hint, int) override { return hint == CACHE_GET_MTMODE ? MT_NICE_FILTER : 0; }
  const VideoInfo& __stdcall GetVideoInfo() override { return vi_; }

 private:
  PClip source_;
  std::shared_ptr<VideoStream> video_;
  std::shared_ptr<AudioStream> audio_;
  VideoInfo vi_{};
  bool same_frames_ = false;
};

// Sound that is data in PCM, decoded; the picture passes through.
class Decoded : public IClip {
 public:
  Decoded(PClip source, int channels)
      : source_(std::move(source)), vi_(source_->GetVideoInfo()), decoder_(audio_input(source_), channels) {
    vi_.sample_type = SAMPLE_FLOAT;
    vi_.nchannels = channels;
    vi_.SetChannelMask(false, 0);
  }
  PVideoFrame __stdcall GetFrame(int n, IScriptEnvironment* env) override { return source_->GetFrame(n, env); }
  void __stdcall GetAudio(void* buf, int64_t start, int64_t count, IScriptEnvironment* env) override {
    try {
      std::lock_guard<std::mutex> l(m_);
      Host host{env};
      decoder_.get(static_cast<float*>(buf), start, count, &host);
    } catch (const Error& e) {
      env->ThrowError("LavfiDecodeFromPCM: %s", env->SaveString(e.what()));
    }
  }
  bool __stdcall GetParity(int n) override { return source_->GetParity(n); }
  int __stdcall SetCacheHints(int hint, int) override { return hint == CACHE_GET_MTMODE ? MT_NICE_FILTER : 0; }
  const VideoInfo& __stdcall GetVideoInfo() override { return vi_; }

 private:
  PClip source_;
  VideoInfo vi_;
  std::mutex m_;
  lavfi::BurstDecoder decoder_;
};

// on_gpu: the graph's video inputs and outputs are Vulkan frames
AVSValue create(const std::vector<PClip>& clips, const char* graph, bool on_gpu, lavfi::Options opt,
                const std::shared_ptr<lavfi::Trace>& trace, IScriptEnvironment* env) {
  const auto start_log = [&](auto& stream, const std::string& what) {
    if (trace) stream.log = {trace, trace->add_filter(what)};
  };
  std::shared_ptr<lavfi::VulkanDevice> vulkan;
  if (on_gpu) vulkan = lavfi::VulkanDevice::get();
  opt.hw_device = [vulkan]() mutable {
    if (!vulkan) vulkan = lavfi::VulkanDevice::get();
    return vulkan->ref();
  };
  const lavfi::Shape shape = lavfi::shape_of(graph, opt.hw_device);
  const std::vector<AVMediaType>& types = shape.outputs;
  std::vector<lavfi::Clip> inputs;
  for (const PClip& c : clips) {
    const VideoInfo& vi = c->GetVideoInfo();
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
      if (video.back()->engine().format() == AV_PIX_FMT_VULKAN) video.back()->share(vulkan);
      video.back()->use_inputs(inputs);
      if (fields.empty()) fields = fields_of(graph, clips);  // (the engine has checked the graph)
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
  std::vector<AVSValue> out;
  for (size_t i = 0; i < std::max(video.size(), audio.size()); ++i) {
    const bool lone = (video.size() > 1 && i >= video.size()) || (audio.size() > 1 && i >= audio.size());
    out.push_back(new Lavfi(clips.empty() || lone ? PClip() : clips[0], pick(video, i), pick(audio, i)));
  }
  return out.size() == 1 ? out[0] : AVSValue(out.data(), static_cast<int>(out.size()));
}

lavfi::Options options(const AVSValue& frames, const AVSValue& count, const AVSValue& preroll, const AVSValue& cache,
                       const AVSValue& threads, const AVSValue& duration) {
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

std::shared_ptr<lavfi::Trace> log_file(const AVSValue& log) {
  const char* everywhere = std::getenv("AVSLAVFI_LOG");  // for scripts that hide their Lavfi calls in functions
  const std::string path = log.AsString(everywhere ? everywhere : "");
  return path.empty() ? nullptr : lavfi::Trace::open(path);
}

AVSValue __cdecl create_filter(AVSValue args, void* user, IScriptEnvironment* env) {
  const bool gpu = user != nullptr;
  const char* name = gpu ? "LavfiVk" : "Lavfi";
  try {
    std::vector<PClip> clips;
    for (int i = 0; i < args[0].ArraySize(); ++i) clips.push_back(args[0][i].AsClip());
    lavfi::Options opt = options(args[2], args[3], args[4], args[5], args[6], args[7]);
    if (gpu && !args[5].Defined()) opt.cache = 6;  // GPU memory
    return create(clips, args[1].AsString(), gpu, opt, log_file(args[8]), env);
  } catch (const Error& e) {
    const char* hint = "";
    if (!gpu && std::strstr(args[1].AsString(), "_vulkan"))
      hint = "\n(filters on Vulkan frames: use LavfiVk, or put them between hwupload and hwdownload,format=...)";
    else if (gpu && std::strstr(e.what(), "Impossible to convert"))
      hint = "\n(FFmpeg does not convert Vulkan frames by itself: do the clips differ in pixel format, _Matrix or "
             "_ColorRange? Is a filter in the graph that does not work on Vulkan frames?)";
    env->ThrowError("%s: %s%s", name, env->SaveString(e.what()), hint);
  }
  return AVSValue();  // (not reached)
}

AVSValue __cdecl create_source(AVSValue args, void* user, IScriptEnvironment* env) {
  try {
    return create({}, args[0].AsString(), user != nullptr, options(args[1], args[2], AVSValue(), args[3], args[4], args[5]),
                  log_file(args[6]), env);
  } catch (const Error& e) {
    env->ThrowError("%s: %s", user ? "LavfiVkSource" : "LavfiSource", env->SaveString(e.what()));
  }
  return AVSValue();  // (not reached)
}

AVSValue __cdecl create_decode(AVSValue args, void*, IScriptEnvironment* env) {
  try {
    const PClip clip = args[0].AsClip();
    if (!clip->GetVideoInfo().HasAudio()) throw Error("the clip has no sound");
    return new Decoded(clip, args[1].AsInt(8));
  } catch (const Error& e) {
    env->ThrowError("LavfiDecodeFromPCM: %s", env->SaveString(e.what()));
  }
  return AVSValue();  // (not reached)
}

AVSValue __cdecl version(AVSValue, void*, IScriptEnvironment* env) {
  const unsigned v = avfilter_version();
  return env->Sprintf("avslavfi %s, FFmpeg %s, libavfilter %u.%u.%u, %s", PLUGIN_VERSION, av_version_info(), v >> 16,
                      (v >> 8) & 255, v & 255, avfilter_license());
}

}  // namespace

extern "C" __declspec(dllexport) const char* __stdcall AvisynthPluginInit3(IScriptEnvironment* env,
                                                                           const AVS_Linkage* const vectors) {
  AVS_linkage = vectors;
  env->CheckVersion(8);  // frame properties
  env->AddFunction("Lavfi", "c+s[frames]i[count]b[preroll]i[cache]i[threads]i[duration]f[log]s", create_filter, nullptr);
  env->AddFunction("LavfiVk", "c+s[frames]i[count]b[preroll]i[cache]i[threads]i[duration]f[log]s", create_filter,
                   const_cast<char*>("gpu"));
  env->AddFunction("LavfiSource", "s[frames]i[count]b[cache]i[threads]i[duration]f[log]s", create_source, nullptr);
  env->AddFunction("LavfiVkSource", "s[frames]i[count]b[cache]i[threads]i[duration]f[log]s", create_source, const_cast<char*>("gpu"));
  env->AddFunction("LavfiDecodeFromPCM", "c[channels]i", create_decode, nullptr);
  env->AddFunction("LavfiVersion", "", version, nullptr);
  return "FFmpeg filter graphs for AviSynth+";
}
