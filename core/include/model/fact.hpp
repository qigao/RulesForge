#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "text/rfl_strings.hpp"

#include "model/value_types.hpp"

namespace rulesforge {
struct TypeDescriptor;
} // namespace rulesforge

struct IndexAccess {
  bool is_integer;
  int64_t int_index;
  std::string str_index;
  bool valid = true;
};

struct PathSegment {
  std::string name;
  bool null_safe;
  std::vector<IndexAccess> indices;
};

enum FactFlags : uint32_t {
  FACT_FLAG_NONE = 0u,
  FACT_FLAG_NATIVE_BACKED = 1u << 0,
  FACT_FLAG_STORE_OWNED = 1u << 1,
  FACT_FLAG_EXTERNAL_CMETA = 1u << 2,
};

struct Fact {
  int64_t id = 0;
  uint32_t type_id = 0;
  uint32_t flags = FACT_FLAG_NONE;
  int64_t event_time_ms = 0;
  void *native_payload = nullptr;
  size_t native_payload_size = 0;
  uint64_t present_mask = ~uint64_t{0};
  rulesforge::TypeDescriptor const *type_desc = nullptr;
  std::string type;
  rulesforge::InternedKeyMap<ConstraintValue> fields;

  bool is_native_backed() const noexcept {
    return (flags & FACT_FLAG_NATIVE_BACKED) != 0u && native_payload != nullptr &&
           type_desc != nullptr;
  }
  bool is_store_owned() const noexcept { return (flags & FACT_FLAG_STORE_OWNED) != 0u; }
  bool is_field_present(uint32_t field_index) const noexcept {
    return field_index >= 64u || ((present_mask & (uint64_t{1} << field_index)) != 0u);
  }
  void mark_field_present(uint32_t field_index) noexcept {
    if (field_index < 64u) {
      present_mask |= (uint64_t{1} << field_index);
    }
  }

  std::optional<ConstraintValue> read_native_field(std::string_view name) const;
  std::optional<ConstraintValue> get_field(std::string_view name) const;
  std::optional<ConstraintValue> get_field(std::vector<PathSegment> const &path) const;
};

using QueryValue = std::variant<Fact *, ConstraintValue>;

std::vector<PathSegment> parse_field_path(std::string_view path);
std::optional<ConstraintValue> apply_index(ConstraintValue const &val, IndexAccess const &idx,
                                           bool null_safe);
