// Whether a graph gives frames or single fields. FFmpeg does not say so.
#pragma once

#include <string>
#include <vector>

namespace lavfi {

// What the pictures of an output are to the host: frames or single fields, and which field comes first.
struct Fields {
  bool single = false;      // field-based
  bool alternate = false;   // the parity changes from frame to frame
  bool decided = false;     // the graph can set the field order: the next two count, not the parity of the clip
  bool top = false;         // frame 0 is a top field / has its top field first
  bool interlaced = false;  // frame 0 is interlaced
};

// The fields of the open outputs, in their order. Unlabelled outputs of one filter count as one. single: the clips that
// consist of single fields. top and interlaced are left to the caller.
std::vector<Fields> fields_of(const std::string& graph, const std::vector<bool>& single);

}  // namespace lavfi
