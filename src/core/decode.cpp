#include "core/decode.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <numeric>

namespace lavfi {
namespace {

// Everything that is particular to a kind of data.
struct DataType {
  int number;  // Pc bits 0-4
  AVCodecID codec;
  int length_unit;  // of Pd, in bits
  bool whole_words;  // the decoder takes the PCM words in whole bytes; otherwise their bits without gaps
};
constexpr DataType kDataTypes[] = {
    {0x01, AV_CODEC_ID_AC3, 1, false}, {0x04, AV_CODEC_ID_MP1, 1, false}, {0x05, AV_CODEC_ID_MP3, 1, false},
    {0x06, AV_CODEC_ID_MP3, 1, false}, {0x07, AV_CODEC_ID_AAC, 1, false}, {0x08, AV_CODEC_ID_MP1, 1, false},
    {0x09, AV_CODEC_ID_MP2, 1, false}, {0x0A, AV_CODEC_ID_MP3, 1, false}, {0x0B, AV_CODEC_ID_DTS, 1, false},
    {0x0C, AV_CODEC_ID_DTS, 1, false}, {0x0D, AV_CODEC_ID_DTS, 1, false}, {0x15, AV_CODEC_ID_EAC3, 8, false},
    {0x1C, AV_CODEC_ID_DOLBY_E, 1, true},
};

struct WordSize {
  int bits;
  uint32_t pa, pb;  // sync words, left-aligned in 32 bits
};
constexpr WordSize kWordSizes[] = {
    {16, 0xF8720000, 0x4E1F0000}, {20, 0x6F872000, 0x54E1F000}, {24, 0x96F87200, 0xA54E1F00}};

constexpr int64_t kBlock = 1 << 16;
constexpr int64_t kLongest = 8192;      // samples of a burst; more is no burst
constexpr int64_t kAfter = 2 * kLongest;  // of the input after a block that may count: the rest of its last burst and the next one
constexpr int64_t kJitter = 2;          // samples: bursts of e.g. 1601.6 samples start at whole ones
constexpr int64_t kWindow = 32;         // samples that are judged together: sound or data
constexpr size_t kAverage = 10;         // bursts; at 29.97 fps their distances repeat after 5
constexpr int kTaps = 32, kPhases = 1024;  // of stretch_evenly(): samples on each side, steps between two samples
constexpr size_t kBlocksKept = 4;

struct PacketDeleter {
  void operator()(AVPacket* p) const { av_packet_free(&p); }
};

// the first channels of f, interleaved
template <typename T>
void append(std::vector<float>& to, const AVFrame& f, int channels, bool planar, float scale) {
  const size_t start = to.size();
  to.resize(start + static_cast<size_t>(f.nb_samples) * channels);
  const int step = planar ? 1 : f.ch_layout.nb_channels;
  for (int c = 0; c < channels; ++c) {
    const T* s = reinterpret_cast<const T*>(f.extended_data[planar ? c : 0]) + (planar ? 0 : c);
    float* d = to.data() + start + c;
    for (int i = 0; i < f.nb_samples; ++i) d[static_cast<int64_t>(i) * channels] = static_cast<float>(s[static_cast<int64_t>(i) * step]) * scale;
  }
}

bool append(std::vector<float>& to, const AVFrame& f, int channels) {
  const auto format = static_cast<AVSampleFormat>(f.format);
  const bool planar = av_sample_fmt_is_planar(format) != 0;
  switch (av_get_packed_sample_fmt(format)) {
    case AV_SAMPLE_FMT_FLT: append<float>(to, f, channels, planar, 1.f); return true;
    case AV_SAMPLE_FMT_S16: append<int16_t>(to, f, channels, planar, 1.f / 32768); return true;
    case AV_SAMPLE_FMT_S32: append<int32_t>(to, f, channels, planar, 1.f / 2147483648.f); return true;
    default: return false;
  }
}

}  // namespace

struct BurstDecoder::Burst {
  int64_t at;            // sample of its sync words
  const DataType* type;  // null: unknown
  int word_bits;
  int64_t payload;  // samples of PCM, with the header
  int64_t bits;
  int64_t span;  // samples of the output
  // decoded
  int channels = 0, rate = 0;
  int64_t count = 0;
  bool continues = false;  // follows the burst before it directly
  bool tried = false;      // to decode it
  std::vector<float> samples;  // interleaved
};

// A part of the output, made from its start on as far as it was asked for.
struct BurstDecoder::Block {
  int64_t index, begin, end;
  int64_t limit;    // of the input that counts
  int64_t found;    // the bursts that start before this sample are known
  int64_t done;     // the output is made up to here
  int64_t gap;      // the last burst ended here
  int64_t rest = 0;  // everything before this sample is the rest of a burst that has lost its start
  size_t next = 0;  // burst
  std::deque<Burst> bursts;
  std::vector<std::pair<int64_t, int64_t>> unknown;  // data that cannot be decoded
  std::unique_ptr<AVCodecContext, CodecDeleter> codec;
  std::vector<float> samples;
};

void BurstDecoder::CodecDeleter::operator()(AVCodecContext* c) const { avcodec_free_context(&c); }
void BurstDecoder::SwrDeleter::operator()(SwrContext* s) const { swr_free(&s); }

BurstDecoder::BurstDecoder(AudioInput in, int channels) : in_(std::move(in)), channels_(channels) {
  if (in_.channels != 2)
    throw Error("the sound must have the 2 channels that carry the data together, not " + std::to_string(in_.channels) +
                " (GetChannel, MergeChannels)");
  if (in_.format != AV_SAMPLE_FMT_S16 && in_.format != AV_SAMPLE_FMT_S32)
    throw Error("the sound must be the unchanged 16, 24 or 32 bit integer samples");
  if (channels_ < 1 || channels_ > 64) throw Error("channels must be 1 to 64");
}
BurstDecoder::~BurstDecoder() = default;

void BurstDecoder::get(float* dst, int64_t start, int64_t count, void* host) {
  std::fill_n(dst, count * channels_, 0.f);
  const int64_t end = std::min(start + count, in_.samples);
  for (int64_t at = std::max<int64_t>(start, 0); at < end;) {
    Block& b = block(at / kBlock);
    const int64_t n = std::min(end, b.end) - at;
    make(b, at + n, host);
    std::copy_n(b.samples.data() + (at - b.begin) * channels_, n * channels_, dst + (at - start) * channels_);
    at += n;
  }
}

void BurstDecoder::need(int64_t from, int64_t to, void* host) {
  int64_t have = words_at_ + static_cast<int64_t>(words_.size() / 2);
  if (from < words_at_ || from > have) {
    words_.clear();
    words_at_ = have = from;
  }
  if (to <= have) return;
  std::vector<uint32_t> d(static_cast<size_t>(to - have) * 2);
  in_.get(d.data(), have, static_cast<int>(to - have), host);
  if (in_.format == AV_SAMPLE_FMT_S16) {
    const auto* s = reinterpret_cast<const uint8_t*>(d.data());
    for (size_t i = d.size(); i-- > 0;)  // in place, from the end
      d[i] = static_cast<uint32_t>(s[2 * i]) << 16 | static_cast<uint32_t>(s[2 * i + 1]) << 24;
  }
  // The past is kept for the start of the next block.
  if (const int64_t old = std::min(from, have - kBlock) - words_at_; old > kBlock) {
    words_.erase(words_.begin(), words_.begin() + old * 2);
    words_at_ += old;
  }
  words_.insert(words_.end(), d.begin(), d.end());
}

void BurstDecoder::find(Block& k, int64_t upto, void* host) {
  upto = std::min(upto, k.limit - 1);  // (the header has 2 samples)
  if (k.found < upto) need(k.found, upto + 1, host);
  int64_t s = k.found;
  for (; s < upto; ++s) {
    const uint32_t* w = words_.data() + (s - words_at_) * 2;
    if ((w[0] & 0x0F000000) != 0x08000000 && (w[0] & 0x0F000000) != 0x0F000000 && (w[0] & 0x0F000000) != 0x06000000)
      continue;  // (most samples end here)
    for (const WordSize& size : kWordSizes) {
      const uint32_t mask = ~0u << (32 - size.bits);
      if ((w[0] & mask) != size.pa || (w[1] & mask) != size.pb) continue;
      Burst b{s, nullptr, size.bits, 0, 0, 0};
      const int number = w[2] >> 16 & 31;
      for (const DataType& t : kDataTypes)
        if (t.number == number) b.type = &t;
      b.bits = static_cast<int64_t>(w[3] >> (32 - size.bits)) * (b.type ? b.type->length_unit : 1);
      b.payload = 2 + (b.bits + 2 * size.bits - 1) / (2 * size.bits);
      if (b.payload > kLongest) break;
      b.span = b.payload;
      s += b.payload - 1;  // (its data may look like anything)
      if (b.type)
        k.bursts.push_back(std::move(b));
      else
        k.unknown.emplace_back(b.at, b.at + b.span);
      break;
    }
  }
  k.found = s >= k.limit - 1 ? k.limit : s;
}

// Whether this window (a multiple of kWindow) belongs to the rest of a burst that has lost its start, or is the last one
// before it: data up to the next burst. Data looks like noise at full level, sound changes much less from sample to sample.
bool BurstDecoder::is_rest(Block& k, int64_t window, void* host) {
  if (window < k.rest) return true;
  int64_t data = 0, all = 0;
  double wild = 0;
  uint32_t bits = 0;
  for (int64_t at = window; at < window + kLongest && at + kWindow <= k.limit; at += kWindow) {
    need(at, at + kWindow, host);
    const uint32_t* w = words_.data() + (at - words_at_) * 2;
    double change = 0;
    int count = 0;
    for (int i = 2; i < 2 * kWindow; ++i) {
      if (!w[i] || !w[i - 2]) continue;  // (zeros fill up the time to the next burst)
      change += std::abs(static_cast<double>(static_cast<int32_t>(w[i])) - static_cast<int32_t>(w[i - 2]));
      ++count;
    }
    if (at > window) bits = std::accumulate(w, w + 2 * kWindow, bits, std::bit_or<uint32_t>());
    if (count > 3 && change >= 0.15 * 2147483648. * count)
      data += kWindow, wild += change, all += count;
    else if (at > window && (count > kWindow || (!data && count <= 3)))  // (a window with few samples says nothing)
      return false;
    if (!data) continue;
    find(k, at + kWindow, host);
    int64_t payload = 0, burst = 0;
    int word_bits = 32;
    for (size_t i = k.next; i < k.bursts.size(); ++i)
      if (k.bursts[i].at >= at && k.bursts[i].at < at + kWindow) burst = k.bursts[i].at, payload = k.bursts[i].payload, word_bits = k.bursts[i].word_bits;
    for (const auto& [from, to] : k.unknown)
      if (from >= at && from < at + kWindow) burst = from, payload = to - from;
    if (!payload) continue;
    // (the last window may hold the start of the next burst, which has the same words)
    if (at == window || data > 2 * payload || wild < 0.4 * 2147483648. * all || (word_bits < 32 && bits << word_bits)) return false;
    k.rest = burst;
    return true;
  }
  return false;
}

// Leaves b without samples if that fails.
void BurstDecoder::decode(Block& k, Burst& b, void* host) {
  if (b.tried) return;
  const bool whole = b.at + b.payload <= k.limit && b.bits;
  if (whole) need(b.at, b.at + b.payload, host);
  b.tried = true;
  if (!whole) return;
  if (!k.codec || k.codec->codec_id != b.type->codec) {
    k.codec.reset();
    const AVCodec* codec = avcodec_find_decoder(b.type->codec);
    if (!codec) return;
    k.codec.reset(avcodec_alloc_context3(codec));
    if (!k.codec) throw Error("out of memory");
    k.codec->thread_count = 1;
    k.codec->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
    k.codec->log_level_offset = 1000;  // quiet: damaged data is nothing unusual here
    if (avcodec_open2(k.codec.get(), codec, nullptr) < 0) {
      k.codec.reset();
      return;
    }
  } else if (!b.continues) {
    avcodec_flush_buffers(k.codec.get());
  }

  const std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
  const FramePtr frame(av_frame_alloc());
  const int out_bits = b.type->whole_words ? (b.word_bits + 7) / 8 * 8 : b.word_bits;
  const int64_t count = (b.bits + b.word_bits - 1) / b.word_bits;
  if (!packet || !frame || av_new_packet(packet.get(), static_cast<int>((count * out_bits + 7) / 8)) < 0)
    throw Error("out of memory");
  const uint32_t* w = words_.data() + (b.at + 2 - words_at_) * 2;
  uint8_t* d = packet->data;
  uint64_t bits = 0;
  int held = 0;
  for (int64_t i = 0; i < count; ++i) {
    bits = bits << out_bits | (w[i] & ~0u << (32 - b.word_bits)) >> (32 - out_bits);
    for (held += out_bits; held >= 8; held -= 8) *d++ = static_cast<uint8_t>(bits >> (held - 8));
  }
  if (held) *d = static_cast<uint8_t>(bits << (8 - held));

  if (avcodec_send_packet(k.codec.get(), packet.get()) < 0) return;
  while (avcodec_receive_frame(k.codec.get(), frame.get()) >= 0) {
    const int channels = std::min(frame->ch_layout.nb_channels, channels_);
    if (b.count && (channels != b.channels || frame->sample_rate != b.rate)) continue;
    b.channels = channels;
    b.rate = frame->sample_rate;
    if (!append(b.samples, *frame, channels)) return;
    b.count += frame->nb_samples;
  }
  if (b.rate > 0 && b.count) b.span = std::max<int64_t>(1, std::llround(static_cast<double>(b.count) * in_.rate / b.rate));
  if (b.span > kLongest * 2) b.samples.clear();
}

// The span samples of a burst at the rate of the output. The bursts next to it (null: none) give the resampler its context.
std::vector<float> BurstDecoder::stretch(const Burst* before, const Burst& b, const Burst* after) {
  if (b.span == b.count) return b.samples;
  std::vector<float> in;
  const size_t n = b.samples.size();
  in.reserve(3 * n);
  for (const Burst* x : {before, &b, after}) {
    if (x && x->samples.size() == n && x->channels == b.channels)
      in.insert(in.end(), x->samples.begin(), x->samples.end());
    else
      in.resize(in.size() + n);
  }

  int from = 0, to = 0;
  av_reduce(&from, &to, b.count, b.span, INT_MAX);
  auto& swr = resamplers_[{{from, to}, b.channels}];
  if (!swr) {
    AVChannelLayout layout{};
    layout.order = AV_CHANNEL_ORDER_UNSPEC;
    layout.nb_channels = b.channels;
    SwrContext* s = nullptr;
    swr_alloc_set_opts2(&s, &layout, AV_SAMPLE_FMT_FLT, to, &layout, AV_SAMPLE_FMT_FLT, from, 0, nullptr);
    swr.reset(s);
  }
  const int64_t wanted = 2 * b.span;
  std::vector<float> out(static_cast<size_t>(wanted * b.channels));
  const auto* src = reinterpret_cast<const uint8_t*>(in.data());
  auto* dst = reinterpret_cast<uint8_t*>(out.data());
  if (!swr || swr_init(swr.get()) < 0 ||
      swr_convert(swr.get(), &dst, static_cast<int>(wanted), &src, static_cast<int>(in.size() / b.channels)) < wanted)
    throw Error("cannot resample from " + std::to_string(b.rate) + " Hz");
  out.erase(out.begin(), out.begin() + b.span * b.channels);
  return out;
}

// Bursts of e.g. 1601.6 samples start at whole ones, 1601 or 1602 apart. This is where burst i would start without the
// rounding, but for an offset of less than a sample that stays the same.
double BurstDecoder::start(const Block& k, size_t i) const {
  const Burst& b = k.bursts[i];
  const double length = static_cast<double>(b.count) * in_.rate / b.rate;
  double sum = 0;
  size_t n = 0;
  do {
    sum += static_cast<double>(k.bursts[i - n].at - b.at) + static_cast<double>(n) * length;
    ++n;
  } while (n < kAverage && n <= i && k.bursts[i - n + 1].continues);
  return static_cast<double>(b.at) + sum / static_cast<double>(n);
}

// Like stretch() for such bursts: at the same speed for all of them.
std::vector<float> BurstDecoder::stretch_evenly(const Block& k, const Burst* before, const Burst& b, const Burst* after) {
  constexpr double kPi = 3.14159265358979323846;
  std::vector<float>& sinc = sincs_[{b.rate, in_.rate}];
  if (sinc.empty()) {
    const double cutoff = 0.97 * std::min(1., static_cast<double>(in_.rate) / b.rate);
    for (int p = 0; p <= kPhases; ++p) {
      double taps[2 * kTaps], sum = 0;
      for (int i = 0; i < 2 * kTaps; ++i) {
        const double x = i - kTaps + 1 - static_cast<double>(p) / kPhases, y = kPi * cutoff * x, w = std::cos(kPi / 2 * x / kTaps);
        sum += taps[i] = (y == 0 ? 1 : std::sin(y) / y) * w * w;
      }
      for (const double t : taps) sinc.push_back(static_cast<float>(t / sum));
    }
  }

  const int channels = b.channels, n = static_cast<int>(b.count);
  std::vector<float> in(static_cast<size_t>(n + 4 * kTaps) * channels);  // the burst with 2 * kTaps samples around it
  const auto alike = [&](const Burst* x) { return x && x->samples.size() == b.samples.size() && x->channels == channels && n >= 2 * kTaps; };
  if (alike(before)) std::copy(before->samples.end() - 2 * kTaps * channels, before->samples.end(), in.begin());
  std::copy(b.samples.begin(), b.samples.end(), in.begin() + 2 * kTaps * channels);
  if (alike(after)) std::copy_n(after->samples.begin(), 2 * kTaps * channels, in.end() - 2 * kTaps * channels);

  const double from = start(k, k.next), length = after ? start(k, k.next + 1) - from : static_cast<double>(b.count) * in_.rate / b.rate;
  std::vector<float> out(static_cast<size_t>(b.span) * channels);
  for (int64_t t = 0; t < b.span; ++t) {
    const double at = std::clamp((static_cast<double>(b.at + t) - from) * n / length, -static_cast<double>(kTaps), static_cast<double>(n + kTaps - 1));
    const double whole = std::floor(at), phase = (at - whole) * kPhases;
    const int p = std::min(static_cast<int>(phase), kPhases - 1);
    const float part = static_cast<float>(phase - p);
    const float *a = sinc.data() + p * 2 * kTaps, *z = a + 2 * kTaps;
    const float* s = in.data() + (static_cast<int64_t>(whole) + kTaps + 1) * channels;
    float* d = out.data() + t * channels;
    for (int j = 0; j < 2 * kTaps; ++j, s += channels) {
      const float g = a[j] + (z[j] - a[j]) * part;
      for (int c = 0; c < channels; ++c) d[c] += g * s[c];
    }
  }
  return out;
}

BurstDecoder::Block& BurstDecoder::block(int64_t index) {
  for (const auto& b : blocks_)
    if (b->index == index) return *b;
  auto k = std::make_unique<Block>();
  k->index = index;
  k->begin = index * kBlock;
  k->end = std::min(k->begin + kBlock, in_.samples);
  k->limit = std::min(k->end + kAfter, in_.samples);
  // Before the block: enough bursts for the decoders to settle, some need the ones before.
  k->found = k->done = k->gap = std::max<int64_t>(k->begin - std::max<int64_t>(in_.rate / 2, 3 * kLongest), 0);
  k->samples.resize(static_cast<size_t>(kBlock * channels_));
  blocks_.push_back(std::move(k));
  if (blocks_.size() > kBlocksKept) blocks_.pop_front();
  return *blocks_.back();
}

void BurstDecoder::make(Block& k, int64_t upto, void* host) {
  if (k.done >= upto) return;
  const auto at = [&](int64_t s) { return k.samples.data() + (s - k.begin) * channels_; };
  const auto copy_pcm = [&](int64_t a, int64_t b) {
    a = std::max(a, k.begin - kLongest);  // (a rest may begin before the block)
    b = std::min(b, k.end);
    for (int64_t s = a, end; s < b; s = end) {
      const int64_t window = s / kWindow * kWindow;
      end = std::min(b, window + kWindow);
      if (is_rest(k, window, host)) continue;
      if (end <= k.begin) continue;
      need(s, end, host);
      for (; s < end; ++s)
        for (int c = 0; c < std::min(channels_, 2); ++c)
          at(s)[c] = static_cast<float>(static_cast<int32_t>(words_[(s - words_at_) * 2 + c]) / 2147483648.);
    }
    for (const auto& [from, to] : k.unknown)
      for (int64_t s = std::max({a, from, k.begin}); s < std::min(b, to); ++s) std::fill_n(at(s), channels_, 0.f);
  };

  need(k.done, upto, host);  // (in one piece)
  while (k.done < upto) {
    const Burst* before = k.next ? &k.bursts[k.next - 1] : nullptr;
    // Less than a burst's length between two bursts: the rest of a damaged or cut one, which would be loud noise.
    const int64_t sure = before ? k.gap + before->span - kJitter : k.gap;  // a burst that starts later has PCM before it
    if (k.next == k.bursts.size()) {
      if (k.found < std::min(sure, k.limit) || k.found <= k.done) {
        find(k, std::max({sure, upto, k.done + 1}), host);
      } else {
        const int64_t to = k.found;
        copy_pcm(k.done, to);
        k.done = to;
      }
      continue;
    }

    Burst& b = k.bursts[k.next];
    if (b.at > k.done) {
      if (b.at >= sure) copy_pcm(k.done, b.at);
      k.done = b.at;
      continue;
    }
    decode(k, b, host);
    find(k, b.at + b.span + kJitter + 1, host);
    Burst* after = k.next + 1 < k.bursts.size() ? &k.bursts[k.next + 1] : nullptr;
    if (after) {
      const int64_t step = after->at - b.at;
      after->continues = !b.samples.empty() && after->type->codec == b.type->codec && std::abs(step - b.span) <= kJitter;
      if (after->continues && b.span != b.count) {
        decode(k, *after, host);  // (for the resampler)
        b.span = step;
      }
    }
    const int64_t end = after ? std::min(b.at + b.span, after->at) : b.at + b.span;
    if (!(after && after->continues) && !b.samples.empty()) {
      // Zeros follow the data. If it is sound instead, that has begun within the data.
      const int64_t a = b.at + b.payload, z = std::min({a + 8, end, k.limit});
      const bool burst = std::any_of(k.unknown.begin(), k.unknown.end(), [&](const auto& u) { return u.first >= a && u.first < z; });
      if (a < z && !burst) {
        need(a, z, host);
        const auto w = words_.begin() + (a - words_at_) * 2;
        if (std::any_of(w, w + (z - a) * 2, [](uint32_t x) { return x != 0; })) b.samples.clear();
      }
      // Silence may be the end of good data too, but not if that is too loud.
      need(b.at, a, host);
      const auto w = words_.begin() + (a - words_at_) * 2;
      if (b.payload > 10 && std::all_of(w - 16, w, [](uint32_t x) { return x == 0; }) &&
          std::any_of(b.samples.begin(), b.samples.end(), [](float x) { return !(std::abs(x) <= 1.f); }))
        b.samples.clear();
    }
    if (!b.samples.empty() && b.at < k.end && b.at + b.span > k.begin) {
      const double length = static_cast<double>(b.count) * in_.rate / b.rate;
      const bool whole = std::abs(length - std::round(length)) < 0.02;  // (FFmpeg's sample rates are rounded)
      const Burst *x = b.continues ? before : nullptr, *y = after && after->continues ? after : nullptr;
      const std::vector<float> s = whole ? stretch(x, b, y) : stretch_evenly(k, x, b, y);
      for (int64_t t = std::max(b.at, k.begin); t < std::min(end, k.end); ++t)
        std::copy_n(s.data() + (t - b.at) * b.channels, b.channels, at(t));
    }
    if (k.next) k.bursts[k.next - 1].samples = {};  // (not needed any more)
    k.done = k.gap = end;
    ++k.next;
  }
}

}  // namespace lavfi
