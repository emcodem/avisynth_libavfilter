#include "core/engine.h"

#include "core/lookback.h"

extern "C" {
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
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
  int size() const {
    int n = 0;
    for (AVFilterInOut* i = p; i; i = i->next) ++n;
    return n;
  }
};

// the input a pad label asks for ("0", "0:v", "1:v:0"); -1: any other label or none
int label_index(const char* name) {
  if (!name || *name < '0' || *name > '9') return -1;
  char* end = nullptr;
  const long i = std::strtol(name, &end, 10);
  return !*end || !std::strcmp(end, ":v") || !std::strcmp(end, ":v:0") ? static_cast<int>(i) : -1;
}

// Filters after which the number of frames cannot be told from the frame rate. Those marked true only do that when
// their inputs have different lengths.
struct LengthFilter {
  const char* name;
  bool only_if_inputs_differ;
};
constexpr LengthFilter kLengthFilters[] = {
    {"concat", false},  {"interleave", false},    {"loop", false},   {"mpdecimate", false},
    {"pullup", false},  {"repeatfields", false}, {"segment", false},      {"select", false}, {"shuffleframes", false},
    {"thumbnail", false}, {"tpad", false},      {"trim", false},          {"xfade", false},  {"xfade_opencl", false},
    {"xfade_vulkan", false}, {"hstack", true},  {"vstack", true},         {"xstack", true},  {"mix", true},        {"maskedmerge", true},
    {"streamselect", true},
};

}  // namespace

Engine::Engine(std::string graph, std::vector<VideoInput> inputs, std::vector<AVPixelFormat> out_formats,
               const Options& opt)
    : desc_(std::move(graph)), inputs_(std::move(inputs)), formats_(std::move(out_formats)), opt_(opt) {
  opt_.cache = std::max(opt_.cache, 1);
  const int cores = static_cast<int>(std::thread::hardware_concurrency());
  pool_ = std::make_unique<SlicePool>(opt_.threads > 0 ? opt_.threads : std::clamp(cores, 1, 16));
  open();
  out_.format = static_cast<AVPixelFormat>(av_buffersink_get_format(sink_));
  out_.width = av_buffersink_get_w(sink_);
  out_.height = av_buffersink_get_h(sink_);
  out_.fps = av_buffersink_get_frame_rate(sink_);
  if (out_.fps.num <= 0 || out_.fps.den <= 0) out_.fps = inputs_.empty() ? AVRational{25, 1} : inputs_[0].fps;

  if (opt_.frames >= 0) {
    out_.frames = opt_.frames;
  } else if (opt_.count) {
    out_.frames = count_frames();
  } else {
    check_length_known();
    const VideoInput& in = inputs_[0];
    out_.frames = av_rescale_q_rnd(in.frames, av_inv_q(in.fps), av_inv_q(out_.fps), AV_ROUND_NEAR_INF);
  }
  if (out_.frames <= 0) throw Error("the graph gives no frames");
  find_preroll();
  if (out_.frames > INT_MAX) throw Error("the output has too many frames");
}

Engine::~Engine() = default;

void Engine::find_preroll() {
  // a graph that starts later numbers its frames by their time, so the time has to follow the frame number
  if (inputs_.empty() || opt_.preroll == kFromStart || rewrites_time(graph_.get(), same_rates())) return;
  if (opt_.preroll >= 0) {
    pre_out_ = opt_.preroll;
  } else if (const int64_t back = lookback(graph_.get(), desc_); back >= 0) {
    pre_out_ = 0;
    pre_in_ = back;
  } else {
    return;
  }
  run_to(0);
  if (cache_.empty() || cache_.front().frame->pts == AV_NOPTS_VALUE)
    pre_out_ = -1;
  else
    first_index_ = index_of(*cache_.front().frame);
}

int64_t Engine::index_of(const AVFrame& f) const {
  return av_rescale_q(f.pts, av_buffersink_get_time_base(sink_), av_inv_q(out_.fps));
}

bool Engine::same_rates() const {
  return std::all_of(inputs_.begin(), inputs_.end(),
                     [&](const VideoInput& i) { return av_cmp_q(i.fps, inputs_[0].fps) == 0; });
}

void Engine::check_length_known() const {
  if (inputs_.empty()) throw Error("a graph without inputs needs its length: frames=N, or count=true if it ends by itself");
  bool differ = !same_rates();
  for (const VideoInput& i : inputs_)
    differ |= av_compare_ts(i.frames, av_inv_q(i.fps), inputs_[0].frames, av_inv_q(inputs_[0].fps)) != 0;
  for (unsigned i = 0; i < graph_->nb_filters; ++i)
    for (const LengthFilter& f : kLengthFilters)
      if (!std::strcmp(graph_->filters[i]->filter->name, f.name) && (differ || !f.only_if_inputs_differ))
        throw Error(std::string("the output length is not known in advance with the filter '") + f.name +
                    (f.only_if_inputs_differ ? "' and inputs of different lengths or frame rates" : "'") +
                    ": give it with frames=N, or use count=true to run the graph once to its end");
}

void Engine::open(int64_t wanted) {
  graph_.reset();
  pads_.clear();
  sink_ = nullptr;
  cache_.clear();
  ended_ = false;
  next_out_ = 0;

  std::vector<int64_t> start(inputs_.size(), 0);
  if (pre_out_ >= 0 && wanted > pre_out_)
    for (size_t i = 0; i < inputs_.size(); ++i) {
      const VideoInput& in = inputs_[i];
      const int64_t at = av_rescale_q_rnd(wanted - pre_out_, av_inv_q(out_.fps), av_inv_q(in.fps), AV_ROUND_DOWN);
      start[i] = std::clamp<int64_t>(at - pre_in_, 0, in.frames);
    }
  index_from_pts_ = std::any_of(start.begin(), start.end(), [](int64_t s) { return s > 0; });

  LogCapture log;
  graph_.reset(avfilter_graph_alloc());
  if (!graph_) throw Error("out of memory");
  graph_->nb_threads = pool_->threads();
  graph_->opaque = pool_.get();
  graph_->execute = SlicePool::execute;

  InOut ins, outs;
  int r = avfilter_graph_parse2(graph_.get(), desc_.c_str(), &ins.p, &outs.p);
  if (r < 0) log.fail("bad filter graph", r);
  if (outs.size() != 1)
    throw Error("the graph has " + std::to_string(outs.size()) + " open outputs, only one is supported so far");
  if (avfilter_pad_get_type(outs.p->filter_ctx->output_pads, outs.p->pad_idx) != AVMEDIA_TYPE_VIDEO)
    throw Error("audio outputs are not supported yet");

  // which clip each open input reads: by its label, else the clips no label names, in order
  std::vector<int> want;
  std::vector<bool> used(inputs_.size());
  for (AVFilterInOut* i = ins.p; i; i = i->next) {
    if (avfilter_pad_get_type(i->filter_ctx->input_pads, i->pad_idx) != AVMEDIA_TYPE_VIDEO)
      throw Error("audio inputs are not supported yet");
    const int k = label_index(i->name);
    if (k >= static_cast<int>(inputs_.size()))
      throw Error("the graph reads input [" + std::string(i->name) + "], but only " + std::to_string(inputs_.size()) +
                  " clip(s) were given");
    if (k >= 0) used[k] = true;
    want.push_back(k);
  }
  for (int& k : want) {
    if (k >= 0) continue;
    const auto free = std::find(used.begin(), used.end(), false);
    if (free == used.end())
      throw Error("the graph has " + std::to_string(want.size()) + " open input(s), but only " +
                  std::to_string(inputs_.size()) + " clip(s) were given");
    k = static_cast<int>(free - used.begin());
    *free = true;
  }
  if (const auto free = std::find(used.begin(), used.end(), false); free != used.end())
    throw Error("the graph does not use clip " + std::to_string(free - used.begin()) + " (counted from 0)");

  size_t at = 0;
  for (AVFilterInOut* i = ins.p; i; i = i->next, ++at) {
    const VideoInput& in = inputs_[want[at]];
    AVFilterContext* src = avfilter_graph_alloc_filter(graph_.get(), avfilter_get_by_name("buffer"),
                                                       ("in" + std::to_string(at)).c_str());
    std::unique_ptr<AVBufferSrcParameters, void (*)(void*)> par(av_buffersrc_parameters_alloc(), av_free);
    if (!src || !par) throw Error("out of memory");
    par->format = in.format;
    par->time_base = av_inv_q(in.fps);
    par->frame_rate = in.fps;
    par->width = in.width;
    par->height = in.height;
    par->sample_aspect_ratio = in.sar;
    par->color_space = in.matrix;
    par->color_range = in.range;
    par->chroma_location = in.chroma;
    if ((r = av_buffersrc_parameters_set(src, par.get())) < 0 || (r = avfilter_init_dict(src, nullptr)) < 0 ||
        (r = avfilter_link(src, 0, i->filter_ctx, i->pad_idx)) < 0)
      log.fail("input " + std::to_string(at), r);
    pads_.push_back({static_cast<size_t>(want[at]), src, start[want[at]], false});
  }

  sink_ = avfilter_graph_alloc_filter(graph_.get(), avfilter_get_by_name("buffersink"), "out");
  if (!sink_) throw Error("out of memory");
  if ((r = av_opt_set_array(sink_, "pixel_formats", AV_OPT_SEARCH_CHILDREN, 0,
                            static_cast<unsigned>(formats_.size()), AV_OPT_TYPE_PIXEL_FMT, formats_.data())) < 0 ||
      (r = avfilter_init_dict(sink_, nullptr)) < 0 ||
      (r = avfilter_link(outs.p->filter_ctx, outs.p->pad_idx, sink_, 0)) < 0)
    log.fail("output", r);
  if ((r = avfilter_graph_config(graph_.get(), nullptr)) < 0) log.fail("cannot set up the filter graph", r);
}

void Engine::feed() {
  // the input that was asked for most often without having a frame; if none was, the one that is furthest behind
  Pad* best = nullptr;
  unsigned best_req = 0;
  for (Pad& p : pads_) {
    if (p.eof) continue;
    const unsigned req = av_buffersrc_get_nb_failed_requests(p.src);
    if (!best || req > best_req ||
        (req == best_req && av_compare_ts(p.next, av_inv_q(inputs_[p.input].fps), best->next,
                                          av_inv_q(inputs_[best->input].fps)) < 0)) {
      best = &p;
      best_req = req;
    }
  }
  if (!best) throw Error("the filter graph is stuck: it wants input after the end of all clips");

  const VideoInput& in = inputs_[best->input];
  int r;
  if (best->next >= in.frames) {
    best->eof = true;
    r = av_buffersrc_close(best->src, best->next, 0);
  } else {
    FramePtr f = in.get(best->next);  // may throw; the graph is unchanged then
    f->pts = best->next;
    f->duration = 1;
    f->time_base = av_inv_q(in.fps);
    f->sample_aspect_ratio = in.sar;
    f->colorspace = in.matrix;
    f->color_range = in.range;
    f->chroma_location = in.chroma;
    ++best->next;
    r = av_buffersrc_add_frame(best->src, f.get());
  }
  if (r < 0 && r != AVERROR_EOF) throw Error("filter graph: " + err_text(r));
  if (r == AVERROR_EOF) best->eof = true;  // the graph wants no more of this input
}

FramePtr Engine::pull() {
  FramePtr f(av_frame_alloc());
  if (!f) throw Error("out of memory");
  while (!ended_) {
    const int r = av_buffersink_get_frame(sink_, f.get());
    if (r >= 0) return f;
    if (r == AVERROR_EOF)
      ended_ = true;
    else if (r == AVERROR(EAGAIN))
      feed();
    else
      throw Error("filter graph: " + err_text(r));
  }
  return nullptr;
}

int64_t Engine::count_frames() {
  constexpr int64_t kMax = 10000000;
  int64_t n = 0;
  while (pull())
    if (++n > kMax) throw Error("count=true: the graph does not seem to end, give the length with frames=N");
  open();
  return n;
}

void Engine::run_to(int64_t n) {
  while (!ended_ && (cache_.empty() || cache_.back().n < n)) {
    FramePtr f = pull();
    if (!f) break;
    if (index_from_pts_) {
      index_from_pts_ = false;
      next_out_ = f->pts == AV_NOPTS_VALUE ? INT64_MAX : index_of(*f) - first_index_;
      if (next_out_ < 0 || next_out_ > n) {  // the wanted frame does not come from there: from the start
        open();
        continue;
      }
    }
    if (f->width != out_.width || f->height != out_.height || f->format != out_.format)
      throw Error("the graph changed its frame size or format at frame " + std::to_string(next_out_) +
                  "; a clip has to keep it");
    cache_.push_back({next_out_++, std::move(f)});
    if (cache_.size() > static_cast<size_t>(opt_.cache)) cache_.pop_front();
  }
}

const AVFrame* Engine::get(int64_t n) {
  n = std::clamp<int64_t>(n, 0, out_.frames - 1);

  const bool too_early = cache_.empty() ? n < next_out_ : n < cache_.front().n;
  const bool far_ahead = pre_out_ >= 0 && !ended_ && n > next_out_ + pre_out_ + pre_in_ + opt_.cache;
  if (!graph_ || too_early || far_ahead) open(n);

  try {
    run_to(n);
    if (cache_.empty() && index_from_pts_) {  // the preroll start gave no frame at all: from the start
      open();
      run_to(n);
    }
  } catch (const Error&) {
    graph_.reset();  // its state is unknown: the next request starts over
    cache_.clear();
    throw;
  }
  if (cache_.empty()) throw Error("the graph gives no frames");
  // past the graph's end: its last frame
  const int64_t i = std::min<int64_t>(n - cache_.front().n, static_cast<int64_t>(cache_.size()) - 1);
  return cache_[static_cast<size_t>(i)].frame.get();
}

}  // namespace lavfi
