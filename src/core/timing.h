// Filters after which a graph cannot start in the middle of its inputs.
#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
}

namespace lavfi {

// The graph has a filter after which the time of a frame or sample does not tell where in the input it comes from (it
// changes the timing, or needs an input from its beginning). same_rates: all inputs of a kind have one rate.
bool rewrites_time(const AVFilterGraph* graph, bool same_rates);

}  // namespace lavfi
