#include "core/decode.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>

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
constexpr int64_t kAfter = 2 * kLongest;  // read after a block: the rest of its last burst and the next one
constexpr int64_t kJitter = 2;          // samples: bursts of e.g. 1601.6 samples start at whole ones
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
  std::vector<float> samples;  // interleaved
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
    const Block& b = block(at / kBlock, host);
    const int64_t n = std::min(end, (b.index + 1) * kBlock) - at;
    std::copy_n(b.samples.data() + at % kBlock * channels_, n * channels_, dst + (at - start) * channels_);
    at += n;
  }
}

void BurstDecoder::read(int64_t from, int64_t to, void* host) {
  std::vector<uint32_t> now(static_cast<size_t>(to - from) * 2);
  int64_t at = from;
  const int64_t have = words_at_ + static_cast<int64_t>(words_.size() / 2);
  if (from >= words_at_ && from < have) {  // the source is read once when the blocks come in order
    at = std::min(have, to);
    std::copy_n(words_.data() + (from - words_at_) * 2, (at - from) * 2, now.data());
  }
  if (at < to) {
    uint32_t* d = now.data() + (at - from) * 2;
    const int64_t n = (to - at) * 2;
    in_.get(d, at, static_cast<int>(to - at), host);
    if (in_.format == AV_SAMPLE_FMT_S16) {
      const auto* s = reinterpret_cast<const uint8_t*>(d);
      for (int64_t i = n - 1; i >= 0; --i)  // in place, from the end
        d[i] = static_cast<uint32_t>(s[2 * i]) << 16 | static_cast<uint32_t>(s[2 * i + 1]) << 24;
    }
  }
  words_ = std::move(now);
  words_at_ = from;
}

std::vector<BurstDecoder::Burst> BurstDecoder::find(int64_t from, int64_t to) const {
  std::vector<Burst> found;
  for (int64_t s = from; s + 2 <= to; ++s) {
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
      found.push_back(std::move(b));
      s += found.back().payload - 1;  // (its data may look like anything)
      break;
    }
  }
  return found;
}

// Leaves b without samples if that fails.
void BurstDecoder::decode(Burst& b, bool continues) {
  if (b.at + b.payload > words_at_ + static_cast<int64_t>(words_.size() / 2) || !b.bits) return;
  if (!codec_ || codec_->codec_id != b.type->codec) {
    codec_.reset();
    const AVCodec* codec = avcodec_find_decoder(b.type->codec);
    if (!codec) return;
    codec_.reset(avcodec_alloc_context3(codec));
    if (!codec_) throw Error("out of memory");
    codec_->thread_count = 1;
    codec_->log_level_offset = 1000;  // quiet: damaged data is nothing unusual here
    if (avcodec_open2(codec_.get(), codec, nullptr) < 0) {
      codec_.reset();
      return;
    }
  } else if (!continues) {
    avcodec_flush_buffers(codec_.get());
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

  if (avcodec_send_packet(codec_.get(), packet.get()) < 0) return;
  while (avcodec_receive_frame(codec_.get(), frame.get()) >= 0) {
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

// The samples of bursts [first, last), which follow each other and are alike, at the rate of the output: span ones for
// each. The bursts around them (null: none) give the resampler its context; what comes out is the same for any grouping.
std::vector<float> BurstDecoder::stretch(const Burst* before, const Burst* first, const Burst* last, const Burst* after) {
  std::vector<float> in;
  const size_t n = first->samples.size();
  in.reserve((last - first + 2) * n);
  const auto add = [&](const Burst* b) {
    if (b && b->samples.size() == n && b->channels == first->channels)
      in.insert(in.end(), b->samples.begin(), b->samples.end());
    else
      in.resize(in.size() + n);
  };
  const bool same_rate = first->span == first->count;
  if (!same_rate) add(before);
  for (const Burst* b = first; b != last; ++b) add(b);
  if (same_rate) return in;
  add(after);

  int from = 0, to = 0;
  av_reduce(&from, &to, first->count, first->span, INT_MAX);
  auto& swr = resamplers_[{{from, to}, first->channels}];
  if (!swr) {
    AVChannelLayout layout{};
    layout.order = AV_CHANNEL_ORDER_UNSPEC;
    layout.nb_channels = first->channels;
    SwrContext* s = nullptr;
    swr_alloc_set_opts2(&s, &layout, AV_SAMPLE_FMT_FLT, to, &layout, AV_SAMPLE_FMT_FLT, from, 0, nullptr);
    swr.reset(s);
  }
  const int64_t wanted = (last - first + 1) * first->span;
  std::vector<float> out(static_cast<size_t>(wanted * first->channels));
  const auto* src = reinterpret_cast<const uint8_t*>(in.data());
  auto* dst = reinterpret_cast<uint8_t*>(out.data());
  if (!swr || swr_init(swr.get()) < 0 ||
      swr_convert(swr.get(), &dst, static_cast<int>(wanted), &src, static_cast<int>(in.size() / first->channels)) < wanted)
    throw Error("cannot resample from " + std::to_string(first->rate) + " Hz");
  out.erase(out.begin(), out.begin() + first->span * first->channels);
  return out;
}

const BurstDecoder::Block& BurstDecoder::block(int64_t index, void* host) {
  for (const Block& b : blocks_)
    if (b.index == index) return b;

  const int64_t begin = index * kBlock, end = std::min(begin + kBlock, in_.samples);
  // Before the block: enough bursts for the decoders to settle, some need the ones before.
  const int64_t from = std::max<int64_t>(begin - std::max<int64_t>(in_.rate / 2, 3 * kLongest), 0);
  const int64_t to = std::min(end + kAfter, in_.samples);
  read(from, to, host);

  std::vector<Burst> bursts = find(from, to), unknown;
  const auto known = std::stable_partition(bursts.begin(), bursts.end(), [](const Burst& b) { return b.type != nullptr; });
  std::move(known, bursts.end(), std::back_inserter(unknown));
  bursts.erase(known, bursts.end());

  codec_.reset();  // the decoders' state comes from this block's bursts only
  std::vector<bool> continues(bursts.size() + 1);  // burst i follows burst i - 1 directly
  for (size_t i = 0; i < bursts.size(); ++i) {
    Burst& b = bursts[i];
    // (of those after the block only the first is wanted, by the resampler)
    if (!i || bursts[i - 1].at < end) decode(b, continues[i]);
    if (i + 1 == bursts.size()) break;
    const int64_t step = bursts[i + 1].at - b.at;
    continues[i + 1] = !b.samples.empty() && bursts[i + 1].type->codec == b.type->codec && std::abs(step - b.span) <= kJitter;
    if (continues[i + 1] && b.span != b.count) b.span = step;
  }

  Block out{index, std::vector<float>(static_cast<size_t>(kBlock * channels_))};
  const auto at = [&](int64_t s) { return out.samples.data() + (s - begin) * channels_; };
  const auto copy_pcm = [&](int64_t a, int64_t b) {
    a = std::max(a, begin);
    b = std::min(b, end);
    for (int64_t s = a; s < b; ++s)
      for (int c = 0; c < std::min(channels_, 2); ++c)
        at(s)[c] = static_cast<float>(static_cast<int32_t>(words_[(s - words_at_) * 2 + c]) / 2147483648.);
    for (const Burst& u : unknown)
      for (int64_t s = std::max(a, u.at); s < std::min(b, u.at + u.span); ++s) std::fill_n(at(s), channels_, 0.f);
  };

  int64_t done = from;
  for (size_t i = 0, next; i < bursts.size(); i = next) {
    const Burst& b = bursts[i];
    next = i + 1;
    const auto in_block = [&](const Burst& x) { return x.at < end && x.at + x.span > begin; };
    while (next < bursts.size() && continues[next] && bursts[next].span == b.span && bursts[next].count == b.count &&
           bursts[next].channels == b.channels && bursts[next].at == bursts[next - 1].at + b.span &&
           in_block(bursts[next]) == in_block(b))
      ++next;
    // Less than a burst's length between two bursts: the rest of a damaged or cut one, which would be loud noise.
    if (!i || b.at - done + kJitter >= bursts[i - 1].span) copy_pcm(done, b.at);
    done = bursts[next - 1].at + b.span;
    if (next < bursts.size()) done = std::min(done, bursts[next].at);
    if (b.samples.empty() || !in_block(b)) continue;
    const std::vector<float> s = stretch(continues[i] ? &b - 1 : nullptr, &b, &b + (next - i),
                                         continues[next] ? &b + (next - i) : nullptr);
    for (int64_t t = std::max(b.at, begin); t < std::min(done, end); ++t)
      std::copy_n(s.data() + (t - b.at) * b.channels, b.channels, at(t));
  }
  copy_pcm(done, end);

  blocks_.push_back(std::move(out));
  if (blocks_.size() > kBlocksKept) blocks_.pop_front();
  return blocks_.back();
}

}  // namespace lavfi
