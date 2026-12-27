// Runs one output of an FFmpeg filter graph for a host that asks for frames or samples by number.
//
// A graph only runs forwards. The newest part of the output is kept; a request before it makes a new graph and runs it
// from the wanted place on, as FFmpeg's player does after a seek; so does one far ahead. The filters then know nothing
// of what was before: preroll feeds them some of it first. Only graphs with filters that change the timing always start
// at 0 (timing.h). Not thread-safe: one call at a time per engine.
//
// Every output of a graph has an engine and a graph of its own, made of the filters that output depends on only.
#pragma once

#include "core/slice_pool.h"
#include "core/trace.h"

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
#include <libavutil/samplefmt.h>
}

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lavfi {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct FrameDeleter {
  void operator()(AVFrame* f) const { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

// `host` in the callbacks: what the caller gave to get() (AviSynth's environment). They may throw.
struct VideoInput {
  AVPixelFormat format = AV_PIX_FMT_NONE;
  int width = 0, height = 0;
  AVRational fps{25, 1};
  AVRational sar{0, 1};
  AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
  AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
  AVChromaLocation chroma = AVCHROMA_LOC_UNSPECIFIED;
  std::shared_ptr<AVBufferRef> hw_frames;  // format AV_PIX_FMT_VULKAN: the pool of the frames
  int64_t frames = 0;
  // frame n (0 <= n < frames); the engine sets its timestamps and the properties above
  std::function<FramePtr(int64_t n, void* host)> get;
};

struct AudioInput {
  AVSampleFormat format = AV_SAMPLE_FMT_NONE;  // interleaved
  int rate = 0;
  uint64_t mask = 0;  // speakers (AV_CH_*); 0: FFmpeg's default for this number of channels
  int channels = 0;
  int64_t samples = 0;
  std::function<void(void* dst, int64_t start, int count, void* host)> get;
};

struct Clip {
  std::optional<VideoInput> video;
  std::optional<AudioInput> audio;
};

constexpr int64_t kFromStart = -1;

struct Options {
  // the device (AVHWDeviceContext) for filters that want one, asked for when a graph has such filters
  std::function<AVBufferRef*()> hw_device;
  AVRational duration{0, 0};  // of the output, in seconds; den 0: work it out
  int64_t frames = -1;        // the same in output frames (video)
  bool count = false;         // work it out by running the graph to its end once
  int64_t preroll = 0;        // video frames to start before a wanted place; kFromStart: always at 0
  int cache = 16;             // output frames kept
  int threads = 0;            // for the filters; 0: automatic
};

struct Shape {
  std::vector<AVMediaType> outputs;  // the open ones, in order
  bool reads_video = false;
};
Shape shape_of(const std::string& graph, const std::function<AVBufferRef*()>& hw_device);

struct Span {  // of an input: frames or samples
  size_t clip;
  bool video;
  int64_t from, to;  // with both ends
};

// What an engine has and which input it will want next, for deciding things without the engine.
struct Plan {
  struct Input {
    size_t clip;
    bool video;
    AVRational rate;
    int64_t length;
    int64_t ahead;  // how far the input was ahead of the output, in input frames or samples
  };
  AVRational rate{25, 1};         // of the output
  int64_t first = 0, last = -1;  // output frames or samples that are kept
  std::vector<Input> inputs;

  // The input that the output from .. to probably adds to that of the output before it. A guess.
  std::vector<Span> spans(int64_t from, int64_t to) const;
  // The same for output frame n and the video inputs (clip, frame), but none more than `reach` ahead of what the engine
  // has had: a filter before this one keeps only so many frames that nobody has asked for yet.
  std::vector<std::pair<size_t, int64_t>> wanted(int64_t n, int64_t reach) const;
};

// An input that has nothing yet can throw something that is not an Error: the graph stays as it is, and get() called again
// goes on from there, without a difference in the output.
class Engine {
 public:
  virtual ~Engine() = default;
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  Stats stats;                   // reset by whoever wants to know
  std::string settings() const;  // for the log
  bool started_late() const { return started_late_; }  // the current graph did not start at 0

 protected:
  Engine(std::string graph, int output, std::vector<Clip> clips, const Options& opt);

  void open(AVRational start = {0, 1});  // new graph; its inputs start at this time (seconds)
  FramePtr pull(void* host);             // next piece of output; null: end
  void find_preroll();                   // sets late_start_ / back_
  int64_t length(AVRational rate, void* host);  // of the output, in units of 1/rate
  std::vector<Span> missing(int64_t last, AVRational rate) const;  // input on the way to this output, as far as the rates tell
  Plan plan(int64_t first, int64_t last, AVRational rate) const;
  // the time to start at for a wanted time; 0 when it has to be from the start
  AVRational start_for(int64_t wanted, AVRational rate) const;

  virtual void set_sink_formats(AVFilterContext* sink) = 0;
  virtual int64_t units(const AVFrame& f) const = 0;  // frames or samples in f

  Options opt_;
  AVFilterContext* sink_ = nullptr;
  bool ended_ = false;
  bool started_late_ = false;  // the current graph does not start at 0
  bool late_start_ = false;    // graphs may start late
  AVRational back_{0, 1};      // by this time before the wanted one
  // The first frame or sample of a graph that started late came after the wanted one, by so much. True: graphs start a bit
  // earlier from now on, try again. False: that was tried, or the times are strange: from the start.
  bool widen(int64_t late, AVRational rate);
  std::unique_ptr<SlicePool> pool_;  // outlives the graphs
  struct GraphDeleter {
    void operator()(AVFilterGraph* g) const { avfilter_graph_free(&g); }
  };
  std::unique_ptr<AVFilterGraph, GraphDeleter> graph_;

  struct Pad {  // an open input of the graph
    size_t clip;
    bool video;
    AVFilterContext* src;
    int64_t next;  // input frame / sample to feed next
    bool eof;
  };
  const std::vector<Pad>& pads() const { return pads_; }
  AVRational pad_rate(const Pad& p) const;
  int64_t pad_length(const Pad& p) const;

 private:
  void feed(void* host);
  bool same_rates() const;
  void check_length_known() const;

  bool widened_ = false;
  bool hungry_ = false;  // the graph waits for input
  std::string desc_;
  int output_;
  std::vector<Clip> clips_;
  std::vector<Pad> pads_;
};

class VideoEngine : public Engine {
 public:
  // formats: the pixel formats the host can take (the graph converts to one of them when needed)
  VideoEngine(std::string graph, int output, std::vector<Clip> clips, std::vector<AVPixelFormat> formats,
              const Options& opt, void* host);

  AVPixelFormat format() const { return format_; }
  AVPixelFormat sw_format() const { return sw_format_; }  // of the picture, when format() is AV_PIX_FMT_VULKAN
  int width() const { return width_; }
  int height() const { return height_; }
  AVRational fps() const { return fps_; }
  int64_t frames() const { return frames_; }
  // Output frame n; valid until the next call. After the graph's end its last frame is repeated.
  const AVFrame* get(int64_t n, void* host);
  std::vector<Span> missing(int64_t n) const { return Engine::missing(n, fps_); }
  Plan plan() const { return cache_.empty() ? Engine::plan(0, -1, fps_) : Engine::plan(cache_.front().n, cache_.back().n, fps_); }
  // So many frames more than the cache holds are kept as long as nobody has asked for the oldest: with several threads
  // the requests do not come in order.
  void keep_unused(int64_t frames) { keep_unused_ = frames; }
  // Requests can be so many frames out of order: that is no jump.
  void expect_disorder(int64_t frames) { disorder_ = frames; }
  // The frames others are waiting for at the moment, sorted: they are kept until they are asked for, and a frame behind
  // them is no jump.
  void expect(std::vector<int64_t> open) { open_requests_ = std::move(open); }

 private:
  void set_sink_formats(AVFilterContext* sink) override;
  int64_t units(const AVFrame&) const override { return 1; }
  void restart(int64_t wanted);
  void run_to(int64_t n, void* host);
  void shrink();
  bool is_jump(int64_t n, int64_t coming) const;
  int64_t index_of(const AVFrame& f) const;  // the number a frame has by its time

  std::vector<AVPixelFormat> formats_;
  AVPixelFormat format_ = AV_PIX_FMT_NONE, sw_format_ = AV_PIX_FMT_NONE;
  int width_ = 0, height_ = 0;
  AVRational fps_{25, 1};
  int64_t frames_ = 0;
  int64_t first_index_ = 0;  // what the time of output frame 0 says its number is (tblend: 1)
  int64_t next_ = 0;         // number of the frame pull() gives next
  int64_t valid_from_ = 0;   // frames before this one lack what the filters look back to (graph that started late)
  int64_t must_reach_ = -1;  // up to here the graph has to run from the start: starting late did not give this frame
  struct Cached {
    int64_t n;
    FramePtr frame;
    bool used = false;
  };
  std::deque<Cached> cache_;  // consecutive numbers, the newest last; without a picture where that was dropped already
  std::vector<int64_t> open_requests_;
  int64_t keep_unused_ = 0, disorder_ = 0;
};

class AudioEngine : public Engine {
 public:
  AudioEngine(std::string graph, int output, std::vector<Clip> clips, std::vector<AVSampleFormat> formats,
              const Options& opt, void* host);

  AVSampleFormat format() const { return format_; }  // interleaved
  int rate() const { return rate_; }
  int channels() const { return channels_; }
  uint64_t mask() const { return mask_; }  // 0: unknown
  int64_t samples() const { return samples_; }
  // Samples start .. start + count - 1; silence outside of the output.
  void get(void* dst, int64_t start, int64_t count, void* host);
  // Calls use(frame) for the pieces of the graph's output that lie in this range, as far as they are kept.
  void pieces(int64_t start, int64_t count, const std::function<void(const AVFrame&)>& use) const;
  std::vector<Span> missing(int64_t last) const { return Engine::missing(last, {rate_, 1}); }
  Plan plan() const { return blocks_.empty() ? Engine::plan(0, -1, {rate_, 1}) : Engine::plan(blocks_.front().at, next_ - 1, {rate_, 1}); }
  // Requests can be so many samples out of order: that is no jump.
  void expect_disorder(int64_t samples) { disorder_ = samples; }

 private:
  void set_sink_formats(AVFilterContext* sink) override;
  int64_t units(const AVFrame& f) const override { return f.nb_samples; }
  void restart(int64_t wanted);
  void copy(const FramePtr& f, int64_t at, uint8_t* dst, int64_t start, int64_t count) const;

  std::vector<AVSampleFormat> formats_;
  AVSampleFormat format_ = AV_SAMPLE_FMT_NONE;
  int rate_ = 0, channels_ = 0;
  uint64_t mask_ = 0;
  int64_t samples_ = 0;
  struct Block {
    int64_t at;
    FramePtr frame;
  };
  std::deque<Block> blocks_;  // without gaps, the newest last
  int64_t next_ = 0;          // first sample of the next block
  int64_t goal_ = 0;          // a graph that started late did so for this sample
  int64_t must_reach_ = -1;   // up to here the graph has to run from the start: starting late did not give this sample
  int64_t disorder_ = 0;
};

}  // namespace lavfi
