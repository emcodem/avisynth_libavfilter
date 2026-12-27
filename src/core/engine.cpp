#include "core/engine.h"

#include "core/timing.h"

extern "C" {
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

namespace lavfi {

namespace {

std::string err_text(int e) {
  char b[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(e, b, sizeof(b));
  return b;
}

// FFmpeg explains a bad graph only in its log. While a graph is made, errors are collected for the exception. The
// callback is process-wide, so it is only installed for that time; other threads' messages go the default way.
std::mutex g_log_m;
thread_local std::string* t_log = nullptr;

void log_callback(void* ctx, int level, const char* fmt, va_list args) {
  if (!t_log) {
    av_log_default_callback(ctx, level, fmt, args);
    return;
  }
  if (level > AV_LOG_ERROR) return;
  char line[1024];
  static thread_local int prefix = 1;
  av_log_format_line2(ctx, level, fmt, args, line, sizeof(line), &prefix);
  *t_log += line;
}

class LogCapture {
 public:
  LogCapture() : lock_(g_log_m) {
    t_log = &text_;
    av_log_set_callback(log_callback);
  }
  ~LogCapture() {
    av_log_set_callback(av_log_default_callback);
    t_log = nullptr;
  }
  [[noreturn]] void fail(const std::string& what, int e) {
    while (!text_.empty() && (text_.back() == '\n' || text_.back() == '\r')) text_.pop_back();
    throw Error(what + ": " + (text_.empty() ? err_text(e) : text_));
  }

 private:
  std::lock_guard<std::mutex> lock_;
  std::string text_;
};

struct InOut {
  AVFilterInOut* p = nullptr;
  ~InOut() { avfilter_inout_free(&p); }
};

AVMediaType type_of(const AVFilterInOut* i, bool input) {
  return avfilter_pad_get_type(input ? i->filter_ctx->input_pads : i->filter_ctx->output_pads, i->pad_idx);
}

// avfilter_graph_parse2, but the filters get their hardware device before they are initialised
int parse(AVFilterGraph* graph, const std::string& desc, const std::function<AVBufferRef*()>& hw_device, InOut& ins,
          InOut& outs) {
  AVFilterGraphSegment* seg = nullptr;
  int r = avfilter_graph_segment_parse(graph, desc.c_str(), 0, &seg);
  if (r >= 0) r = avfilter_graph_segment_create_filters(seg, 0);
  struct Free {
    AVFilterGraphSegment*& s;
    ~Free() { avfilter_graph_segment_free(&s); }
  } free{seg};
  if (r >= 0 && hw_device)
    for (unsigned i = 0; i < graph->nb_filters; ++i)
      if (graph->filters[i]->filter->flags & AVFILTER_FLAG_HWDEVICE) {
        graph->filters[i]->hw_device_ctx = av_buffer_ref(hw_device());
        if (!graph->filters[i]->hw_device_ctx) return AVERROR(ENOMEM);
      }
  return r < 0 ? r : avfilter_graph_segment_apply(seg, 0, &ins.p, &outs.p);
}

// the clip a pad label asks for ("0", "0:v", "1:a:0"); -1: any other label or none
int label_clip(const char* name, bool video) {
  if (!name || *name < '0' || *name > '9') return -1;
  char* end = nullptr;
  const long i = std::strtol(name, &end, 10);
  const std::string rest = end, type = video ? ":v" : ":a";
  return rest.empty() || rest == type || rest == type + ":0" ? static_cast<int>(i) : -1;
}

// Filters after which the length cannot be told from the inputs' duration. Those marked true only do that when their
// inputs have different lengths or rates.
struct LengthFilter {
  const char* name;
  bool only_if_inputs_differ;
};
constexpr LengthFilter kLengthFilters[] = {
    {"concat", false},    {"interleave", false},   {"loop", false},          {"mpdecimate", false},
    {"pullup", false},    {"repeatfields", false}, {"segment", false},       {"select", false},
    {"shuffleframes", false}, {"thumbnail", false}, {"tpad", false},         {"trim", false},
    {"xfade", false},     {"xfade_opencl", false}, {"xfade_vulkan", false},  {"hstack", true},
    {"vstack", true},     {"xstack", true},        {"mix", true},            {"maskedmerge", true},
    {"streamselect", true},
    {"acrossfade", false}, {"ainterleave", false}, {"aloop", false},         {"apad", false},
    {"aselect", false},   {"asegment", false},     {"asetrate", false},      {"atempo", false},
    {"atrim", false},     {"rubberband", false},   {"silenceremove", false}, {"amix", true},
    {"amerge", true},     {"join", true},          {"astreamselect", true},
};

constexpr int kAudioBlock = 1024;  // samples fed at a time; graphs that start late start at a multiple of it

int64_t to_units(AVRational t, AVRational rate, AVRounding r) {
  return av_rescale_q_rnd(t.num, AVRational{1, t.den}, av_inv_q(rate), r);
}
// (the exact fraction can be too big for AVRational: then slightly early)
AVRational to_time(int64_t n, AVRational rate) {
  AVRational t;
  av_reduce(&t.num, &t.den, n * rate.den, rate.num, INT_MAX);
  return t;
}

}  // namespace

Shape shape_of(const std::string& graph, const std::function<AVBufferRef*()>& hw_device) {
  LogCapture log;
  std::unique_ptr<AVFilterGraph, void (*)(AVFilterGraph*)> g(avfilter_graph_alloc(),
                                                            [](AVFilterGraph* p) { avfilter_graph_free(&p); });
  if (!g) throw Error("out of memory");
  InOut ins, outs;
  if (const int r = parse(g.get(), graph, hw_device, ins, outs); r < 0)
    log.fail("bad filter graph", r);
  Shape s;
  for (const AVFilterInOut* i = outs.p; i; i = i->next) s.outputs.push_back(type_of(i, false));
  for (const AVFilterInOut* i = ins.p; i; i = i->next) s.reads_video |= type_of(i, true) == AVMEDIA_TYPE_VIDEO;
  return s;
}

// ---- Engine

Engine::Engine(std::string graph, int output, std::vector<Clip> clips, const Options& opt)
    : opt_(opt), desc_(std::move(graph)), output_(output), clips_(std::move(clips)) {
  const int cores = static_cast<int>(std::thread::hardware_concurrency());
  pool_ = std::make_unique<SlicePool>(opt_.threads > 0 ? opt_.threads : std::clamp(cores, 1, 16));
}

AVRational Engine::pad_rate(const Pad& p) const {
  return p.video ? clips_[p.clip].video->fps : AVRational{clips_[p.clip].audio->rate, 1};
}
int64_t Engine::pad_length(const Pad& p) const {
  return p.video ? clips_[p.clip].video->frames : clips_[p.clip].audio->samples;
}
bool Engine::same_rates() const {
  return std::all_of(pads_.begin(), pads_.end(), [&](const Pad& p) {
    return p.video != pads_[0].video || av_cmp_q(pad_rate(p), pad_rate(pads_[0])) == 0;
  });
}

void Engine::check_length_known() const {
  if (pads_.empty())
    throw Error("an output without inputs needs its length: frames=N, duration=seconds, or count=true if it ends by itself");
  bool differ = !same_rates();
  for (const Pad& p : pads_)  // (audio is seldom cut exactly at a frame: half a frame of difference does not count)
    differ |= p.video == pads_[0].video
                  ? pad_length(p) != pad_length(pads_[0])
                  : std::abs(static_cast<double>(pad_length(p)) / av_q2d(pad_rate(p)) -
                             static_cast<double>(pad_length(pads_[0])) / av_q2d(pad_rate(pads_[0]))) > 0.02;
  for (unsigned i = 0; i < graph_->nb_filters; ++i)
    for (const LengthFilter& f : kLengthFilters)
      if (!std::strcmp(graph_->filters[i]->filter->name, f.name) && (differ || !f.only_if_inputs_differ))
        throw Error(std::string("the output length is not known in advance with the filter '") + f.name +
                    (f.only_if_inputs_differ ? "' and inputs of different lengths or frame rates" : "'") +
                    ": give it with frames=N or duration=seconds, or use count=true to run the graph once to its end");
}

int64_t Engine::length(AVRational rate, void* host) {
  int64_t n = 0;
  if (opt_.duration.den > 0) {
    n = to_units(opt_.duration, rate, AV_ROUND_NEAR_INF);
  } else if (opt_.count) {
    while (const FramePtr f = pull(host)) {
      n += units(*f);
      if (static_cast<double>(n) / av_q2d(rate) > 100 * 3600.0)
        throw Error("count=true: the graph does not seem to end, give the length with frames=N or duration=seconds");
    }
    open();
  } else {
    check_length_known();
    const Pad* first = &pads_[0];  // of the first clip that is used; its picture rather than its sound
    for (const Pad& p : pads_)
      if (p.clip < first->clip || (p.clip == first->clip && p.video && !first->video)) first = &p;
    n = av_rescale_q_rnd(pad_length(*first), av_inv_q(pad_rate(*first)), av_inv_q(rate), AV_ROUND_NEAR_INF);
  }
  if (n <= 0) throw Error("the graph gives no output");
  return n;
}

void Engine::find_preroll() {
  // a graph that starts later numbers its output by its time, so the time has to follow the number
  if (pads_.empty() || opt_.preroll == kFromStart || rewrites_time(graph_.get(), same_rates())) return;
  AVRational rate{0, 1};  // of the frames that are counted: the slowest video input
  for (const Pad& p : pads_)
    if (p.video && (!rate.num || av_cmp_q(pad_rate(p), rate) < 0)) rate = pad_rate(p);
  if (!rate.num) rate = clips_[pads_[0].clip].video ? clips_[pads_[0].clip].video->fps : AVRational{25, 1};
  late_start_ = true;
  back_ = to_time(opt_.preroll, rate);
}

bool Engine::widen(int64_t late, AVRational rate) {
  const AVRational more{2, 5};  // (rounding when the rate changes, a filter that swallows its first frames)
  if (widened_ || late <= 0 || late > to_units(more, rate, AV_ROUND_UP)) return false;
  back_ = av_add_q(back_, more);
  return widened_ = true;
}

AVRational Engine::start_for(int64_t wanted, AVRational rate) const {
  if (!late_start_) return {0, 1};
  const AVRational t = av_sub_q(to_time(std::max<int64_t>(wanted, 0), rate), back_);
  return t.num > 0 ? t : AVRational{0, 1};
}

std::string Engine::settings() const {
  return "cache=" + std::to_string(opt_.cache) + " threads=" + std::to_string(pool_->threads()) + " restarts " +
         (late_start_ ? std::to_string(av_q2d(back_)) + " s before the wanted place" : "from the start") + ": " + desc_;
}

void Engine::open(AVRational start) {
  const Timer timer(stats.open);
  ++stats.opens;
  graph_.reset();
  pads_.clear();
  sink_ = nullptr;
  ended_ = false;
  hungry_ = false;
  started_late_ = false;

  LogCapture log;
  graph_.reset(avfilter_graph_alloc());
  if (!graph_) throw Error("out of memory");
  graph_->nb_threads = pool_->threads();
  graph_->opaque = pool_.get();
  graph_->execute = SlicePool::execute;

  InOut ins, outs;
  int r = parse(graph_.get(), desc_, opt_.hw_device, ins, outs);
  if (r < 0) log.fail("bad filter graph", r);
  const AVFilterInOut* out = outs.p;
  for (int i = 0; out && i < output_; ++i) out = out->next;
  if (!out) throw Error("the graph has no open output");

  // which clip each open input reads: by its label, else the clips no label names, in order (video and audio by
  // themselves)
  std::vector<int> want;
  std::vector<bool> used[2] = {std::vector<bool>(clips_.size()), std::vector<bool>(clips_.size())};
  const auto has = [&](size_t clip, bool video) { return video ? !!clips_[clip].video : !!clips_[clip].audio; };
  const auto kind = [](bool video) { return std::string(video ? "video" : "audio"); };
  for (const AVFilterInOut* i = ins.p; i; i = i->next) {
    const bool video = type_of(i, true) == AVMEDIA_TYPE_VIDEO;
    const int k = label_clip(i->name, video);
    if (k >= static_cast<int>(clips_.size()))
      throw Error("the graph reads input [" + std::string(i->name) + "], but only " + std::to_string(clips_.size()) +
                  " clip(s) were given");
    if (k >= 0 && !has(k, video)) throw Error("clip " + std::to_string(k) + " (counted from 0) has no " + kind(video));
    if (k >= 0) used[video][k] = true;
    want.push_back(k);
  }
  size_t at = 0;
  for (const AVFilterInOut* i = ins.p; i; i = i->next, ++at) {
    if (want[at] >= 0) continue;
    const bool video = type_of(i, true) == AVMEDIA_TYPE_VIDEO;
    size_t k = 0;
    while (k < clips_.size() && (used[video][k] || !has(k, video))) ++k;
    if (k == clips_.size()) {
      int open = 0;
      for (const AVFilterInOut* j = ins.p; j; j = j->next) open += (type_of(j, true) == AVMEDIA_TYPE_VIDEO) == video;
      throw Error("the graph has " + std::to_string(open) + " open input(s) for " + kind(video) +
                  ", more than there are clips with " + kind(video));
    }
    want[at] = static_cast<int>(k);
    used[video][k] = true;
  }
  for (size_t k = 0; k < clips_.size(); ++k)
    if (!used[0][k] && !used[1][k])
      throw Error("the graph does not use clip " + std::to_string(k) + " (counted from 0)");

  // only the filters this output depends on; the others' ends are closed
  std::set<AVFilterContext*> needed;
  std::vector<AVFilterContext*> todo{out->filter_ctx};
  while (!todo.empty()) {
    AVFilterContext* f = todo.back();
    todo.pop_back();
    if (!needed.insert(f).second) continue;
    for (unsigned i = 0; i < f->nb_inputs; ++i)
      if (f->inputs[i]) todo.push_back(f->inputs[i]->src);
  }
  std::vector<AVFilterContext*> drop;
  for (unsigned i = 0; i < graph_->nb_filters; ++i)
    if (!needed.count(graph_->filters[i])) drop.push_back(graph_->filters[i]);
  for (AVFilterContext* f : drop) avfilter_free(f);

  sink_ = avfilter_graph_alloc_filter(
      graph_.get(),
      avfilter_get_by_name(type_of(out, false) == AVMEDIA_TYPE_VIDEO ? "buffersink" : "abuffersink"), "out");
  if (!sink_) throw Error("out of memory");
  set_sink_formats(sink_);
  if ((r = avfilter_init_dict(sink_, nullptr)) < 0 ||
      (r = avfilter_link(out->filter_ctx, out->pad_idx, sink_, 0)) < 0)
    log.fail("output", r);
  for (AVFilterContext* f : needed)
    for (unsigned i = 0; i < f->nb_outputs; ++i) {
      if (f->outputs[i]) continue;
      const bool video = avfilter_pad_get_type(f->output_pads, i) == AVMEDIA_TYPE_VIDEO;
      AVFilterContext* null = nullptr;
      if ((r = avfilter_graph_create_filter(&null, avfilter_get_by_name(video ? "nullsink" : "anullsink"), nullptr,
                                            nullptr, nullptr, graph_.get())) < 0 ||
          (r = avfilter_link(f, i, null, 0)) < 0)
        log.fail("output", r);
    }

  at = 0;
  for (const AVFilterInOut* i = ins.p; i; i = i->next, ++at) {
    if (!needed.count(i->filter_ctx)) continue;
    const bool video = type_of(i, true) == AVMEDIA_TYPE_VIDEO;
    const Clip& clip = clips_[want[at]];
    AVFilterContext* src = avfilter_graph_alloc_filter(
        graph_.get(), avfilter_get_by_name(video ? "buffer" : "abuffer"), ("in" + std::to_string(at)).c_str());
    std::unique_ptr<AVBufferSrcParameters, void (*)(void*)> par(av_buffersrc_parameters_alloc(), av_free);
    if (!src || !par) throw Error("out of memory");
    if (video) {
      const VideoInput& in = *clip.video;
      if (in.format == AV_PIX_FMT_NONE)
        throw Error("FFmpeg has no counterpart of a clip's pixel format (e.g. float YUV): convert it first");
      par->format = in.format;
      par->time_base = av_inv_q(in.fps);
      par->frame_rate = in.fps;
      par->width = in.width;
      par->height = in.height;
      par->sample_aspect_ratio = in.sar;
      par->color_space = in.matrix;
      par->color_range = in.range;
      par->chroma_location = in.chroma;
      par->hw_frames_ctx = in.hw_frames.get();  // (a new reference is taken)
    } else {
      const AudioInput& in = *clip.audio;
      par->format = in.format;
      par->time_base = {1, in.rate};
      par->sample_rate = in.rate;
      if (in.mask)
        av_channel_layout_from_mask(&par->ch_layout, in.mask);
      else
        av_channel_layout_default(&par->ch_layout, in.channels);
    }
    if ((r = av_buffersrc_parameters_set(src, par.get())) < 0 || (r = avfilter_init_dict(src, nullptr)) < 0 ||
        (r = avfilter_link(src, 0, i->filter_ctx, i->pad_idx)) < 0)
      log.fail("input " + std::to_string(at), r);
    pads_.push_back({static_cast<size_t>(want[at]), video, src, 0, false});
  }
  if ((r = avfilter_graph_config(graph_.get(), nullptr)) < 0) log.fail("cannot set up the filter graph", r);

  if (start.num > 0)
    for (Pad& p : pads_) {
      const int64_t there = to_units(start, pad_rate(p), AV_ROUND_DOWN);
      // A clip that has ended by then still gives its last picture: overlay, blend, ... go on with it. Its last sound only
      // when nothing else is left: amerge, join, amix pair samples without a look at their times.
      const bool others = std::any_of(pads_.begin(), pads_.end(), [&](const Pad& o) {
        return to_units(start, pad_rate(o), AV_ROUND_DOWN) < pad_length(o);
      });
      p.next = std::min(there, std::max<int64_t>(pad_length(p) - 1, 0));
      if (!p.video) p.next -= p.next % kAudioBlock;
      if (!p.video && there >= pad_length(p) && others) p.next = pad_length(p);
      started_late_ |= p.next > 0;
    }
}

void Engine::feed(void* host) {
  // the input that was asked for most often without having a frame; if none was, the one that is furthest behind
  Pad* best = nullptr;
  unsigned best_req = 0;
  for (Pad& p : pads_) {
    if (p.eof) continue;
    const unsigned req = av_buffersrc_get_nb_failed_requests(p.src);
    if (!best || req > best_req ||
        (req == best_req &&
         av_compare_ts(p.next, av_inv_q(pad_rate(p)), best->next, av_inv_q(pad_rate(*best))) < 0)) {
      best = &p;
      best_req = req;
    }
  }
  if (!best) throw Error("the filter graph is stuck: it wants input after the end of all clips");

  const int64_t left = pad_length(*best) - best->next;
  int r;
  if (left <= 0) {
    best->eof = true;
    r = av_buffersrc_close(best->src, best->next, 0);
  } else {
    FramePtr f;  // a callback may throw; the graph is unchanged then
    int64_t n = 1;
    if (best->video) {
      const VideoInput& in = *clips_[best->clip].video;
      {
        const Timer timer(stats.input);
        f = in.get(best->next, host);
      }
      f->duration = 1;
      f->sample_aspect_ratio = in.sar;
      f->colorspace = in.matrix;
      f->color_range = in.range;
      f->chroma_location = in.chroma;
    } else {
      const AudioInput& in = *clips_[best->clip].audio;
      n = std::min<int64_t>(left, kAudioBlock);
      f.reset(av_frame_alloc());
      if (!f) throw Error("out of memory");
      f->format = in.format;
      f->sample_rate = in.rate;
      f->nb_samples = static_cast<int>(n);
      f->duration = n;
      if (in.mask)
        av_channel_layout_from_mask(&f->ch_layout, in.mask);
      else
        av_channel_layout_default(&f->ch_layout, in.channels);
      if (av_frame_get_buffer(f.get(), 0) < 0) throw Error("out of memory");
      const Timer timer(stats.input);
      in.get(f->data[0], best->next, static_cast<int>(n), host);
    }
    f->pts = best->next;
    f->time_base = av_inv_q(pad_rate(*best));
    best->next += n;
    ++stats.fed;
    r = av_buffersrc_add_frame(best->src, f.get());
  }
  if (r == AVERROR_EOF)
    best->eof = true;  // the graph wants no more of this input
  else if (r < 0)
    throw Error("filter graph: " + err_text(r));
}

FramePtr Engine::pull(void* host) {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  while (!ended_) {
    if (hungry_) {  // (an input that throws is asked again, not the graph: it would count that)
      feed(host);
      hungry_ = false;
    }
    const int r = av_buffersink_get_frame(sink_, f.get());
    if (r >= 0) {
      ++stats.made;
      return f;
    }
    if (r == AVERROR_EOF)
      ended_ = true;
    else if (r == AVERROR(EAGAIN))
      hungry_ = true;
    else
      throw Error("filter graph: " + err_text(r));
  }
  return nullptr;
}

std::vector<Span> Engine::missing(int64_t last, AVRational rate) const {
  std::vector<Span> out;
  for (const Pad& p : pads_) {
    const int64_t to = std::min(to_units(to_time(last, rate), pad_rate(p), AV_ROUND_DOWN), pad_length(p) - 1);
    if (!p.eof && p.next <= to) out.push_back({p.clip, p.video, p.next, to});
  }
  return out;
}

Plan Engine::plan(int64_t first, int64_t last, AVRational rate) const {
  Plan p;
  p.rate = rate;
  p.first = first;
  p.last = last;
  for (const Pad& pad : pads_) {
    const int64_t ahead = last < 0 ? 0 : pad.next - 1 - to_units(to_time(last, rate), pad_rate(pad), AV_ROUND_DOWN);
    p.inputs.push_back({pad.clip, pad.video, pad_rate(pad), pad_length(pad), ahead});
  }
  return p;
}

std::vector<Span> Plan::spans(int64_t from, int64_t to) const {
  std::vector<Span> out;
  if (from >= first && to <= last) return out;
  for (const Input& in : inputs) {
    const auto at = [&](int64_t i) { return to_units(to_time(i, rate), in.rate, AV_ROUND_DOWN) + in.ahead; };
    const Span s{in.clip, in.video, std::max<int64_t>(at(from - 1) + 1, 0), std::min(at(to), in.length - 1)};
    if (s.from <= s.to) out.push_back(s);
  }
  return out;
}

std::vector<std::pair<size_t, int64_t>> Plan::wanted(int64_t n, int64_t reach) const {
  constexpr int64_t kMost = 8;  // per input
  std::vector<std::pair<size_t, int64_t>> out;
  for (const Span& s : spans(n, n)) {
    if (!s.video) continue;
    int64_t had = 0;
    for (const Input& in : inputs)
      if (in.video && in.clip == s.clip) had = std::max(had, last < 0 ? 0 : to_units(to_time(last, rate), in.rate, AV_ROUND_DOWN) + in.ahead);
    if (s.to > had + reach) continue;
    for (int64_t i = std::max(s.from, s.to - kMost + 1); i <= s.to; ++i) out.emplace_back(s.clip, i);
  }
  return out;
}

// ---- VideoEngine

VideoEngine::VideoEngine(std::string graph, int output, std::vector<Clip> clips, std::vector<AVPixelFormat> formats,
                         const Options& opt, void* host)
    : Engine(std::move(graph), output, std::move(clips), opt), formats_(std::move(formats)) {
  opt_.cache = std::max(opt_.cache, 1);
  open();
  format_ = static_cast<AVPixelFormat>(av_buffersink_get_format(sink_));
  if (format_ == AV_PIX_FMT_VULKAN)
    if (const AVBufferRef* f = av_buffersink_get_hw_frames_ctx(sink_))
      sw_format_ = reinterpret_cast<const AVHWFramesContext*>(f->data)->sw_format;
  width_ = av_buffersink_get_w(sink_);
  height_ = av_buffersink_get_h(sink_);
  fps_ = av_buffersink_get_frame_rate(sink_);
  if (fps_.num <= 0 || fps_.den <= 0) fps_ = {25, 1};
  frames_ = opt_.frames > 0 ? opt_.frames : length(fps_, host);
  if (frames_ > INT_MAX) throw Error("the output has too many frames");
  find_preroll();
  if (late_start_) {
    run_to(0, host);
    if (cache_.empty() || cache_.front().frame->pts == AV_NOPTS_VALUE)
      late_start_ = false;
    else
      first_index_ = index_of(*cache_.front().frame);
  }
}

void VideoEngine::set_sink_formats(AVFilterContext* sink) {
  if (av_opt_set_array(sink, "pixel_formats", AV_OPT_SEARCH_CHILDREN, 0, static_cast<unsigned>(formats_.size()),
                       AV_OPT_TYPE_PIXEL_FMT, formats_.data()) < 0)
    throw Error("cannot set the output formats");
}

int64_t VideoEngine::index_of(const AVFrame& f) const {
  return av_rescale_q(f.pts, av_buffersink_get_time_base(sink_), av_inv_q(fps_));
}

void VideoEngine::restart(int64_t wanted) {
  cache_.clear();
  next_ = 0;
  must_reach_ = -1;
  open(wanted > 0 ? start_for(wanted, fps_) : AVRational{0, 1});
  valid_from_ = started_late_ ? wanted : 0;
}

void VideoEngine::run_to(int64_t n, void* host) {
  while (!ended_ && (cache_.empty() || cache_.back().n < n)) {
    FramePtr f = pull(host);
    if (!f) break;
    if (started_late_ && cache_.empty() && next_ == 0) {
      next_ = f->pts == AV_NOPTS_VALUE ? INT64_MAX : index_of(*f) - first_index_;
      if (next_ < 0 || next_ > n) {  // the wanted frame does not come from there: from earlier, or from the start
        const bool earlier = next_ >= 0 && widen(next_ - n, fps_);
        restart(earlier ? n : 0);
        if (!earlier) must_reach_ = n;
        continue;
      }
    }
    if (f->width != width_ || f->height != height_ || f->format != format_)
      throw Error("the graph changed its frame size or format at frame " + std::to_string(next_) +
                  "; a clip has to keep it");
    if (next_ < valid_from_) {
      ++next_;
      continue;
    }
    cache_.push_back({next_++, std::move(f)});
    shrink();
  }
}

void VideoEngine::shrink() {
  const auto newest = cache_.end() - 1;  // (always stays)
  const auto oldest = [&] {  // that nobody waits for; or the newest
    return std::find_if(cache_.begin(), newest, [&](const Cached& c) {
      return c.frame && (c.used || !std::binary_search(open_requests_.begin(), open_requests_.end(), c.n));
    });
  };
  const auto more = std::count_if(cache_.begin(), cache_.end(), [](const Cached& c) { return !!c.frame; }) - int64_t{opt_.cache};
  if (more <= 0) return;
  auto c = oldest();
  if (c != newest && more > (c->used ? 0 : keep_unused_)) c->frame.reset();
  c = oldest();
  if (c != newest && more > 1 && c->used) c->frame.reset();  // back to the normal size, step by step
  while (!cache_.front().frame) cache_.pop_front();
}

bool VideoEngine::is_jump(int64_t n, int64_t coming) const {
  const int64_t step = opt_.cache + std::max(keep_unused_, disorder_) + to_units(back_, fps_, AV_ROUND_UP);
  for (const int64_t open : open_requests_)
    if (open > coming && open < n && open <= coming + step) coming = open;
  return n > coming + step;
}

const AVFrame* VideoEngine::get(int64_t n, void* host) {
  n = std::clamp<int64_t>(n, 0, frames_ - 1);
  try {
    // (a graph that an input frame has stopped is on its way to valid_from_ or must_reach_: go on with it)
    const int64_t coming = ended_ ? next_ : std::max(next_, valid_from_);
    const bool too_early = cache_.empty() ? n < coming : n < cache_.front().n || (n <= cache_.back().n && !cache_[static_cast<size_t>(n - cache_.front().n)].frame);
    const bool far_ahead = late_start_ && !ended_ && next_ > must_reach_ && is_jump(n, coming);
    if (!graph_ || too_early || far_ahead) restart(n);
    run_to(n, host);
    // The graph ended before frame n: its last frame, from a graph that starts early enough for that one. If nothing
    // came at all: from the start.
    if (cache_.empty() && started_late_ && next_ > 1) {
      restart(next_ - 1);
      run_to(n, host);
    }
    if (cache_.empty() && started_late_) {
      restart(0);
      must_reach_ = n;
      run_to(n, host);
    }
  } catch (const Error&) {
    graph_.reset();  // its state is unknown: the next request starts over
    cache_.clear();
    throw;
  }
  if (cache_.empty()) throw Error("the graph gives no frames");
  // past the graph's end: its last frame
  const int64_t i = std::min<int64_t>(n - cache_.front().n, static_cast<int64_t>(cache_.size()) - 1);
  Cached& c = cache_[static_cast<size_t>(std::max<int64_t>(i, 0))];
  c.used = true;
  return c.frame.get();
}

// ---- AudioEngine

AudioEngine::AudioEngine(std::string graph, int output, std::vector<Clip> clips, std::vector<AVSampleFormat> formats,
                         const Options& opt, void* host)
    : Engine(std::move(graph), output, std::move(clips), opt), formats_(std::move(formats)) {
  open();
  format_ = static_cast<AVSampleFormat>(av_buffersink_get_format(sink_));
  rate_ = av_buffersink_get_sample_rate(sink_);
  AVChannelLayout l{};
  if (av_buffersink_get_ch_layout(sink_, &l) < 0) throw Error("the output has no channel layout");
  channels_ = l.nb_channels;
  if (l.order == AV_CHANNEL_ORDER_NATIVE) mask_ = l.u.mask;
  av_channel_layout_uninit(&l);
  samples_ = length({rate_, 1}, host);
  find_preroll();
}

void AudioEngine::set_sink_formats(AVFilterContext* sink) {
  if (av_opt_set_array(sink, "sample_formats", AV_OPT_SEARCH_CHILDREN, 0, static_cast<unsigned>(formats_.size()),
                       AV_OPT_TYPE_SAMPLE_FMT, formats_.data()) < 0)
    throw Error("cannot set the output formats");
}

void AudioEngine::restart(int64_t wanted) {
  blocks_.clear();
  next_ = 0;
  must_reach_ = -1;
  open(wanted > 0 ? start_for(wanted, {rate_, 1}) : AVRational{0, 1});
  goal_ = started_late_ ? wanted : 0;
}

void AudioEngine::copy(const FramePtr& f, int64_t at, uint8_t* dst, int64_t start, int64_t count) const {
  const int64_t a = std::max(at, start), b = std::min(at + f->nb_samples, start + count);
  const int64_t bytes = static_cast<int64_t>(channels_) * av_get_bytes_per_sample(format_);
  if (a < b) std::memcpy(dst + (a - start) * bytes, f->data[0] + (a - at) * bytes, static_cast<size_t>((b - a) * bytes));
}

void AudioEngine::get(void* dst_, int64_t start, int64_t count, void* host) {
  auto* dst = static_cast<uint8_t*>(dst_);
  const int64_t bytes = static_cast<int64_t>(channels_) * av_get_bytes_per_sample(format_);
  std::memset(dst, format_ == AV_SAMPLE_FMT_U8 ? 0x80 : 0, static_cast<size_t>(count * bytes));
  if (start < 0) {
    dst -= start * bytes;
    count += start;
    start = 0;
  }
  count = std::min(count, samples_ - start);
  if (count <= 0) return;

  const int64_t keep = std::max(rate_ * int64_t{10}, disorder_);  // samples kept for jumps back
  try {
    // (a graph that an input has stopped is on its way to goal_ or must_reach_: go on with it)
    const int64_t coming = std::max(next_, goal_), have = blocks_.empty() ? coming : blocks_.front().at;
    // (only behind what is kept: two readers of one clip would make graphs by turns)
    const bool far_ahead = late_start_ && !ended_ && next_ > must_reach_ && start > coming + keep + to_units(back_, {rate_, 1}, AV_ROUND_UP);
    if (!graph_ || start < have || far_ahead) restart(start);
    for (const Block& b : blocks_) copy(b.frame, b.at, dst, start, count);
    while (!ended_ && next_ < start + count) {
      FramePtr f = pull(host);
      if (!f) break;
      if (started_late_ && blocks_.empty() && next_ == 0) {
        next_ = f->pts == AV_NOPTS_VALUE ? INT64_MAX
                                         : av_rescale_q(f->pts, av_buffersink_get_time_base(sink_), {1, rate_});
        if (next_ < 0 || next_ > start) {
          const bool earlier = next_ >= 0 && widen(next_ - start, {rate_, 1});
          restart(earlier ? start : 0);
          if (!earlier) must_reach_ = start;
          continue;
        }
      }
      if (f->format != format_ || f->sample_rate != rate_ || f->ch_layout.nb_channels != channels_)
        throw Error("the graph changed its audio format; a clip has to keep it");
      copy(f, next_, dst, start, count);
      const int n = f->nb_samples;
      blocks_.push_back({next_, std::move(f)});
      next_ += n;
      while (blocks_.size() > 1 && blocks_[1].at < next_ - keep) blocks_.pop_front();
    }
  } catch (const Error&) {
    graph_.reset();
    blocks_.clear();
    throw;
  }
}

void AudioEngine::pieces(int64_t start, int64_t count, const std::function<void(const AVFrame&)>& use) const {
  for (const Block& b : blocks_)
    if (b.at < start + count && b.at + b.frame->nb_samples > start) use(*b.frame);
}

}  // namespace lavfi
