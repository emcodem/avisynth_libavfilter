#include "core/lookback.h"

extern "C" {
#include <libavutil/opt.h>
}

#include <cctype>
#include <cstring>
#include <initializer_list>

namespace lavfi {

namespace {

// Filters whose output depends on the current picture only, whatever their options are (expressions: see
// counts_frames). A filter that keeps anything from one frame to the next must not be here; tests/run_tests.py
// compares every entry's random access with a run from the start.
constexpr const char* kSpatial[] = {
    "alphaextract", "avgblur", "bilateral", "boxblur", "cas", "chromahold", "chromakey", "chromanr", "chromashift",
    "colorbalance", "colorchannelmixer", "colorcontrast", "colorcorrect", "colorhold", "colorize", "colorkey",
    "colorlevels", "colormatrix", "colorspace", "colortemperature", "convolution", "crop", "curves", "dctdnoiz",
    "deband", "deflate", "delogo", "despill", "dilation", "drawbox", "drawgrid", "edgedetect", "epx", "eq", "erosion",
    "exposure", "extractplanes", "fieldorder", "fillborders", "format", "gblur", "geq", "gradfun", "grayworld",
    "greyedge", "hflip", "hqx", "hsvhold", "hsvkey", "hue", "il", "inflate", "kirsch", "lenscorrection", "limiter",
    "lumakey", "lut", "lutrgb", "lutyuv", "median", "monochrome", "negate", "nlmeans", "noformat", "null", "pad",
    "pixelize", "prewitt", "removegrain", "roberts", "rotate", "sab", "scale", "scharr", "setdar", "setfield",
    "setparams", "setrange", "setsar", "shear", "shuffleplanes", "smartblur", "sobel", "split", "swapuv", "tonemap",
    "transpose", "unsharp", "vflip", "vibrance", "xbr", "zscale",
    // on Vulkan frames
    "avgblur_vulkan", "chromaber_vulkan", "flip_vulkan", "gblur_vulkan", "hflip_vulkan", "hwdownload", "hwupload",
    "nlmeans_vulkan", "scale_vulkan", "transpose_vulkan", "v360_vulkan", "vflip_vulkan",
    // audio: every sample by itself
    "aformat", "amerge", "anull", "asplit", "channelmap", "channelsplit", "dcshift", "join", "pan",
    "volume",
};

struct Temporal {
  const char* name;
  int back;            // input frames
  const char* option;  // plus the value of this integer option
};
constexpr Temporal kTemporal[] = {
    {"yadif", 2, nullptr}, {"bwdif", 2, nullptr}, {"bwdif_vulkan", 2, nullptr}, {"overlay_vulkan", 1, nullptr},
    {"blend_vulkan", 1, nullptr}, {"w3fdif", 2, nullptr},  {"tblend", 1, nullptr},
    {"tmix", 0, "frames"}, {"fps", 2, nullptr},   {"atadenoise", 0, "s"},
    // several inputs: the frame of a slower input that is still shown
    {"overlay", 1, nullptr}, {"blend", 1, nullptr}, {"hstack", 1, nullptr}, {"vstack", 1, nullptr},
    {"xstack", 1, nullptr},  {"maskedmerge", 1, nullptr}, {"alphamerge", 1, nullptr},
};

// Expressions can use the frame number (n, N; wrong in a graph that did not start at 0), keep values (st, ld) or be
// random. Options with such a name count too: that only costs speed.
bool counts_frames(const std::string& s) {
  const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
  for (size_t i = 0; i < s.size();) {
    if (!word(s[i])) {
      ++i;
      continue;
    }
    size_t e = i;
    while (e < s.size() && word(s[e])) ++e;
    const std::string w = s.substr(i, e - i);
    for (const char* bad : {"n", "N", "in", "on", "st", "ld", "random", "randomi", "prev_n"})
      if (w == bad) return true;
    i = e;
  }
  return false;
}

}  // namespace

int64_t lookback(const AVFilterGraph* graph, const std::string& description) {
  if (counts_frames(description)) return -1;
  int64_t sum = 0;
  for (unsigned i = 0; i < graph->nb_filters; ++i) {
    AVFilterContext* f = graph->filters[i];
    const char* name = f->filter->name;
    bool known = !std::strcmp(name, "buffer") || !std::strcmp(name, "buffersink");
    // (made by the graph itself to change the sample format; a change of the rate needs the samples before)
    known = known || (!std::strcmp(name, "aresample") && f->inputs[0]->sample_rate == f->outputs[0]->sample_rate);
    for (const char* s : kSpatial) known = known || !std::strcmp(name, s);
    for (const Temporal& t : kTemporal) {
      if (known || std::strcmp(name, t.name)) continue;
      int64_t v = 0;
      if (t.option && av_opt_get_int(f, t.option, AV_OPT_SEARCH_CHILDREN, &v) < 0) return -1;
      sum += t.back + v;
      known = true;
    }
    if (!known) return -1;
  }
  return sum;
}

bool rewrites_time(const AVFilterGraph* graph, bool same_rates) {
  const auto has = [&](std::initializer_list<const char*> names) {
    for (unsigned i = 0; i < graph->nb_filters; ++i)
      for (const char* n : names)
        if (!std::strcmp(graph->filters[i]->filter->name, n)) return true;
    return false;
  };
  if (has({"setpts", "concat", "interleave", "loop", "mpdecimate", "decimate", "pullup", "repeatfields", "segment",
           "select", "shuffleframes", "thumbnail", "tpad", "trim", "reverse", "telecine", "detelecine", "framestep",
           "tile", "untile", "separatefields", "weave", "doubleweave", "tinterlace", "interlace", "asetpts", "aselect", "atrim", "aloop", "atempo", "asetrate",
           "asegment", "ainterleave", "acrossfade", "silenceremove", "rubberband", "areverse", "apad", "adelay"}))
    return true;
  // these give a frame whenever any input has one: uneven times when the rates differ, also inside the graph
  // blend_vulkan crashes (FFmpeg N-130772) when its second input has no frame yet
  return has({"blend_vulkan", "hstack", "vstack", "xstack", "mix", "maskedmerge", "streamselect"}) &&
         (!same_rates || has({"fps", "yadif", "bwdif", "bwdif_vulkan", "w3fdif", "estdif", "framerate", "minterpolate"}));
}

}  // namespace lavfi
