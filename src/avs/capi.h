// AviSynth+'s C interface as the few C++ classes that plugin.cpp needs. The C++ interface of AviSynth only works with
// Visual Studio; this plugin is built with gcc, like the FFmpeg libraries in it.
//
// The functions are taken from the AviSynth that loads the plugin, not imported: under VapourSynth there is none.
#pragma once

#define NOMINMAX
#include <windows.h>

#include <cstdlib>

#define AVSC_NO_DECLSPEC
#include <avisynth_c.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <numeric>
#include <string>
#include <type_traits>
#include <utility>

namespace avs {

#define LAVFI_AVS_FUNCTIONS(F)                                                                                     \
  F(avs_add_function) F(avs_bit_blt) F(avs_check_version) F(avs_copy_clip) F(avs_copy_video_frame)                 \
  F(avs_get_audio) F(avs_get_env_property) F(avs_get_frame) F(avs_get_frame_props_ro) F(avs_get_frame_props_rw)    \
  F(avs_get_height_p) F(avs_get_parity) F(avs_get_pitch_p) F(avs_get_read_ptr_p) F(avs_get_row_size_p)             \
  F(avs_get_video_info) F(avs_get_write_ptr_p) F(avs_clip_get_error) F(avs_is_color_space) F(avs_new_c_filter)     \
  F(avs_new_video_frame_a) F(avs_new_video_frame_p_a) F(avs_num_components) F(avs_prop_delete_key)                 \
  F(avs_prop_get_int) F(avs_prop_set_data) F(avs_prop_set_int) F(avs_release_clip) F(avs_release_value)            \
  F(avs_release_video_frame) F(avs_save_string) F(avs_set_to_clip) F(avs_take_clip)
// not in every AviSynth+ with frame properties: null then
#define LAVFI_AVS_NEWER_FUNCTIONS(F) \
  F(avs_get_channel_mask) F(avs_get_var_try) F(avs_is_channel_mask_known) F(avs_set_channel_mask) F(avs_set_global_var) \
  F(avs_set_to_array)

struct Api {
#define F(name) name##_func name = nullptr;
  LAVFI_AVS_FUNCTIONS(F)
  LAVFI_AVS_NEWER_FUNCTIONS(F)
#undef F
  // caller: an address in the AviSynth library
  bool load(const void* caller);
};
extern Api api;

// An error of AviSynth or of a filter before this one, passed on as it is.
struct HostError {
  std::string message;
};

// A copy of AVS_ScriptEnvironment for every call: in AviSynth+ up to 3.7.5 all threads share the one of the filter, with
// its error text. This relies on a private struct of AviSynth (avs_core/core/avisynth_c.cpp): the IScriptEnvironment* comes
// first, then the error. mvtools wants that pointer too.
class Env {
 public:
  explicit Env(const AVS_ScriptEnvironment* e) { std::memcpy(&data_.env, e, sizeof(void*)); }
  explicit Env(void* script_environment) { data_.env = script_environment; }
  AVS_ScriptEnvironment* c() const { return reinterpret_cast<AVS_ScriptEnvironment*>(&data_); }
  void* script_environment() const { return data_.env; }  // the IScriptEnvironment of the C++ interface
  void check() const {
    if (data_.error) throw HostError{data_.error};
  }
  // The address of a string variable of the script, 0: there is none. As a number it names the script environment: every
  // environment has its own string. Not in GetFrame, where the script of another Prefetch can answer.
  uint64_t address_of(const char* variable) const {
    AVS_Value v = avs_void;
    if (!api.avs_get_var_try || !api.avs_get_var_try(c(), variable, &v)) return 0;
    const uint64_t a = avs_is_string(v) ? reinterpret_cast<uintptr_t>(avs_as_string(v)) : 0;
    api.avs_release_value(v);
    return a;
  }
  char* save(const std::string& s) const { return api.avs_save_string(c(), s.c_str(), static_cast<int>(s.size())); }

 private:
  mutable struct {
    void* env = nullptr;
    const char* error = nullptr;
    void* reserved[2] = {};
  } data_;
};

struct VideoInfo : AVS_VideoInfo {
  VideoInfo() : AVS_VideoInfo{} {}
  VideoInfo(const AVS_VideoInfo& v) : AVS_VideoInfo(v) {}
  bool HasVideo() const { return width != 0; }
  bool HasAudio() const { return audio_samples_per_second != 0; }
  bool IsPlanar() const { return pixel_type & AVS_CS_PLANAR; }
  bool IsRGB() const { return pixel_type & AVS_CS_BGR; }
  bool IsColorSpace(int cs) const { return api.avs_is_color_space(this, cs); }
  int AudioChannels() const { return HasAudio() ? nchannels : 0; }
  int SampleType() const { return sample_type; }
  int NumComponents() const { return api.avs_num_components(this); }
  bool IsFieldBased() const { return image_type & AVS_IT_FIELDBASED; }
  bool IsBFF() const { return image_type & AVS_IT_BFF; }
  void Set(int flag) { image_type |= flag; }
  void Clear(int flag) { image_type &= ~flag; }
  void SetFieldBased(bool on) { on ? Set(AVS_IT_FIELDBASED) : Clear(AVS_IT_FIELDBASED); }
  void SetFPS(unsigned num, unsigned den) {
    const unsigned g = num && den ? std::gcd(num, den) : 1;
    fps_numerator = num / g;
    fps_denominator = den / g;
  }
  bool IsChannelMaskKnown() const { return api.avs_is_channel_mask_known && api.avs_is_channel_mask_known(this); }
  unsigned GetChannelMask() const { return api.avs_get_channel_mask ? api.avs_get_channel_mask(this) : 0; }
  void SetChannelMask(bool known, unsigned mask) {
    if (api.avs_set_channel_mask) api.avs_set_channel_mask(this, known, mask);
  }
};

// a reference to a frame
class Frame {
 public:
  Frame() = default;
  explicit Frame(AVS_VideoFrame* f) : f_(f) {}  // takes over the reference
  Frame(const Frame& o) : f_(o.f_ ? api.avs_copy_video_frame(o.f_) : nullptr) {}
  Frame(Frame&& o) noexcept : f_(std::exchange(o.f_, nullptr)) {}
  Frame& operator=(Frame o) noexcept {
    std::swap(f_, o.f_);
    return *this;
  }
  ~Frame() {
    if (f_) api.avs_release_video_frame(f_);
  }
  AVS_VideoFrame* c() const { return f_; }
  AVS_VideoFrame* release() { return std::exchange(f_, nullptr); }

  const uint8_t* GetReadPtr(int plane) const { return api.avs_get_read_ptr_p(f_, plane); }
  uint8_t* GetWritePtr(int plane) const { return api.avs_get_write_ptr_p(f_, plane); }
  int GetPitch(int plane) const { return api.avs_get_pitch_p(f_, plane); }
  int GetRowSize(int plane) const { return api.avs_get_row_size_p(f_, plane); }
  int GetHeight(int plane) const { return api.avs_get_height_p(f_, plane); }

 private:
  AVS_VideoFrame* f_ = nullptr;
};

inline Frame new_frame(const VideoInfo& vi, const Frame* properties, const Env& env) {
  Frame f(properties ? api.avs_new_video_frame_p_a(env.c(), &vi, properties->c(), AVS_FRAME_ALIGN)
                     : api.avs_new_video_frame_a(env.c(), &vi, AVS_FRAME_ALIGN));
  env.check();
  if (!f.c()) throw HostError{"AviSynth gave no frame"};
  return f;
}

// A clip; copies share it. Null: no clip.
class Clip {
 public:
  Clip() = default;
  explicit Clip(AVS_Clip* c) : c_(c, [](AVS_Clip* p) { api.avs_release_clip(p); }) {}  // takes over the reference
  explicit operator bool() const { return static_cast<bool>(c_); }

  VideoInfo GetVideoInfo() const { return *api.avs_get_video_info(c_.get()); }
  bool GetParity(int n) const { return Call(*this)(api.avs_get_parity, n) > 0; }
  Frame GetFrame(int n) const {
    const Call call(*this);
    Frame f(call(api.avs_get_frame, n));
    call.check();
    if (!f.c()) throw HostError{"a clip gave no frame"};
    return f;
  }
  void GetAudio(void* buf, int64_t start, int64_t count) const {
    const Call call(*this);
    call(api.avs_get_audio, buf, start, count);
    call.check();
  }

 private:
  // The error text belongs to the AVS_Clip: every call has one of its own.
  class Call {
   public:
    explicit Call(const Clip& c) : c_(api.avs_copy_clip(c.c_.get())) {}
    ~Call() { api.avs_release_clip(c_); }
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;
    template <class Fn, class... Args>
    std::invoke_result_t<Fn, AVS_Clip*, Args...> operator()(Fn fn, Args... args) const {
      return fn(c_, args...);
    }
    void check() const {
      if (const char* e = api.avs_clip_get_error(c_)) throw HostError{e};
    }

   private:
    AVS_Clip* c_;
  };
  std::shared_ptr<AVS_Clip> c_;
};

// an argument of a script function
class Arg {
 public:
  Arg() : v_{} { v_.type = 'v'; }
  explicit Arg(const AVS_Value& v) : v_(v) {}
  Arg operator[](int i) const { return Arg(v_.d.array[i]); }
  int size() const { return v_.array_size; }
  bool Defined() const { return v_.type != 'v'; }
  bool AsBool(bool other) const { return Defined() ? v_.d.boolean != 0 : other; }
  int AsInt(int other = 0) const {
    return !Defined() ? other : v_.type == 'l' ? static_cast<int>(v_.d.longlong) : v_.d.integer;
  }
  double AsFloat() const {
    return v_.type == 'i'   ? v_.d.integer
           : v_.type == 'l' ? static_cast<double>(v_.d.longlong)
           : v_.type == 'd' ? v_.d.double_pt
                            : v_.d.floating_pt;
  }
  const char* AsString(const char* other = "") const { return Defined() ? v_.d.string : other; }
  Clip AsClip(const Env& env) const { return Clip(api.avs_take_clip(v_, env.c())); }

 private:
  AVS_Value v_;
};

inline AVS_Value text(const std::string& s, const Env& env) { return avs_new_value_string(env.save(s)); }
inline AVS_Value error(const std::string& s, const Env& env) { return avs_new_value_error(env.save(s)); }

}  // namespace avs
