// What is known about how far back the filters of a graph look.
#pragma once

extern "C" {
#include <libavfilter/avfilter.h>
}

#include <cstdint>
#include <string>

namespace lavfi {

// The number of input frames before a frame that can have an influence on it (a safe upper bound), or -1 when that is
// not known: a filter that is not in the table, or an expression that counts frames or keeps values.
int64_t lookback(const AVFilterGraph* graph, const std::string& description);

// The graph has a filter after which a frame's time does not tell its number. same_rates: all inputs have one frame rate.
bool rewrites_time(const AVFilterGraph* graph, bool same_rates);

}  // namespace lavfi
