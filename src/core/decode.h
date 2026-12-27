// Decodes sound that is carried as data bursts in stereo PCM (IEC 61937, SMPTE ST 337), at any place of a stream that
// may switch between bursts of any kind and normal PCM. Which data types are known is a table in decode.cpp.
//
// The output has the sample rate of the PCM and a fixed number of channels. A burst sounds from where it is in the PCM,
// for as long as it lasts when decoded; everything else is copied. The input is read and decoded along with the requests,
// one burst ahead. The decoders start anew at fixed places, a little before each block of the output, so that it never
// depends on the order of the requests.
// Not thread-safe: one call at a time. An input that has nothing yet can throw something that is not an Error: get() called
// again goes on from there and gives the same samples.
#pragma once

#include "core/engine.h"

struct AVCodecContext;
struct SwrContext;

#include <map>

namespace lavfi {

class BurstDecoder {
 public:
  BurstDecoder(AudioInput in, int channels);
  ~BurstDecoder();
  // interleaved float samples; silence outside of the input
  void get(float* dst, int64_t start, int64_t count, void* host);

 private:
  struct Burst;
  struct Block;
  struct CodecDeleter {
    void operator()(AVCodecContext* c) const;
  };
  struct SwrDeleter {
    void operator()(SwrContext* s) const;
  };

  Block& block(int64_t index);
  void make(Block& k, int64_t upto, void* host);  // the block's samples before upto
  void need(int64_t from, int64_t to, void* host);  // these are in the window then
  void find(Block& k, int64_t upto, void* host);  // the bursts that start before upto
  bool is_rest(Block& k, int64_t window, void* host);
  void decode(Block& k, Burst& b, void* host);
  std::vector<float> stretch(const Burst* before, const Burst& b, const Burst* after);
  double start(const Block& k, size_t i) const;
  std::vector<float> stretch_evenly(const Block& k, const Burst* before, const Burst& b, const Burst* after);

  AudioInput in_;
  int channels_;
  std::vector<uint32_t> words_;  // the window: PCM as 32 bit, left and right in turn
  int64_t words_at_ = 0;         // its first sample
  std::map<std::pair<std::pair<int, int>, int>, std::unique_ptr<SwrContext, SwrDeleter>> resamplers_;
  std::map<std::pair<int, int>, std::vector<float>> sincs_;
  std::deque<std::unique_ptr<Block>> blocks_;  // the newest last
};

}  // namespace lavfi
