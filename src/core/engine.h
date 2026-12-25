// Runs an FFmpeg filter graph for a host that asks for frames by number.
//
// A graph only runs forwards. The engine keeps the most recent output frames; a request before them makes a new graph
// and runs it again, so that a frame never depends on the order of the requests. When every filter of the graph is
// known to look back only a few frames (lookback.cpp), the new graph starts just before the wanted frame, otherwise at
// the first one. preroll sets the distance by hand. Not thread-safe: one call at a time.
#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}

#include "core/slice_pool.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace lavfi {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct FrameDeleter {
  void operator()(AVFrame* f) const { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

struct VideoInput {
  AVPixelFormat format = AV_PIX_FMT_NONE;
  int width = 0, height = 0;
  AVRational fps{25, 1};
  AVRational sar{0, 1};
  AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
  AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
  AVChromaLocation chroma = AVCHROMA_LOC_UNSPECIFIED;
  int64_t frames = 0;
  // frame n (0 <= n < frames); the engine sets its timestamps and the properties above. May throw.
  std::function<FramePtr(int64_t n)> get;
};

constexpr int64_t kFromStart = -1, kAuto = -2;

struct Options {
  int64_t frames = -1;  // output length; < 0: work it out
  bool count = false;   // work it out by running the graph to its end once
  int64_t preroll = kAuto; // output frames to start before a wanted one; kAuto: see above; kFromStart: always from 0
  int cache = 16;       // output frames kept
  int threads = 0;      // of the graph; 0: automatic
};

struct VideoOutput {
  AVPixelFormat format = AV_PIX_FMT_NONE;
  int width = 0, height = 0;
  AVRational fps{25, 1};
  int64_t frames = 0;
};

class Engine {
 public:
  // out_formats: the pixel formats the host can take (the graph converts to one of them when needed)
  Engine(std::string graph, std::vector<VideoInput> inputs, std::vector<AVPixelFormat> out_formats, const Options& opt);
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  const VideoOutput& output() const { return out_; }
  // Output frame n; valid until the next call. After the graph's end its last frame is repeated.
  const AVFrame* get(int64_t n);

 private:
  struct Pad {              // an open input of the graph
    size_t input;           // index into inputs_
    AVFilterContext* src;
    int64_t next;           // input frame to feed next
    bool eof;
  };
  struct GraphDeleter {
    void operator()(AVFilterGraph* g) const { avfilter_graph_free(&g); }
  };

  void open(int64_t wanted = 0);  // new graph that will give output frame `wanted` (0: the inputs start at frame 0)
  void find_preroll();
  void feed();
  FramePtr pull();               // next output frame; null: end
  void run_to(int64_t n);        // fills cache_ up to frame n or the end
  int64_t index_of(const AVFrame& f) const;  // the number a frame has by its time
  bool same_rates() const;
  void check_length_known() const;
  int64_t count_frames();

  std::string desc_;
  std::vector<VideoInput> inputs_;
  std::vector<AVPixelFormat> formats_;
  Options opt_;
  VideoOutput out_;

  std::unique_ptr<SlicePool> pool_;  // outlives the graphs
  std::unique_ptr<AVFilterGraph, GraphDeleter> graph_;
  std::vector<Pad> pads_;
  AVFilterContext* sink_ = nullptr;
  int64_t pre_out_ = -1;         // a graph for frame n starts pre_out_ output + pre_in_ input frames before; -1: at 0
  int64_t pre_in_ = 0;
  int64_t first_index_ = 0;      // what the time of output frame 0 says its number is (tblend: 1)
  bool index_from_pts_ = false;  // the graph did not start at frame 0: its first frame's number comes from its time
  int64_t next_out_ = 0;         // number of the frame pull() gives next
  bool ended_ = false;

  struct Cached {
    int64_t n;
    FramePtr frame;
  };
  std::deque<Cached> cache_;     // consecutive numbers, the newest last
};

}  // namespace lavfi
