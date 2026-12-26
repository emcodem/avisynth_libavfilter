// The log of the filters (argument log, or the environment variable AVSLAVFI_LOG): one line per request, with the time of
// each part and what the graph had to do for it. tests/log_summary.py sums it up; the columns are described in PREFETCH.md.
#pragma once

#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>

namespace lavfi {

using Clock = std::chrono::steady_clock;

// What an engine did since this was last reset. Always collected (a few clock reads per frame).
struct Stats {
  Clock::duration input{}, open{};  // spent waiting for input frames in the engine / making graphs
  int made = 0;                     // output frames, or blocks of samples, that came out of the graph
  int fed = 0;                      // input frames, or blocks of samples, that went in
  int opens = 0;                    // graphs made: every one is a restart
};

// adds the time until its end to a duration
class Timer {
 public:
  explicit Timer(Clock::duration& sum) : sum_(sum), start_(Clock::now()) {}
  ~Timer() { sum_ += Clock::now() - start_; }
  Timer(const Timer&) = delete;
  Timer& operator=(const Timer&) = delete;

 private:
  Clock::duration& sum_;
  Clock::time_point start_;
};

class Trace {
 public:
  // The filters of a process that name the same file share it. The first one empties it; a file that is not such a log
  // is not touched (Error).
  static std::shared_ptr<Trace> open(const std::string& path);

  struct Request {
    char kind;  // V: picture, A: sound, R: picture that mvtools wants again
    int64_t n;  // frame / first sample
    Clock::time_point arrived, fetched, locked, made, done;
  };
  int add_filter(const std::string& description);  // gives the number of the filter
  void add(int filter, const Request& r, const Stats& s);

 private:
  explicit Trace(const std::string& path, bool append);
  std::mutex m_;
  std::ofstream file_;
  Clock::time_point start_;
  int filters_ = 0;
};

}  // namespace lavfi
