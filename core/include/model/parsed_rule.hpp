#pragma once

#include "model/constraint_types.hpp"
#include "text/rfl_strings.hpp"
#include "model/rhs_actions.hpp"
#include "model/parsed_eval.hpp"
#include "model/rule_bindings.hpp"
#include <chrono>
#include <cstdint>
#include <map>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

enum class PatternType { STANDARD, NOT, EXISTS, FORALL, EVAL, QUERY_CALL };

struct ParsedPattern; // Forward declaration
struct ConstraintNode;

struct ParsedAccumulate {
  std::unique_ptr<ParsedPattern> source_pattern;
  std::string function;
  std::optional<rulesforge::ScalarArgument> argument;
  // Only source-local names are in source_bindings. Outer aliases keep their
  // lexical token depth and field mapping in the normal RETE binding scope.
  std::map<std::string, std::string> source_bindings;
  std::map<std::string, std::string> inline_binding_to_field;
  ParsedAccumulate();
  ParsedAccumulate(ParsedAccumulate const &other);
  ParsedAccumulate(ParsedAccumulate &&) = default;
  ParsedAccumulate &operator=(ParsedAccumulate const &other);
  ParsedAccumulate &operator=(ParsedAccumulate &&) = default;
  ~ParsedAccumulate() = default;
};

struct ParsedUnnest {
  std::string source_binding;
  std::string source_field;
  rulesforge::BindingId source_id = rulesforge::invalid_binding_id;
};

struct QueryBindingProjection {
  rulesforge::BindingId id;
  std::string name;
  std::string fact_type;
};

struct ParsedQueryCall {
  std::string query_name;
  std::vector<std::string> arguments;
  std::vector<rulesforge::BindingId> argument_ids;
  // Caller-local declarations, in output order. They are not the callee's
  // declaration IDs, and each invocation owns its projection.
  std::vector<QueryBindingProjection> projections;
};

struct ParsedForall {
  std::vector<ParsedPattern> patterns;
};

enum class WindowType { TIME, LENGTH };

struct ParsedWindow {
  WindowType type;
  int64_t size; // represents elements count for LENGTH, or milliseconds for TIME
};

using PatternSource = std::variant<std::monostate, ParsedAccumulate, ParsedUnnest, ParsedQueryCall,
                                   std::string>;

struct ParsedPattern {
  PatternType type = PatternType::STANDARD;
  SourcePosition pos;
  std::string binding;
  rulesforge::BindingId binding_id = rulesforge::invalid_binding_id;
  std::string fact_type;
  std::unique_ptr<ConstraintNode> constraint_root;
  std::vector<ParsedPattern> nested_patterns;
  std::optional<rulesforge::ParsedEval> eval;
  std::optional<ParsedForall> forall_info;
  std::optional<ParsedWindow> window_info;
  PatternSource source;
  ParsedPattern();
  ParsedPattern(ParsedPattern const &other);
  ParsedPattern(ParsedPattern &&) = default;
  ParsedPattern &operator=(ParsedPattern const &other);
  ParsedPattern &operator=(ParsedPattern &&) = default;
  ~ParsedPattern() = default;
};

struct ParsedQuery {
  std::string name;
  std::vector<ParsedPattern> patterns;
  SourcePosition pos;
  std::vector<std::string> parameter_types;
  int parameter_count = 0;
  std::string source_package;
  std::vector<std::string> source_imports;
  ParsedQuery();
};

struct ParsedGlobal {
  std::string type;
  std::string name;
};

struct ParsedTimer {
  int64_t initial_delay;
  int64_t repeat_interval = -1;
};

struct ParsedRule {
  SourcePosition pos;
  std::string name;
  std::map<std::string, std::string> annotations;
  int salience = 0;
  bool salience_explicitly_set = false;
  bool no_loop = false;
  bool lock_on_active = false; // P1 FIX: lock-on-active attribute
  bool enabled = true;
  bool auto_focus = false;
  int64_t duration = 0;
  std::optional<std::string> parent_rule_name;
  std::optional<std::string> agenda_group;
  std::optional<std::string> activation_group; // P1 FIX: activation-group attribute
  std::optional<ParsedTimer> timer;
  std::vector<std::vector<ParsedPattern>> condition_groups;
  std::string source_package;
  std::vector<std::string> source_imports;
  // Action tree parsed once from the original token stream, then semantically bound.
  std::vector<CompiledAction> compiled_actions;
  // Canonical match BindingId order for the single RHS plan. Branch-local
  // token depths and alias field paths are assigned during RETE lowering.
  std::vector<std::string> rhs_binding_names;
  // For each OR branch, RHS common-ID -> its lexical LHS declaration ID.
  // The compiler does not have to rediscover exported declarations by name.
  std::vector<std::vector<rulesforge::BindingId>> rhs_binding_projections;
  // Assigned by KnowledgeBase after inheritance lowering. OR terminals share
  // their owning rule's plan. This index belongs
  // to its immutable RHS plan; source names remain diagnostic metadata.
  size_t rhs_plan_index = std::numeric_limits<size_t>::max();
  ParsedRule();
};
