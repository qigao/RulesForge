#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class ReteNode;
class TerminalNode;
class QueryTerminalNode;
struct CompiledNetwork;
struct ParsedRule;

namespace rulesforge {

constexpr uint32_t kInvalidSegmentId = UINT32_MAX;
constexpr uint32_t kMaxNodesPerSegment = 64u;

struct SegmentPrototype {
  uint32_t segment_id = 0;
  uint32_t parent_segment = kInvalidSegmentId;
  ReteNode *root_node = nullptr;
  std::vector<ReteNode *> nodes;
  // Bit i is 1 iff nodes[i] requires at least one right-side fact to link
  // (HashedJoin, CrossProductJoin, Exists).
  uint64_t all_linked_mask = 0;
  std::vector<uint32_t> child_segments;
  std::vector<uint32_t> path_indices;
  bool contains_query_call = false;
  bool lazy_staging_supported = false;
};

struct PathPrototype {
  uint32_t path_id = 0;
  TerminalNode *terminal = nullptr;
  QueryTerminalNode *query_terminal = nullptr;
  ParsedRule const *rule = nullptr;
  std::string agenda_group = "MAIN";
  int salience = 0;
  std::vector<uint32_t> segment_ids;
  // Bit k is 1 iff segment k in segment_ids has all_linked_mask != 0.
  // For paths with <= 64 segments this fits in a single uint64_t word.
  uint64_t all_linked_segment_mask = 0;
  std::vector<uint64_t> extra_linked_segment_masks;
  bool is_query = false;
  bool is_direct_alpha_terminal = false;
  bool has_query_call = false;
  bool has_auto_focus = false;
  bool has_lock_on_active = false;
  bool lazy_eval_enabled = false;
};

struct NodeSegmentInfo {
  uint32_t segment_id = kInvalidSegmentId;
  uint8_t pos_in_segment = 0;
  uint64_t node_bit_mask = 0;
  bool lazy_right_staging = false;
};

struct PhreakPlan {
  std::vector<SegmentPrototype> segments;
  std::vector<PathPrototype> paths;
  std::unordered_map<TerminalNode const *, uint32_t> terminal_to_path;
  std::unordered_map<QueryTerminalNode const *, uint32_t> query_terminal_to_path;
  // Dense lookup indexed by ReteNode::id.
  std::vector<NodeSegmentInfo> node_info;
  std::vector<uint32_t> auto_focus_paths;
  std::vector<uint32_t> lock_on_active_paths;
  bool has_lazy_paths = false;
  bool has_query_call_nodes = false;

  NodeSegmentInfo const *info_for_node(int node_id) const noexcept {
    if (node_id < 0 || static_cast<size_t>(node_id) >= node_info.size()) {
      return nullptr;
    }
    auto const &info = node_info[static_cast<size_t>(node_id)];
    return info.segment_id == kInvalidSegmentId ? nullptr : &info;
  }

  static std::unique_ptr<PhreakPlan> build(CompiledNetwork const &net);
};

} // namespace rulesforge
