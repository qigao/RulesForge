#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "text/rfl_strings.hpp"

#include "model/value_types.hpp"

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

struct Fact {
  int64_t id = 0;
  std::string type;
  rulesforge::InternedKeyMap<ConstraintValue> fields;
  std::optional<ConstraintValue> get_field(std::string_view name) const;
  std::optional<ConstraintValue> get_field(std::vector<PathSegment> const &path) const;
};

using QueryValue = std::variant<Fact*, ConstraintValue>;

std::vector<PathSegment> parse_field_path(std::string_view path);
std::optional<ConstraintValue> apply_index(ConstraintValue const &val, IndexAccess const &idx,
                                           bool null_safe);
