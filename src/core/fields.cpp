#include "core/fields.h"

extern "C" {
#include <libavfilter/avfilter.h>
}

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>

namespace lavfi {

namespace {

bool one_of(const char* name, std::initializer_list<const char*> names) {
  return std::any_of(names.begin(), names.end(), [&](const char* n) { return !std::strcmp(n, name); });
}

// The fields after a filter of the graph. FFmpeg does not mark single fields, so this goes by the names of the filters,
// back along their first inputs.
Fields fields_after(const AVFilterGraphSegment& s, size_t chain, size_t filter, const std::vector<bool>& single) {
  const AVFilterParams& p = *s.chains[chain]->filters[filter];
  const AVFilter* def = avfilter_get_by_name(p.filter_name);
  Fields f;
  if (def && !avfilter_filter_pad_count(def, 0) && !(def->flags & AVFILTER_FLAG_DYNAMIC_INPUTS)) {
    f.decided = true;  // a source
    return f;
  }
  const char* label = p.nb_inputs ? p.inputs[0]->label : nullptr;
  bool found = false;
  if (!label && filter > 0) {
    f = fields_after(s, chain, filter - 1, single);
    found = true;
  }
  for (size_t c = 0; label && c < s.nb_chains; ++c)
    for (size_t i = 0; i < s.chains[c]->nb_filters && !found; ++i)
      for (unsigned o = 0; o < s.chains[c]->filters[i]->nb_outputs && !found; ++o)
        if (const char* l = s.chains[c]->filters[i]->outputs[o]->label; l && !std::strcmp(l, label)) {
          f = fields_after(s, c, i, single);
          found = true;
        }
  if (!found && !single.empty()) {  // a clip: "0", "0:v", or no label
    const size_t n = label ? std::strtoul(label, nullptr, 10) : 0;
    f.single = f.alternate = single[std::min(n, single.size() - 1)];
  }

  if (one_of(p.filter_name, {"separatefields"}))
    f.single = f.alternate = true;
  else if (one_of(p.filter_name, {"doubleweave"}))
    f.single = false, f.alternate = true;
  else if (one_of(p.filter_name, {"weave", "tinterlace", "interlace", "interlace_vulkan", "yadif", "yadif_cuda", "bwdif",
                                  "bwdif_cuda", "bwdif_vulkan", "w3fdif", "estdif", "kerndeint", "mcdeint", "nnedi"}))
    f.single = f.alternate = false;
  if (one_of(p.filter_name, {"separatefields", "weave", "doubleweave", "tinterlace", "interlace", "interlace_vulkan",
                             "setfield", "setparams", "fieldorder", "fieldmatch", "telecine", "idet"}))
    f.decided = true;
  return f;
}

}  // namespace

std::vector<Fields> fields_of(const std::string& graph, const std::vector<bool>& single) {
  std::unique_ptr<AVFilterGraph, void (*)(AVFilterGraph*)> g(avfilter_graph_alloc(),
                                                            [](AVFilterGraph* p) { avfilter_graph_free(&p); });
  AVFilterGraphSegment* s = nullptr;
  std::vector<Fields> out;
  if (!g || avfilter_graph_segment_parse(g.get(), graph.c_str(), 0, &s) < 0) return out;
  const std::unique_ptr<AVFilterGraphSegment, void (*)(AVFilterGraphSegment*)> free(
      s, [](AVFilterGraphSegment* p) { avfilter_graph_segment_free(&p); });
  const auto linked = [&](const char* label) {
    for (size_t c = 0; c < s->nb_chains; ++c)
      for (size_t i = 0; i < s->chains[c]->nb_filters; ++i)
        for (unsigned k = 0; k < s->chains[c]->filters[i]->nb_inputs; ++k)
          if (const char* l = s->chains[c]->filters[i]->inputs[k]->label; l && !std::strcmp(l, label)) return true;
    return false;
  };
  for (size_t c = 0; c < s->nb_chains; ++c)
    for (size_t i = 0; i < s->chains[c]->nb_filters; ++i) {
      const AVFilterParams& p = *s->chains[c]->filters[i];
      for (unsigned o = 0; o < p.nb_outputs; ++o)
        if (const char* l = p.outputs[o]->label; l && !linked(l)) out.push_back(fields_after(*s, c, i, single));
      const AVFilter* def = avfilter_get_by_name(p.filter_name);
      const bool sink = def && !avfilter_filter_pad_count(def, 1) && !(def->flags & AVFILTER_FLAG_DYNAMIC_OUTPUTS);
      if (!p.nb_outputs && i + 1 == s->chains[c]->nb_filters && !sink) out.push_back(fields_after(*s, c, i, single));
    }
  return out;
}

}  // namespace lavfi
