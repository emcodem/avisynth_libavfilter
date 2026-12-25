// AviSynth+ adapter: Lavfi(clips..., graph), LavfiSource(graph), LavfiVersion()
#include <avisynth.h>

#include "core/engine.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

const AVS_Linkage* AVS_linkage = nullptr;

namespace {

using lavfi::Engine;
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

class Lavfi : public IClip {
 public:
  Lavfi(std::vector<PClip> clips, const char* graph, const lavfi::Options& opt, IScriptEnvironment* env)
      : clips_(std::move(clips)) {
    std::vector<lavfi::VideoInput> inputs;
    for (const PClip& c : clips_) inputs.push_back(make_input(c, env));
    std::vector<AVPixelFormat> formats;
    for (const Format& f : kFormats)
      if (formats.empty() || formats.back() != f.av) formats.push_back(f.av);
    env_ = env;
    engine_ = std::make_unique<Engine>(graph, std::move(inputs), std::move(formats), opt);

    const lavfi::VideoOutput& o = engine_->output();
    if (!clips_.empty()) vi_ = clips_[0]->GetVideoInfo();  // the audio of the first clip passes through
    vi_.width = o.width;
    vi_.height = o.height;
    vi_.pixel_type = 0;
    for (const Format& f : kFormats)
      if (f.av == o.format) {
        vi_.pixel_type = f.avs;
        break;
      }
    vi_.SetFPS(o.fps.num, o.fps.den);
    vi_.num_frames = static_cast<int>(o.frames);
  }

  PVideoFrame __stdcall GetFrame(int n, IScriptEnvironment* env) override {
    env_ = env;
    try {
      return to_avs(engine_->get(n), env);
    } catch (const Error& e) {
      env->ThrowError("Lavfi: %s", env->SaveString(e.what()));
    }
    return nullptr;  // (not reached)
  }
  bool __stdcall GetParity(int n) override {
    if (clips_.empty()) return false;
    const VideoInfo& in = clips_[0]->GetVideoInfo();
    return clips_[0]->GetParity(vi_.num_frames == in.num_frames ? n : 0);
  }
  void __stdcall GetAudio(void* buf, int64_t start, int64_t count, IScriptEnvironment* env) override {
    if (!clips_.empty()) clips_[0]->GetAudio(buf, start, count, env);
  }
  int __stdcall SetCacheHints(int hint, int) override { return hint == CACHE_GET_MTMODE ? MT_SERIALIZED : 0; }
  const VideoInfo& __stdcall GetVideoInfo() override { return vi_; }

 private:
  lavfi::VideoInput make_input(const PClip& clip, IScriptEnvironment* env) {
    const VideoInfo vi = clip->GetVideoInfo();
    if (!vi.HasVideo()) throw Error("a clip has no video (audio is not supported yet)");
    if (vi.num_frames <= 0) throw Error("a clip has no frames");
    lavfi::VideoInput in;
    for (const Format& f : kFormats)
      if (vi.IsColorSpace(f.avs)) {
        in.format = f.av;
        break;
      }
    if (in.format == AV_PIX_FMT_NONE)
      throw Error("FFmpeg has no counterpart of a clip's pixel format (e.g. float YUV): convert it first");
    in.width = vi.width;
    in.height = vi.height;
    if (!av_reduce(&in.fps.num, &in.fps.den, vi.fps_numerator, vi.fps_denominator, INT_MAX) && in.fps.num <= 0)
      in.fps = {25, 1};
    in.frames = vi.num_frames;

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

    in.get = [this, clip, vi, fmt = in.format](int64_t n) { return to_ffmpeg(clip, vi, fmt, static_cast<int>(n), env_); };
    return in;
  }

  static FramePtr to_ffmpeg(const PClip& clip, const VideoInfo& vi, AVPixelFormat fmt, int n, IScriptEnvironment* env) {
    const PVideoFrame src = clip->GetFrame(n, env);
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
    // travels with the frame through the graph: the output frame takes over the other properties of its source
    if (!(f->opaque_ref = hold(src, reinterpret_cast<const BYTE*>(&kTag), sizeof(kTag)))) throw Error("out of memory");

    const AVSMap* m = env->getFramePropsRO(src);
    int64_t v = 0;
    if (prop_int(m, "_Primaries", v, env)) f->color_primaries = static_cast<AVColorPrimaries>(v);
    if (prop_int(m, "_Transfer", v, env)) f->color_trc = static_cast<AVColorTransferCharacteristic>(v);
    int field = 0;  // as _FieldBased: 1 bottom field first, 2 top field first
    if (prop_int(m, "_FieldBased", v, env))
      field = static_cast<int>(v);
    else if (vi.IsParityKnown())
      field = clip->GetParity(n) ? 2 : 1;
    if (field) f->flags |= AV_FRAME_FLAG_INTERLACED | (field == 2 ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
    return f;
  }

  PVideoFrame to_avs(const AVFrame* f, IScriptEnvironment* env) {
    const PVideoFrame* origin = nullptr;
    if (f->opaque_ref && f->opaque_ref->data == reinterpret_cast<const uint8_t*>(&kTag))
      origin = static_cast<const PVideoFrame*>(av_buffer_get_opaque(f->opaque_ref));
    PVideoFrame source = origin ? *origin : PVideoFrame();
    PVideoFrame dst = origin ? env->NewVideoFrameP(vi_, &source) : env->NewVideoFrame(vi_);
    const Planes pl = planes_of(vi_);
    for (int p = 0; p < pl.count; ++p) {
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
    set("_FieldBased", true,
        !(f->flags & AV_FRAME_FLAG_INTERLACED) ? 0 : f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? 2 : 1);
    set("_SARNum", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.num);
    set("_SARDen", f->sample_aspect_ratio.num > 0, f->sample_aspect_ratio.den);
    set("_DurationNum", true, vi_.fps_denominator);
    set("_DurationDen", true, vi_.fps_numerator);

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

  static const int64_t kTag;
  std::vector<PClip> clips_;
  VideoInfo vi_{};
  IScriptEnvironment* env_ = nullptr;  // of the call in progress
  std::unique_ptr<Engine> engine_;     // last: its frames hold frames of the clips
};
const int64_t Lavfi::kTag = 0x4956414C;

// args: frames, count, preroll, cache, threads
lavfi::Options options(const AVSValue& frames, const AVSValue& count, const AVSValue& preroll, const AVSValue& cache,
                       const AVSValue& threads) {
  lavfi::Options o;
  if (frames.Defined() && frames.AsInt() <= 0) throw Error("frames must be at least 1");
  o.frames = frames.AsInt(-1);
  o.count = count.AsBool(false);
  if (o.count && frames.Defined()) throw Error("give either frames or count=true");
  if (preroll.Defined()) o.preroll = std::max(preroll.AsInt(), -1);  // -1: always from frame 0
  o.cache = cache.AsInt(o.cache);
  if (o.cache < 1) throw Error("cache must be at least 1");
  o.threads = threads.AsInt(0);
  if (o.threads < 0) throw Error("threads must not be negative");
  return o;
}

AVSValue __cdecl create_filter(AVSValue args, void*, IScriptEnvironment* env) {
  try {
    std::vector<PClip> clips;
    for (int i = 0; i < args[0].ArraySize(); ++i) clips.push_back(args[0][i].AsClip());
    return new Lavfi(std::move(clips), args[1].AsString(), options(args[2], args[3], args[4], args[5], args[6]), env);
  } catch (const Error& e) {
    env->ThrowError("Lavfi: %s", env->SaveString(e.what()));
  }
  return AVSValue();  // (not reached)
}

AVSValue __cdecl create_source(AVSValue args, void*, IScriptEnvironment* env) {
  try {
    return new Lavfi({}, args[0].AsString(), options(args[1], args[2], AVSValue(), args[3], args[4]), env);
  } catch (const Error& e) {
    env->ThrowError("LavfiSource: %s", env->SaveString(e.what()));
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
  env->AddFunction("Lavfi", "c+s[frames]i[count]b[preroll]i[cache]i[threads]i", create_filter, nullptr);
  env->AddFunction("LavfiSource", "s[frames]i[count]b[cache]i[threads]i", create_source, nullptr);
  env->AddFunction("LavfiVersion", "", version, nullptr);
  return "FFmpeg filter graphs for AviSynth+";
}
