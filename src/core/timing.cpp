#include "core/timing.h"

#include <cstring>
#include <initializer_list>

namespace lavfi {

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
           "asegment", "ainterleave", "acrossfade", "silenceremove", "rubberband", "areverse", "apad", "adelay",
           "dejudder", "random", "zoompan", "xfade", "freezeframes", "framepack",
           // an impulse response as second input
           "afir", "headphone"}))
    return true;
  // sound made in the graph begins at its own start, and amix, amerge, join do not look at the times
  for (unsigned i = 0; i < graph->nb_filters; ++i) {
    const AVFilterContext* f = graph->filters[i];
    if (!f->nb_inputs && f->nb_outputs && avfilter_pad_get_type(f->output_pads, 0) == AVMEDIA_TYPE_AUDIO && std::strcmp(f->filter->name, "abuffer"))
      return true;
  }
  // these give a frame whenever any input has one: uneven times when the rates differ, also inside the graph
  // blend_vulkan crashes (FFmpeg N-130772) when its second input has no frame yet
  // overlay_vulkan (same version) gives times in another unit than it says when the rates differ
  return has({"blend_vulkan", "overlay_vulkan", "hstack", "vstack", "xstack", "mix", "maskedmerge", "streamselect"}) &&
         (!same_rates || has({"fps", "yadif", "bwdif", "bwdif_vulkan", "w3fdif", "estdif", "framerate", "minterpolate"}));
}

}  // namespace lavfi
