// Decodes sound that is carried as data bursts in stereo PCM (IEC 61937, SMPTE ST 337), at any place of a stream that
// may switch between bursts of any kind and normal PCM. Which data types are known is a table in decode.cpp.
//
// The output has the sample rate of the PCM and a fixed number of channels. A burst sounds from where it is in the PCM,
// for as long as it lasts when decoded; everything else is copied. The output is made in blocks of fixed places, each
// from the PCM around it alone, so that it never depends on the order of the requests.
// Not thread-safe: one call at a time.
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
  struct Block {
    int64_t index;
    std::vector<float> samples;
  };
  struct CodecDeleter {
    void operator()(AVCodecContext* c) const;
  };
  struct SwrDeleter {
    void operator()(SwrContext* s) const;
  };

  const Block& block(int64_t index, void* host);
  void read(int64_t from, int64_t to, void* host);  // makes this the window
  std::vector<Burst> find(int64_t from, int64_t to) const;
  void decode(Burst& b, bool continues);
  std::vector<float> stretch(const Burst* before, const Burst* first, const Burst* last, const Burst* after);

  AudioInput in_;
  int channels_;
  std::vector<uint32_t> words_;  // the window: PCM as 32 bit, left and right in turn
  int64_t words_at_ = 0;         // its first sample
  std::unique_ptr<AVCodecContext, CodecDeleter> codec_;
  std::map<std::pair<std::pair<int, int>, int>, std::unique_ptr<SwrContext, SwrDeleter>> resamplers_;
  std::deque<Block> blocks_;  // the newest last
};

}  // namespace lavfi
