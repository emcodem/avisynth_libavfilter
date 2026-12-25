// The worker threads of a graph's filters (AVFilterGraph.execute). FFmpeg's own ones are started and ended with each
// graph, which takes longer than a frame; these stay when the graph is made again.
#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
}

#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace lavfi {

class SlicePool {
 public:
  explicit SlicePool(int threads) {  // the calling thread is one of them
    for (int i = 1; i < threads; ++i) workers_.emplace_back([this] { work(); });
  }
  ~SlicePool() {
    {
      std::lock_guard<std::mutex> l(m_);
      quit_ = true;
    }
    wake_.notify_all();
    for (std::thread& t : workers_) t.join();
  }
  SlicePool(const SlicePool&) = delete;
  SlicePool& operator=(const SlicePool&) = delete;

  int threads() const { return static_cast<int>(workers_.size()) + 1; }

  // avfilter_execute_func; the graph's opaque is the pool
  static int execute(AVFilterContext* ctx, avfilter_action_func* func, void* arg, int* ret, int jobs) {
    static_cast<SlicePool*>(ctx->graph->opaque)->run({ctx, func, arg, ret, jobs});
    return 0;
  }

 private:
  struct Task {
    AVFilterContext* ctx;
    avfilter_action_func* func;
    void* arg;
    int* ret;
    int jobs;
  };

  void run(const Task& t) {
    std::unique_lock<std::mutex> l(m_);
    task_ = t;
    next_ = 0;
    left_ = t.jobs;
    if (t.jobs > 1) wake_.notify_all();
    take_jobs(l);
    done_.wait(l, [this] { return left_ == 0; });
  }
  void work() {
    std::unique_lock<std::mutex> l(m_);
    for (;;) {
      wake_.wait(l, [this] { return quit_ || next_ < task_.jobs; });
      if (quit_) return;
      take_jobs(l);
    }
  }
  void take_jobs(std::unique_lock<std::mutex>& l) {
    while (next_ < task_.jobs) {
      const Task t = task_;
      const int job = next_++;
      l.unlock();
      const int r = t.func(t.ctx, t.arg, job, t.jobs);
      if (t.ret) t.ret[job] = r;
      l.lock();
      if (--left_ == 0) done_.notify_one();
    }
  }

  std::mutex m_;
  std::condition_variable wake_, done_;
  Task task_{};
  int next_ = 0, left_ = 0;
  bool quit_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace lavfi
