#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include "iguana/json_dom.hpp"

namespace httparena {

// The public reusable parser returns a read-only view. Keep the pinned
// iguana DOM layout and its in-place permutation confined to this adapter.
inline bool round_trip_json(std::string_view input, uint32_t k,
                            std::string &output) {
  using namespace iguana::detail;
  output.clear();
  if (input.size() > 1024 * 1024) {
    return false;
  }
  // parse() resets the document on each call. No view into this workspace
  // leaves the synchronous parse, transform and write.
  thread_local json_storage storage;
  thread_local json_parser parser(storage);
  json_index root;
  try {
    root = parser.parse(input);
  } catch (const iguana::json_parse_error &) {
    return false;
  }
  if (storage.nodes[root].kind != json_kind::object &&
      storage.nodes[root].kind != json_kind::array) {
    return false;
  }

  // Each array is one node, including nested arrays. Reversing [A B] then
  // rotating right by |A| gives [reverse(A) reverse(B)].
  for (const auto &node : storage.nodes) {
    if (node.kind != json_kind::array || node.size < 2) {
      continue;
    }
    const auto split = k % node.size;
    auto reorder = [&](auto first) {
      std::reverse(first, first + split);
      std::reverse(first + split, first + node.size);
    };
    if (node.dense_array()) {
      // Contiguous leaves (including empty containers) have no child table.
      reorder(storage.nodes.begin() + node.offset());
    }
    else {
      reorder(storage.children.begin() + node.offset());
    }
  }
  output.reserve(input.size());
  write_json_node(output, storage, root, -1, 0);
  return true;
}

}  // namespace httparena
