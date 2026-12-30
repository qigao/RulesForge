#include <algorithm>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <variant>

#include "semantic_analyzer.hpp"

#include "expression_descriptor.hpp"
#include "rhs_parser.hpp"
#include "script/script_catalog.hpp"
#include "diagnostics/logging_control.hpp"

using namespace rulesforge;

namespace
{
// Match the scalar MIR operand categories without reparsing or executing IR.
enum class ScalarKind { Unknown, Numeric, SignedInteger, UnsignedInteger, Floating,
                        Duration, Boolean, String, FormattedText, Enumeration,
                        List, Set, Map, Nil, Other };

ScalarKind scalar_kind(ParsedField const& field) {
  switch (field.type) {
    case FT_Int: case FT_Long: return ScalarKind::SignedInteger;
    case FT_UInt64: return ScalarKind::UnsignedInteger;
    case FT_Double: case FT_Float: return ScalarKind::Floating;
    case FT_Number: return ScalarKind::Numeric;
    case FT_Duration: return ScalarKind::Duration;
    case FT_List: return ScalarKind::List;
    case FT_Set: return ScalarKind::Set;
    case FT_Map: return ScalarKind::Map;
    case FT_Enum: return ScalarKind::Enumeration;
    case FT_DateTime: case FT_Date: case FT_Time: case FT_Decimal:
    case FT_BigInt: case FT_Money: return ScalarKind::FormattedText;
    case FT_Unknown: case FT_Object:
      return ScalarKind::Unknown;
    case FT_Boolean: return ScalarKind::Boolean;
    case FT_String: return ScalarKind::String;
    default: return ScalarKind::Other;
  }
}

ScalarKind scalar_kind(ConstraintValue const& value) {
  return std::holds_alternative<int64_t>(value) ? ScalarKind::SignedInteger
      : std::holds_alternative<uint64_t>(value) ? ScalarKind::UnsignedInteger
      : std::holds_alternative<double>(value) ? ScalarKind::Floating
      : std::holds_alternative<DurationValue>(value) ? ScalarKind::Duration
      : std::holds_alternative<FactList>(value) ||
        std::holds_alternative<std::shared_ptr<TypedList>>(value) ? ScalarKind::List
      : std::holds_alternative<std::shared_ptr<ValueSet>>(value) ? ScalarKind::Set
      : std::holds_alternative<std::shared_ptr<ValueMap>>(value) ? ScalarKind::Map
      : std::holds_alternative<EnumValue>(value) ? ScalarKind::Enumeration
      : std::holds_alternative<DateTimeValue>(value) ||
        std::holds_alternative<DateValue>(value) ||
        std::holds_alternative<TimeValue>(value) ||
        std::holds_alternative<DecimalValue>(value) ||
        std::holds_alternative<BigIntValue>(value) ||
        std::holds_alternative<MoneyValue>(value) ? ScalarKind::FormattedText
      : std::holds_alternative<bool>(value) ? ScalarKind::Boolean
      : std::holds_alternative<std::string>(value) ? ScalarKind::String
      : std::holds_alternative<NilValue>(value) ? ScalarKind::Nil
      : ScalarKind::Other;
}

struct ScalarType {
  ScalarKind kind = ScalarKind::Unknown;
  std::string enum_name;
};

ScalarType scalar_type(ParsedField const& field) {
  return {scalar_kind(field), field.type == FT_Enum && !field.type_params.empty()
      ? field.type_params.front().custom_type : std::string{}};
}

ScalarType scalar_type(ConstraintValue const& value) {
  auto const* enumeration = std::get_if<EnumValue>(&value);
  return {scalar_kind(value), enumeration ? enumeration->type_name : std::string{}};
}

bool compatible_enum_names(std::string_view lhs, std::string_view rhs) {
  return lhs.empty() || rhs.empty() || lhs == rhs;
}

bool numeric_kind(ScalarKind kind) {
  return kind == ScalarKind::Numeric || kind == ScalarKind::SignedInteger ||
         kind == ScalarKind::UnsignedInteger || kind == ScalarKind::Floating ||
         kind == ScalarKind::Duration;
}

bool textual_kind(ScalarKind kind) {
  return kind == ScalarKind::String || kind == ScalarKind::FormattedText;
}

// Number and arithmetic results can carry an integer or a floating value.
bool potentially_integer(ScalarKind kind) {
  return kind == ScalarKind::Unknown || kind == ScalarKind::Numeric ||
         kind == ScalarKind::SignedInteger || kind == ScalarKind::UnsignedInteger;
}

bool temporal_kind(ScalarKind kind) {
  return kind == ScalarKind::Unknown || kind == ScalarKind::Numeric ||
         kind == ScalarKind::SignedInteger;
}

bool collection_kind(ScalarKind kind) {
  return kind == ScalarKind::List || kind == ScalarKind::Set || kind == ScalarKind::Map;
}

bool nonnumeric(ScalarKind kind) {
  return kind != ScalarKind::Unknown && !numeric_kind(kind);
}

bool compatible_comparison(CompareOp op, ScalarKind lhs, ScalarKind rhs) {
  bool dynamic = lhs == ScalarKind::Unknown || rhs == ScalarKind::Unknown;
  bool comparable = dynamic || (numeric_kind(lhs) && numeric_kind(rhs)) ||
                    (textual_kind(lhs) && textual_kind(rhs));
  auto maybe_text = [](ScalarKind kind) {
    return kind == ScalarKind::Unknown || textual_kind(kind);
  };
  switch (op) {
    case CompareOp::EQ: case CompareOp::NE:
      return comparable || lhs == rhs || lhs == ScalarKind::Nil ||
             rhs == ScalarKind::Nil || lhs == ScalarKind::Other || rhs == ScalarKind::Other ||
             collection_kind(lhs) || collection_kind(rhs);
    case CompareOp::GT: case CompareOp::GE: case CompareOp::LT: case CompareOp::LE:
      return comparable;
    case CompareOp::Matches: case CompareOp::NotMatches:
    case CompareOp::StartsWith: case CompareOp::EndsWith:
      return maybe_text(lhs) && maybe_text(rhs);
    case CompareOp::Contains: case CompareOp::NotContains:
      return lhs == ScalarKind::Unknown || lhs == ScalarKind::List ||
             lhs == ScalarKind::Set || (textual_kind(lhs) && maybe_text(rhs));
    case CompareOp::MemberOf: case CompareOp::NotMemberOf:
      return rhs == ScalarKind::Unknown || rhs == ScalarKind::List || rhs == ScalarKind::Set;
    case CompareOp::ContainsKey: case CompareOp::NotContainsKey:
      return lhs == ScalarKind::Unknown || lhs == ScalarKind::Map;
    case CompareOp::LengthIs:
      return (lhs == ScalarKind::Unknown || lhs == ScalarKind::String) &&
             potentially_integer(rhs);
    case CompareOp::HasFlag:
      return potentially_integer(lhs) && potentially_integer(rhs);
    default:
      return true;
  }
}

bool validate_comparison(CompareOp op, ScalarType const& lhs, ScalarType const& rhs,
                         SemanticAnalyzer& analyzer, SourcePosition const& pos,
                         ParsedRule const& rule) {
  bool compatible = compatible_comparison(op, lhs.kind, rhs.kind);
  bool const equality = op == CompareOp::EQ || op == CompareOp::NE;
  if ((lhs.kind == ScalarKind::Enumeration || rhs.kind == ScalarKind::Enumeration) &&
      (equality || op == CompareOp::LT || op == CompareOp::LE ||
                   op == CompareOp::GT || op == CompareOp::GE)) {
    compatible = lhs.kind == ScalarKind::Unknown || rhs.kind == ScalarKind::Unknown ||
        (equality && (lhs.kind == ScalarKind::Nil || rhs.kind == ScalarKind::Nil)) ||
        (lhs.kind == rhs.kind && compatible_enum_names(lhs.enum_name, rhs.enum_name));
  }
  if (compatible) return true;
  analyzer.add_error(pos, "In rule '" + rule.name +
      "', comparison '" + std::string(compare_op_str(op)) + "' has incompatible operand types.");
  return false;
}

// Post-order nodes already encode child indices and variable ordinals.
// A unary function uses the same index for both children.
ScalarType validate_scalar_expression(ExpressionDescriptor::ScalarAstView const& ast,
                                     std::vector<ScalarType> const& variables,
                                     SemanticAnalyzer& analyzer, SourcePosition const& pos,
                                     ParsedRule const& rule) {
  using Op = ExpressionDescriptor::ScalarOp;
  std::vector<ScalarType> types;
  types.reserve(ast.nodes.size());
  for (auto const& node : ast.nodes) {
    ScalarType result{ScalarKind::Numeric, {}};
    bool invalid = false;
    switch (node.op) {
      case Op::Literal: result = scalar_type(*node.literal); break;
      case Op::Variable: result = variables[node.argument]; break;
      case Op::EnumMember: throw std::logic_error("Unresolved enum member in semantic typing");
      case Op::Not: case Op::And: case Op::Or:
        result.kind = ScalarKind::Boolean; break;
      case Op::Compare:
        if (!validate_comparison(static_cast<CompareOp>(node.argument),
                                 types[node.left], types[node.right], analyzer, pos, rule))
          return {};
        result.kind = ScalarKind::Boolean; break;
      case Op::Neg: case Op::Plus:
        invalid = nonnumeric(types[node.left].kind); break;
      case Op::Add: case Op::Sub: case Op::Mul:
        invalid = nonnumeric(types[node.left].kind) || nonnumeric(types[node.right].kind); break;
      case Op::Div: case Op::Function:
        invalid = nonnumeric(types[node.left].kind) || nonnumeric(types[node.right].kind);
        result.kind = ScalarKind::Floating; break;
    }
    if (invalid) {
      analyzer.add_error(pos, "In rule '" + rule.name +
          "', scalar arithmetic and numeric functions require numeric operands.");
      return {};
    }
    types.push_back(std::move(result));
  }
  return std::move(types[ast.root]);
}

bool compatible_primitive_assignment(ParsedField const& target, ScalarType const& value) {
  if (value.kind == ScalarKind::Unknown || value.kind == ScalarKind::Nil) return true;
  if (target.type == FT_Enum)
    return value.kind == ScalarKind::Enumeration &&
        compatible_enum_names(scalar_type(target).enum_name, value.enum_name);
  if (value.kind == ScalarKind::Enumeration)
    return target.type == FT_Object || target.type == FT_Unknown;
  switch (target.type) {
    case FT_Int: case FT_Long: case FT_UInt64: case FT_Double:
    case FT_Float: case FT_Number:
      return numeric_kind(value.kind);
    case FT_Boolean: return value.kind == ScalarKind::Boolean;
    case FT_String: return value.kind == ScalarKind::String;
    default: return true;
  }
}

bool dynamic_assignment_type(FieldType type, std::string_view name) {
  return type == FT_Unknown || (type == FT_Object && (name.empty() || parse_field_type(name) == FT_Object));
}

bool compatible_enum_arguments(std::span<TypeParameter const> target,
                               std::span<TypeParameter const> source) {
  if (target.empty() || source.empty()) return true;
  return std::equal(target.begin(), target.end(), source.begin(), source.end(),
      [](TypeParameter const& expected, TypeParameter const& actual) {
        if (dynamic_assignment_type(expected.base_type, expected.custom_type) ||
            dynamic_assignment_type(actual.base_type, actual.custom_type)) {
          return true;
        }
        if (expected.base_type != actual.base_type) {
          return !expected.contains_named_enum() && !actual.contains_named_enum();
        }
        if (expected.base_type == FT_Enum) {
          return compatible_enum_names(expected.custom_type, actual.custom_type);
        }
        return compatible_enum_arguments(expected.arguments, actual.arguments);
      });
}

bool compatible_rhs_assignment(ParsedField const& target, ScalarType const& value,
                               std::optional<ParsedField> const& source) {
  if (!compatible_primitive_assignment(target, value)) return false;
  if (value.kind == ScalarKind::Nil) return true;
  auto enum_collection = [](ParsedField const& field) {
    return collection_kind(scalar_kind(field)) &&
        std::any_of(field.type_params.begin(), field.type_params.end(), [](TypeParameter const& arg) {
          return arg.contains_named_enum();
        });
  };
  if (!enum_collection(target) && !(source && enum_collection(*source))) return true;

  auto dynamic_field = [](ParsedField const& field) {
    auto const name = field.type_params.empty() ? std::string_view{}
        : std::string_view{field.type_params.front().custom_type};
    return dynamic_assignment_type(field.type, name);
  };
  if (dynamic_field(target) || (source ? dynamic_field(*source) : value.kind == ScalarKind::Unknown)) {
    return true;
  }
  if (scalar_kind(target) != value.kind) return false;
  return !source || compatible_enum_arguments(target.type_params, source->type_params);
}

bool compatible_query_arguments(std::span<TypeParameter const> target,
                                std::span<TypeParameter const> source) {
  if (target.empty() || source.empty()) return true;
  return std::equal(target.begin(), target.end(), source.begin(), source.end(),
      [](TypeParameter const& expected, TypeParameter const& actual) {
        if (dynamic_assignment_type(expected.base_type, expected.custom_type) ||
            dynamic_assignment_type(actual.base_type, actual.custom_type)) {
          return true;
        }
        if (expected.base_type == actual.base_type) {
          return compatible_enum_names(expected.custom_type, actual.custom_type) &&
              compatible_query_arguments(expected.arguments, actual.arguments);
        }
        switch (expected.base_type) {
          case FT_Int: return actual.base_type == FT_Long;
          case FT_Long: return actual.base_type == FT_Int;
          case FT_Float: return actual.base_type == FT_Double;
          case FT_Double: return actual.base_type == FT_Float;
          case FT_Number:
            return actual.base_type == FT_Int || actual.base_type == FT_Long ||
                actual.base_type == FT_Float || actual.base_type == FT_Double;
          default: return false;
        }
      });
}

bool compatible_query_value(ParsedField const& target, ScalarType const& value,
                            std::optional<ParsedField> const& source) {
  if (!compatible_primitive_assignment(target, value)) return false;
  auto const kind = scalar_kind(target);
  if (kind == ScalarKind::Unknown || value.kind == ScalarKind::Unknown ||
      value.kind == ScalarKind::Nil || (!collection_kind(kind) && !collection_kind(value.kind)))
    return true;
  return kind == value.kind &&
      (!source || compatible_query_arguments(target.type_params, source->type_params));
}

std::string_view collect_element_type(ParsedPattern const& pattern) {
  if (auto const* aggregate = std::get_if<ParsedAccumulate>(&pattern.source))
    return aggregate->collect_element_type;
  return {};
}

// Binding compatibility is independent of token depth. Field aliases compare
// declared field types (including generic shape), not their owner or spelling.
struct BindingShape {
  BindingKind kind;
  std::string owner_type;
  std::string field_path;
  std::optional<ParsedField> field;
  std::string_view collect_element;
};

// Collection lookup uses the storage comparator, not relational numeric or
// formatted-text coercions. A typed key/element must match the stored family.
// Number and genuinely dynamic values are resolved at execution.
bool compatible_collection_value(TypeParameter const& expected, ScalarType const& value,
                                 std::optional<ParsedField> const& shape) {
  auto const actual = value.kind;
  if (actual == ScalarKind::Unknown || actual == ScalarKind::Nil ||
      expected.base_type == FT_Unknown || expected.base_type == FT_Object)
    return true;
  auto kind = scalar_kind(ParsedField{{}, expected.base_type, {}});
  if (kind == ScalarKind::Numeric)
    return actual == ScalarKind::Numeric || actual == ScalarKind::SignedInteger ||
           actual == ScalarKind::Floating;
  if (actual == ScalarKind::Numeric)
    return kind == ScalarKind::SignedInteger || kind == ScalarKind::Floating;
  if (kind != actual) return false;
  if (kind == ScalarKind::Enumeration)
    return compatible_enum_names(expected.custom_type, value.enum_name);
  if (shape && (kind == ScalarKind::Other || kind == ScalarKind::FormattedText) &&
      expected.base_type != shape->type)
    return false;
  if (!expected.arguments.empty() && shape && !shape->type_params.empty())
    return expected.arguments == shape->type_params;
  return true;
}

bool validate_collection_predicate(CompareOp op,
                                   std::optional<ParsedField> const& lhs_shape, ScalarType const& lhs,
                                   std::optional<ParsedField> const& rhs_shape, ScalarType const& rhs,
                                   SemanticAnalyzer& analyzer, SourcePosition const& pos,
                                   ParsedRule const& rule) {
  if (!validate_comparison(op, lhs, rhs, analyzer, pos, rule)) return false;
  bool const reversed = op == CompareOp::MemberOf || op == CompareOp::NotMemberOf;
  bool const key = op == CompareOp::ContainsKey || op == CompareOp::NotContainsKey;
  bool const contains = op == CompareOp::Contains || op == CompareOp::NotContains;
  if (!reversed && !key && !contains) return true;
  auto const& container = reversed ? rhs_shape : lhs_shape;
  auto const& value_shape = reversed ? lhs_shape : rhs_shape;
  auto const& value = reversed ? lhs : rhs;
  if (!container || container->type_params.empty()) return true;
  if ((key && container->type != FT_Map) ||
      (!key && container->type != FT_List && container->type != FT_Set))
    return true; // Text or explicitly dynamic receiver.
  if (compatible_collection_value(container->type_params.front(), value, value_shape))
    return true;
  analyzer.add_error(pos, "In rule '" + rule.name + "', comparison '" +
      std::string(compare_op_str(op)) + "' has incompatible collection " +
      (key ? "key" : "element") + " type.");
  return false;
}

bool compatible_binding(BindingShape const& a, BindingShape const& b) {
  if (a.kind != b.kind) return false;
  if (a.kind != BindingKind::Field)
    return a.owner_type == b.owner_type && a.collect_element == b.collect_element;
  if (!a.field || !b.field || a.field->type == FT_Unknown || b.field->type == FT_Unknown)
    return a.owner_type == b.owner_type && a.field_path == b.field_path;
  return a.field->type == b.field->type && a.field->type_params == b.field->type_params;
}

BindingShape binding_shape(SymbolInfo const& info, SemanticAnalyzer& analyzer,
                           ParsedRule const& rule) {
  auto const& pattern = *info.pattern;
  if (info.source_field_of_binding) {
    auto const& path = *info.source_field_of_binding;
    return {BindingKind::Field, pattern.fact_type, path,
            analyzer.resolve_field_path(pattern, path, rule), collect_element_type(pattern)};
  }
  auto kind = BindingKind::Fact;
  if (std::holds_alternative<ParsedAccumulate>(pattern.source)) kind = BindingKind::Aggregate;
  else if (std::holds_alternative<ParsedUnnest>(pattern.source)) kind = BindingKind::Element;
  return {kind, pattern.fact_type, {}, std::nullopt, collect_element_type(pattern)};
}

bool pattern_adds_fact_to_token(ParsedPattern const& pattern)
{
  return (pattern.type == PatternType::STANDARD
          && (std::holds_alternative<std::monostate>(pattern.source)
              || std::holds_alternative<std::string>(pattern.source)))
         || std::holds_alternative<ParsedAccumulate>(pattern.source)
         || std::holds_alternative<ParsedUnnest>(pattern.source);
}

ParsedQuery const* find_query_by_name(std::vector<ParsedQuery> const& queries,
                                      std::string const& name)
{
  auto it = std::find_if(
      queries.begin(),
      queries.end(),
      [&](ParsedQuery const& query) {
        return query.name == name ||
            (!query.source_package.empty() && query.source_package + "." + query.name == name);
      });
  return it == queries.end() ? nullptr : &*it;
}

void visit_query_calls(ParsedPattern const& pattern, auto const& visit) {
  if (auto const* call = std::get_if<ParsedQueryCall>(&pattern.source)) visit(call->query_name);
  if (auto const* aggregate = std::get_if<ParsedAccumulate>(&pattern.source)) {
    if (aggregate->source_pattern) visit_query_calls(*aggregate->source_pattern, visit);
  }
  for (auto const& child : pattern.nested_patterns) visit_query_calls(child, visit);
  if (pattern.forall_info) {
    for (auto const& child : pattern.forall_info->patterns) visit_query_calls(child, visit);
  }
}

}  // anonymous namespace

void analyze_constraint_node_recursive(ConstraintNode* node,
                                       ParsedPattern const& pattern,
                                       int depth,
                                       SymbolTable const& existing_symbols,
                                       SymbolTable& new_symbols,
                                       SemanticAnalyzer& analyzer,
                                       ParsedRule const& rule)
{
  if (!node) {
    return;
  }
  logd(
      "Analyzing constraint node type {} for pattern '{}' in rule '{}' at "
      "depth {}",
      ENUM_NAME(node->type),
      pattern.binding,
      rule.name,
      depth);

  // Get context from the pattern object directly
  SourcePosition const& pos = pattern.pos;
  std::string const& fact_type = pattern.fact_type;

  if (node->type == NodeType::LEAF) {
    auto& constraint = node->constraint;
    if (constraint.field_binding) {
      if (existing_symbols.count(*constraint.field_binding)
          || new_symbols.count(*constraint.field_binding))
      {
        analyzer.add_error(pos,
                           "In rule '" + rule.name
                               + "', duplicate inline binding '"
                               + *constraint.field_binding + "' is declared.");
      } else {
        logd("  -> Found new inline binding: '{}' for field '{}'",
                  *constraint.field_binding,
                  constraint.left_field);
        constraint.field_binding_id = analyzer.allocate_binding_id();
        new_symbols[*constraint.field_binding] = SymbolInfo {
            &pattern, depth, constraint.left_field, constraint.field_binding_id};
      }
    }
    ScalarType lhs_type;
    std::optional<ParsedField> lhs_shape;
    if (!fact_type.empty() && !constraint.left_field.empty()) {
      lhs_shape = analyzer.resolve_field_path(pattern, constraint.left_field, rule);
      if (!lhs_shape) {
        analyzer.add_error(pos, "In rule '" + rule.name + "', constraint field '" +
            constraint.left_field + "' not found on fact type '" + fact_type + "'.");
      } else {
        lhs_type = scalar_type(*lhs_shape);
      }
    }
    auto symbol_for = [&](std::string const& name) -> SymbolInfo const* {
      if (auto it = existing_symbols.find(name); it != existing_symbols.end())
        return &it->second;
      if (auto it = new_symbols.find(name); it != new_symbols.end())
        return &it->second;
      return nullptr;
    };
    auto validate_bound_path = [&](SymbolInfo const& info, std::string const& field,
                                   ScalarType* type = nullptr,
                                   std::optional<ParsedField>* resolved_shape = nullptr) {
      auto path = field;
      if (info.source_field_of_binding) {
        path = *info.source_field_of_binding;
        if (field != "this") path += "." + field;
      }
      auto shape = analyzer.resolve_field_path(*info.pattern, path, rule);
      if (!shape) {
        analyzer.add_error(pos, "In rule '" + rule.name + "', constraint field '" +
            path + "' not found on fact type '" + info.pattern->fact_type + "'.");
      } else {
        if (type) *type = scalar_type(*shape);
        if (resolved_shape) *resolved_shape = std::move(shape);
      }
      return path;
    };
    auto report_unbound = [&](std::string const& binding) {
      analyzer.add_error(pos, "In rule '" + rule.name +
          "', constraint uses undeclared binding '" + binding + "'.");
    };
    // Every operand refers to a declaration or the current candidate.
    // The full owner-relative path is resolved exactly once here.
    auto bind_reference = [&](std::string const& binding, std::string const& field,
                              ScalarType* type = nullptr,
                              std::optional<ParsedField>* shape = nullptr) -> std::optional<ScalarReference> {
      if (auto const* info = symbol_for(binding)) {
        return ScalarReference{binding, validate_bound_path(*info, field, type, shape),
            info->pattern == &pattern ? std::nullopt : std::optional<BindingId>{info->id}};
      }
      report_unbound(binding);
      return std::nullopt;
    };
    if (constraint.right_bound_field) {
      auto& ref = *constraint.right_bound_field;
      ScalarType rhs_type;
      std::optional<ParsedField> rhs_shape;
      if (auto resolved = bind_reference(ref.binding, ref.field, &rhs_type, &rhs_shape)) {
        ref = std::move(*resolved);
        validate_collection_predicate(constraint.op, lhs_shape, lhs_type,
                                      rhs_shape, rhs_type, analyzer, pos, rule);
      }
    }
    if (constraint.right_enum_member) {
      auto value = analyzer.resolve_enum_member(*constraint.right_enum_member, pos, rule);
      if (!value) return;
      constraint.right_literal = std::move(*value);
      constraint.right_enum_member.reset();
    }
    if (constraint.right_literal) {
      auto const& literal = *constraint.right_literal;
      if (validate_collection_predicate(constraint.op, lhs_shape, lhs_type,
                                        std::nullopt, scalar_type(literal), analyzer, pos, rule)) {
        if (constraint.op == CompareOp::HasFlag) {
          auto const* signed_mask = std::get_if<int64_t>(&literal);
          auto const* unsigned_mask = std::get_if<uint64_t>(&literal);
          if ((!signed_mask || *signed_mask <= 0) && (!unsigned_mask || *unsigned_mask == 0))
            analyzer.add_error(pos, "In rule '" + rule.name +
                "', has_flag requires a non-zero non-negative integer mask.");
        } else if (constraint.op == CompareOp::LengthIs) {
          if (auto const* length = std::get_if<int64_t>(&literal); length && *length < 0)
            analyzer.add_error(pos, "In rule '" + rule.name +
                "', lengthIs requires a non-negative length.");
        }
      }
    }
    if (constraint.unresolved_value_list) {
      std::vector<ConstraintValue> values;
      values.reserve(constraint.unresolved_value_list->size());
      for (auto const& item : *constraint.unresolved_value_list) {
        if (auto literal = std::get_if<ConstraintValue>(&item)) {
          values.push_back(*literal);
        } else {
          auto value = analyzer.resolve_enum_member(std::get<EnumMemberReference>(item), pos, rule);
          if (!value) return;
          values.emplace_back(std::move(*value));
        }
      }
      constraint.right_value_list = std::move(values);
      constraint.unresolved_value_list.reset();
    }
    if (constraint.right_value_list &&
        (constraint.op == CompareOp::In || constraint.op == CompareOp::NotIn)) {
      for (auto const& value : *constraint.right_value_list) {
        if (!validate_comparison(CompareOp::EQ, lhs_type, scalar_type(value), analyzer, pos, rule))
          break;
      }
    }
    if (constraint.temporal_constraint) {
      auto& temporal = *constraint.temporal_constraint;
      auto lhs = analyzer.resolve_field_path(pattern, temporal.lhs_field, rule);
      if (!lhs)
        analyzer.add_error(pos, "In rule '" + rule.name + "', temporal field '" +
            temporal.lhs_field + "' not found on fact type '" + fact_type + "'.");
      if (temporal.rhs.binding.empty() || temporal.rhs.field.empty()) {
        analyzer.add_error(pos, "In rule '" + rule.name +
            "', temporal constraint requires a bound field reference.");
      } else {
        ScalarType rhs_type;
        if (auto resolved = bind_reference(temporal.rhs.binding, temporal.rhs.field, &rhs_type)) {
          temporal.rhs = std::move(*resolved);
          if (lhs && (!temporal_kind(scalar_kind(*lhs)) || !temporal_kind(rhs_type.kind)))
            analyzer.add_error(pos, "In rule '" + rule.name + "', temporal operator '" +
                std::string(temporal_op_str(temporal.op)) + "' requires signed integer timestamps.");
        }
      }
    }
    if (constraint.right_arith_program) {
      if (!analyzer.resolve_expression_enums(*constraint.right_arith_program, pos, rule)) return;
      auto ast = constraint.right_arith_program->inspect_ast();
      std::vector<ScalarType> types(ast.variables->size());
      for (auto const& variable : *ast.variables) {
        auto& type = types[variable.ordinal];
        if (auto const* info = symbol_for(variable.binding)) {
          constraint.right_arith_program->bind_lhs_variable(variable.ordinal,
              ScalarReference{variable.binding, validate_bound_path(*info, variable.field, &type),
                  info->pattern == &pattern ? std::nullopt : std::optional<BindingId>{info->id}});
        } else if (variable.name == variable.binding && !variable.binding.empty()) {
          auto path = variable.binding.substr(1);
          if (auto shape = analyzer.resolve_field_path(pattern, path, rule)) {
            type = scalar_type(*shape);
            constraint.right_arith_program->bind_lhs_variable(variable.ordinal,
                ScalarReference{variable.binding, std::move(path), std::nullopt});
          } else {
            report_unbound(variable.binding);
          }
        } else {
          report_unbound(variable.binding);
        }
      }
      auto rhs_type = validate_scalar_expression(ast, types, analyzer, pos, rule);
      validate_collection_predicate(constraint.op, lhs_shape, lhs_type,
                                    std::nullopt, rhs_type, analyzer, pos, rule);
    }
  } else {
    for (auto const& child : node->children) {
      analyze_constraint_node_recursive(child.get(),
                                        pattern,
                                        depth,
                                        existing_symbols,
                                        new_symbols,
                                        analyzer,
                                        rule);
    }
  }
}

SemanticAnalyzer::SemanticAnalyzer(parser_state& st,
                                   std::string const& source_name)
    : state_(st)
    , source_name_(source_name)
{
}

void SemanticAnalyzer::build_schema()
{
  logd("Building schema from {} declarations. Current package: '{}'",
            state_.parsed_declarations.size(),
            state_.package_name);
  type_schemas_.clear();

  // Add built-in Number type schema for accumulate results
  // Number supports intValue, doubleValue, longValue, floatValue accessors
  number_schema_.type_name = "Number";
  number_schema_.fields = {{"intValue", FT_Long, {}}, {"longValue", FT_Long, {}},
                           {"doubleValue", FT_Double, {}}, {"floatValue", FT_Double, {}},
                           {"value", FT_Double, {}}, {"result", FT_Number, {}}};
  type_schemas_["Number"] = &number_schema_;

  for (auto& decl : state_.parsed_declarations) {
    if (!decl.source_package.empty()
        && decl.type_name.find('.') == std::string::npos)
    {
      decl.type_name = decl.source_package + "." + decl.type_name;
    }

    logd("  -> Schema for '{}': {} fields", decl.type_name, decl.fields.size());
    type_schemas_[decl.type_name] = &decl;
  }

  // Register enum types (enums have no fields, just symbolic values)
  for (auto& enum_decl : state_.parsed_enums) {
    if (!enum_decl.source_package.empty()
        && enum_decl.enum_name.find('.') == std::string::npos)
    {
      enum_decl.enum_name = enum_decl.source_package + "." + enum_decl.enum_name;
    }
    bool const imported = enum_decl.annotations.contains("schema_source");
    if (!imported) {
      auto const underlying = parse_field_type(enum_decl.underlying_type);
      if (underlying != FT_Int && underlying != FT_Long && underlying != FT_UInt64) {
        add_error(enum_decl.pos, "Enum '" + enum_decl.enum_name +
            "' requires an int, long or uint64 underlying type.");
      } else {
        enum_decl.underlying_type = underlying == FT_Int ? "int" :
            (underlying == FT_Long ? "long" : "uint64");
        auto const backing = parse_enum_backing_type(enum_decl.underlying_type).value();
        if (!enum_decl.values.empty() && !normalize_enum_numeric(
                static_cast<uint64_t>(enum_decl.values.size() - 1), backing)) {
          add_error(enum_decl.pos, "Enum '" + enum_decl.enum_name +
              "' has more members than its backing type can represent.");
        } else {
          for (std::size_t i = 0; i < enum_decl.values.size(); ++i) {
            enum_decl.values[i].value = underlying == FT_UInt64
                ? EnumNumericValue{static_cast<uint64_t>(i)}
                : EnumNumericValue{static_cast<int64_t>(i)};
          }
        }
      }
    }
    if (enum_decl.values.empty())
      add_error(enum_decl.pos, "Enum '" + enum_decl.enum_name + "' has no members.");
    std::unordered_set<std::string> member_names;
    for (auto const& member : enum_decl.values) {
      if (!member_names.insert(member.name).second)
        add_error(enum_decl.pos, "Duplicate enum member '" + member.name +
            "' in '" + enum_decl.enum_name + "'.");
    }
    logd("  -> Enum '{}': {} values", enum_decl.enum_name, enum_decl.values.size());
    if (!type_schemas_.emplace(enum_decl.enum_name, &enum_decl).second)
      add_error(enum_decl.pos, "Duplicate enum type '" + enum_decl.enum_name + "'.");
  }

  // Resolve named enum fields in the declaration's scope. The record schema
  // keeps the canonical name, including when the field is a container element.
  for (auto& decl : state_.parsed_declarations) {
    auto resolve_parameter = [&](auto const& self, TypeParameter& parameter) -> void {
      if (parameter.base_type == FT_Object && !parameter.custom_type.empty()) {
        auto name = resolve_type(parameter.custom_type, decl.source_package, decl.source_imports);
        auto schema = name ? type_schemas_.find(*name) : type_schemas_.end();
        if (schema != type_schemas_.end() && std::holds_alternative<ParsedEnum const*>(schema->second)) {
          parameter.base_type = FT_Enum;
          parameter.custom_type = std::move(*name);
        }
      }
      for (auto& argument : parameter.arguments) self(self, argument);
    };
    for (auto& field : decl.fields) {
      for (auto& parameter : field.type_params)
        resolve_parameter(resolve_parameter, parameter);
      if (field.type == FT_Object && field.type_params.size() == 1 &&
          field.type_params.front().base_type == FT_Enum)
        field.type = FT_Enum;
    }
  }
}

std::optional<std::string> SemanticAnalyzer::resolve_type(
    std::string const& type_name,
    std::string const& package_ctx,
    std::vector<std::string> const& imports_ctx)
{
  if (type_schemas_.count(type_name)) {
    return type_name;
  }

  // Built-in types that don't need declaration
  // Number is used for accumulate results (count, sum, etc.)
  if (type_name == "String" || type_name == "int" || type_name == "long"
      || type_name == "double" || type_name == "boolean"
      || type_name == "List" || type_name == "Number")
  {
    return type_name;
  }

  if (type_name.find('.') == std::string::npos) {
    // 1. Check against specific imports from the rule's file
    std::optional<std::string> match;
    for (auto const& import_path : imports_ctx) {
      if (import_path.ends_with("." + type_name)) {
        // This is a direct import, like `import com.example.model.Customer`
        // The import_path IS the FQN. We must check if it exists in our schema.
        if (type_schemas_.count(import_path)) {
          if (match && *match != import_path) return std::nullopt;
          match = import_path;
        }
      }
    }
    if (match) return match;

    // 2. Check relative to the current rule's package
    if (!package_ctx.empty()) {
      std::string fqn = package_ctx + "." + type_name;
      if (type_schemas_.count(fqn)) {
        return fqn;
      }
    }

    // 3. Check against wildcard imports
    for (auto const& import_path : imports_ctx) {
      if (import_path.ends_with(".*")) {
        std::string base_path = import_path.substr(0, import_path.length() - 1);
        std::string full_name = base_path + type_name;
        if (type_schemas_.count(full_name)) {
          if (match && *match != full_name) return std::nullopt;
          match = std::move(full_name);
        }
      }
    }
    if (match) return match;
  }
  return std::nullopt;  // It was a FQN but not found in the schema
}

std::optional<EnumValue> SemanticAnalyzer::resolve_enum_member(
    EnumMemberReference const& member, SourcePosition pos, ParsedRule const& context)
{
  if (member.line != 0) {
    pos.line = member.line;
    pos.column = member.column;
  }
  auto separator = member.name.rfind('.');
  if (separator == std::string::npos)
    throw std::logic_error("Enum reference must have a type qualifier");
  auto type = resolve_type(member.name.substr(0, separator),
                           context.source_package, context.source_imports);
  auto schema = type ? type_schemas_.find(*type) : type_schemas_.end();
  auto enumeration = schema == type_schemas_.end()
      ? nullptr : std::get_if<ParsedEnum const*>(&schema->second);
  if (!enumeration) {
    add_error(pos, "Unknown or ambiguous enum type in '" + member.name + "'.");
    return std::nullopt;
  }

  auto const& declaration = **enumeration;
  auto name = std::string_view(member.name).substr(separator + 1);
  auto found = std::find_if(declaration.values.begin(), declaration.values.end(),
      [&](ParsedEnumMember const& candidate) { return candidate.name == name; });
  if (found == declaration.values.end()) {
    add_error(pos, "Unknown enum member '" + member.name + "'.");
    return std::nullopt;
  }
  return EnumValue{declaration.enum_name, found->value, found->name};
}

bool SemanticAnalyzer::resolve_expression_enums(
    ExpressionDescriptor& expression, SourcePosition const& pos, ParsedRule const& context)
{
  return expression.resolve_enum_members([&](EnumMemberReference const& member) {
    return resolve_enum_member(member, pos, context);
  });
}

std::optional<ParsedField> SemanticAnalyzer::resolve_field_path(
    ParsedPattern const& pattern, std::string_view field, ParsedRule const& context)
{
  return resolve_field_path(pattern.fact_type, field, context, collect_element_type(pattern));
}

std::optional<ParsedField> SemanticAnalyzer::resolve_field_path(
    std::string const& type_name, std::string_view field, ParsedRule const& context,
    std::string_view collect_element)
{
  if (field == "this") return ParsedField{"this", FT_Long, {}};
  std::vector<PathSegment> segments;
  try {
    segments = parse_field_path(field);
  } catch (std::invalid_argument const&) {
    return std::nullopt;
  }
  if (segments.empty()) return std::nullopt;

  auto simple = [](FieldType type) { return ParsedField{{}, type, {}}; };
  auto from_parameter = [](TypeParameter&& parameter) {
    ParsedField result{{}, parameter.base_type, std::move(parameter.arguments)};
    if (!parameter.custom_type.empty())
      result.type_params.emplace_back(parameter.base_type, std::move(parameter.custom_type));
    return result;
  };
  auto record = [&](std::string const& name) {
    auto result = simple(FT_Object);
    result.type_params.emplace_back(FT_Object, name);
    return result;
  };

  auto shape = record(type_name);
  std::string owner_package = context.source_package;
  bool root = true;
  for (auto const& segment : segments) {
    if (segment.name.empty()) return std::nullopt;
    if (root && !collect_element.empty()) {
      if (segment.name != "result") return std::nullopt;
      shape = {"result", FT_List, {TypeParameter{FT_Object, std::string(collect_element)}}};
    } else if (shape.type == FT_Object && !shape.type_params.empty()) {
      auto const& name = shape.type_params[0].custom_type;
      if (name == "Object" || name == "object") {
        shape = simple(FT_Unknown);
      } else {
        auto type = resolve_type(name, owner_package, context.source_imports);
        if (!type) return std::nullopt;
        auto schema = type_schemas_.find(*type);
        if (schema == type_schemas_.end()) {
          // Existing built-in aggregate/container fact wrappers have no
          // declaration. Their runtime value fields are checked by DSL.6.
          if (root) shape = simple(FT_Unknown);
          else return std::nullopt;
        } else {
          auto record_schema = std::get_if<ParsedDeclaration const*>(&schema->second);
          if (!record_schema) return std::nullopt;
          auto const& decl = **record_schema;
          auto found = std::find_if(decl.fields.begin(), decl.fields.end(),
              [&](ParsedField const& candidate) { return candidate.name == segment.name; });
          if (found == decl.fields.end()) return std::nullopt;
          shape = *found;
          owner_package = decl.source_package;
          if (owner_package.empty()) {
            auto dot = decl.type_name.rfind('.');
            if (dot != std::string::npos) owner_package = decl.type_name.substr(0, dot);
          }
        }
      }
    } else if (shape.type == FT_Map || shape.type == FT_List ||
               shape.type == FT_Set || shape.type == FT_String) {
      if (segment.name == "size" || segment.name == "isEmpty") {
        // Both pseudo-fields currently produce an integer at runtime.
        shape = simple(FT_Long);
      } else if (shape.type == FT_Map) {
        if (shape.type_params.empty()) shape = simple(FT_Unknown);
        else {
          if (shape.type_params.size() != 2 ||
              shape.type_params[0].base_type != FT_String)
            return std::nullopt;
          shape = from_parameter(std::move(shape.type_params[1]));
        }
      } else {
        return std::nullopt;
      }
    } else if (shape.type == FT_Object || shape.type == FT_Unknown) {
      shape = simple(FT_Unknown); // Explicit dynamic Object.
    } else {
      return std::nullopt;
    }

    for (auto const& index : segment.indices) {
      if (!index.valid) return std::nullopt;
      switch (shape.type) {
        case FT_List:
          if (!index.is_integer) return std::nullopt;
          if (shape.type_params.empty()) shape = simple(FT_Unknown);
          else shape = from_parameter(std::move(shape.type_params.front()));
          break;
        case FT_Map:
          if (shape.type_params.empty()) {
            shape = simple(FT_Unknown);
          } else {
            if (shape.type_params.size() != 2) return std::nullopt;
            auto key = shape.type_params[0].base_type;
            if (index.is_integer ? (key != FT_Int && key != FT_Long && key != FT_UInt64)
                                 : key != FT_String)
              return std::nullopt;
            shape = from_parameter(std::move(shape.type_params[1]));
          }
          break;
        case FT_String:
          if (!index.is_integer) return std::nullopt;
          break;
        case FT_Object:
          if (!shape.type_params.empty()) return std::nullopt;
          shape = simple(FT_Unknown);
          break;
        case FT_Unknown: break;
        default: return std::nullopt;
      }
    }
    root = false;
  }
  // Canonicalize named leaf parameters for cross-branch comparisons.
  auto canonicalize = [&](auto const& self, TypeParameter& parameter) -> void {
    if (!parameter.custom_type.empty()) {
      if (auto type = resolve_type(parameter.custom_type, owner_package, context.source_imports))
        parameter.custom_type = std::move(*type);
    }
    for (auto& argument : parameter.arguments) self(self, argument);
  };
  for (auto& parameter : shape.type_params) canonicalize(canonicalize, parameter);
  return shape;
}

void SemanticAnalyzer::analyze_rule(ParsedRule& rule)
{
  logd("Analyzing rule: {}", rule.name);
  // Compute the common readable scope and all occupied names once.
  // A CALL result cannot shadow a name in any branch, even a noncommon one.
  std::map<std::string, BindingShape> common_shapes;
  std::unordered_set<std::string> incompatible;
  std::unordered_set<std::string> occupied_bindings;
  std::vector<std::map<std::string, BindingId>> branch_declarations;
  branch_declarations.reserve(rule.condition_groups.size());
  bool first = true;
  for (auto& group : rule.condition_groups) {
    SymbolTable symbols;
    int depth = 0;
    analyze_pattern_list(group, symbols, depth, rule);
    auto& declarations = branch_declarations.emplace_back();
    for (auto const& entry : symbols) {
      auto const& name = entry.first;
      if (!name.empty() && name.front() == '$') {
        occupied_bindings.insert(name);
        declarations.emplace(name, entry.second.id);
        auto shape = binding_shape(entry.second, *this, rule);
        if (first) common_shapes.emplace(name, std::move(shape));
        else if (auto it = common_shapes.find(name); it != common_shapes.end() &&
                 !compatible_binding(it->second, shape))
          incompatible.insert(name);
      }
    }
    if (!first)
      std::erase_if(common_shapes, [&](auto const& entry) { return !symbols.contains(entry.first); });
    first = false;
  }
  RhsBindingScope common_bindings;
  bool scope_valid = true;
  for (auto const& [name, shape] : common_shapes) {
    if (incompatible.contains(name)) {
      add_error(rule.pos, "In rule '" + rule.name +
          "', incompatible binding '" + name + "' across OR branches.");
      scope_valid = false;
      continue;
    }
    common_bindings.emplace(name, shape.kind);
  }
  // Do not attempt to validate actions against a contradictory branch scope.
  if (!scope_valid) return;
  auto const errors_before = errors_.size();
  analyze_rhs(rule, common_bindings, occupied_bindings);
  if (errors_.size() != errors_before) return;

  rule.rhs_binding_projections.clear();
  rule.rhs_binding_projections.reserve(branch_declarations.size());
  for (auto const& declarations : branch_declarations) {
    auto& projection = rule.rhs_binding_projections.emplace_back();
    projection.reserve(rule.rhs_binding_names.size());
    for (auto const& name : rule.rhs_binding_names)
      projection.push_back(declarations.at(name));
  }

  // RHS operands have already been resolved by BindingId. Validate paths
  // against their common declared binding shape, not a physical branch slot.
  auto check_match_path = [&](CompiledAction const& action, BindingAddress address,
                              std::string const& field, bool bare_fact_identity = false,
                              std::optional<ParsedField>* resolved_shape = nullptr) -> ScalarType {
    if (address.source != BindingSource::Match) return {};
    auto const& name = rule.rhs_binding_names.at(address.id);
    auto const& shape = common_shapes.at(name);
    if (field.empty() || field == "this") {
      // Bare match facts yield IDs; explicit .this yields nil, as in RHS reads.
      if (shape.kind == BindingKind::Field) {
        if (resolved_shape) *resolved_shape = shape.field;
        return shape.field ? scalar_type(*shape.field) : ScalarType{};
      }
      return {bare_fact_identity ? ScalarKind::Numeric : ScalarKind::Nil, {}};
    }
    auto path = field;
    if (shape.kind == BindingKind::Field)
      path = shape.field_path + "." + field;
    auto leaf = resolve_field_path(shape.owner_type, path, rule, shape.collect_element);
    if (!leaf) {
      add_error({rule.pos.source, action.source_line, action.source_column},
          "In rule '" + rule.name + "', RHS field '" + path +
          "' not found on fact type '" + shape.owner_type + "'.");
      return {};
    }
    auto type = scalar_type(*leaf);
    if (resolved_shape) *resolved_shape = std::move(leaf);
    return type;
  };
  auto check_expression = [&](CompiledAction const& action,
                              std::shared_ptr<ExpressionDescriptor> const& program) -> ScalarType {
    SourcePosition pos{rule.pos.source, action.source_line, action.source_column};
    if (!program || !resolve_expression_enums(*program, pos, rule)) return {};
    auto ast = program->inspect_ast();
    std::vector<ScalarType> types(ast.variables->size());
    for (auto const& access : *ast.variables)
      types[access.ordinal] = check_match_path(action, access.rhs_address, access.field,
                                               access.name == access.binding);
    return validate_scalar_expression(ast, types, *this, pos, rule);
  };
  auto check_assignment = [&](CompiledAction const& action, FieldAssignment& value,
                               std::optional<ParsedField>* resolved_shape = nullptr) -> ScalarType {
    if (value.enum_member) {
      auto literal = resolve_enum_member(*value.enum_member,
          {rule.pos.source, action.source_line, action.source_column}, rule);
      if (!literal) return {};
      value.precomputed_literal = std::move(*literal);
      value.has_precomputed_literal = true;
      value.enum_member.reset();
    }
    if (value.type == RhsValueType::VAR_REF)
      return check_match_path(action, value.ref_address, value.ref_field,
                              value.var_ref == value.ref_binding, resolved_shape);
    if (value.has_precomputed_literal)
      return scalar_type(value.precomputed_literal);
    return check_expression(action, value.numeric_expr);
  };
  auto check_actions = [&](auto const& self, std::vector<CompiledAction>& actions) -> void {
    for (auto& action : actions) {
      std::optional<std::string> target_type;
      if (action.type == RhsActionType::INSERT || action.type == RhsActionType::INSERT_LOGICAL) {
        target_type = action.target_type;
      } else if (action.type == RhsActionType::UPDATE &&
                 action.target_address.source == BindingSource::Match) {
        target_type = common_shapes.at(rule.rhs_binding_names.at(action.target_address.id)).owner_type;
      }
      SourcePosition pos{rule.pos.source, action.source_line, action.source_column};
      for (auto& value : action.assignments) {
        std::optional<ParsedField> source_shape;
        auto type = check_assignment(action, value, &source_shape);
        if (!target_type) continue;
        auto target = resolve_field_path(*target_type, value.field_name, rule);
        if (!target) {
          add_error(pos, "In rule '" + rule.name + "', RHS assignment field '" +
              value.field_name + "' not found on fact type '" + *target_type + "'.");
        } else if (!compatible_rhs_assignment(*target, type, source_shape)) {
          add_error(pos, "In rule '" + rule.name + "', RHS assignment has incompatible type for field '" +
              value.field_name + "' on fact type '" + *target_type + "'.");
        }
      }
      for (auto& value : action.script_arguments) check_assignment(action, value);
      check_expression(action, action.condition);
      self(self, action.then_actions);
      self(self, action.else_actions);
    }
  };
  check_actions(check_actions, rule.compiled_actions);
  if (errors_.size() != errors_before) return;

  try {
    if (state_.script_catalog) state_.script_catalog->bind(rule.compiled_actions);
    else {
      auto reject_calls = [&](auto const& self, std::vector<CompiledAction> const& actions) -> void {
        for (auto const& action : actions) {
          if (action.type == RhsActionType::CALL) throw std::runtime_error("CALL requires a Program script binding");
          self(self, action.then_actions);
          self(self, action.else_actions);
        }
      };
      reject_calls(reject_calls, rule.compiled_actions);
    }
  } catch (std::exception const& e) { add_error(rule.pos, e.what()); }
}

void SemanticAnalyzer::prepare_query_fields(ParsedQuery& query) {
  auto resolve_nested = [&](auto const& self, TypeParameter& type, SourcePosition const& pos) -> bool {
    if (type.base_type == FT_Object && !type.custom_type.empty()) {
      auto resolved = resolve_type(type.custom_type, query.source_package, query.source_imports);
      if (!resolved) {
        add_error(pos, "Unknown query type '" + type.custom_type + "'.");
        return false;
      }
      type.custom_type = std::move(*resolved);
      auto schema = type_schemas_.find(type.custom_type);
      if (schema == type_schemas_.end()) {
        add_error(pos, "Unsupported query type '" + type.custom_type + "'.");
        return false;
      }
      if (std::holds_alternative<ParsedEnum const*>(schema->second)) {
        type.base_type = FT_Enum;
      }
    }
    for (auto& argument : type.arguments) {
      if (!self(self, argument, pos)) return false;
    }
    return true;
  };

  auto prepare = [&](ParsedQueryField& field, std::string_view role, std::size_t index) {
    if (!resolve_nested(resolve_nested, field.type, field.pos)) return;
    auto& pattern = field.projection;
    pattern.pos = field.pos;
    pattern.binding = field.name;
    auto const& type = field.type;
    if (type.base_type == FT_Object && !type.custom_type.empty()) {
      pattern.fact_type = type.custom_type;
      return;
    }
    field.scalar = ParsedField{"value", type.base_type, type.arguments};
    if (type.base_type == FT_Enum) field.scalar->type_params.push_back(type);
    pattern.binding_field = "value";
    pattern.fact_type = "$query." + query.name + "." + std::string(role) + "." + std::to_string(index);
    auto& schema = query_scalar_schemas_[pattern.fact_type];
    schema.type_name = pattern.fact_type;
    schema.fields.push_back(*field.scalar);
    type_schemas_.emplace(pattern.fact_type, &schema);
  };
  for (std::size_t i = 0; i < query.parameters.size(); ++i) {
    prepare(query.parameters[i], "input", i);
    query.patterns[i] = query.parameters[i].projection;
  }
  for (std::size_t i = 0; i < query.returns.size(); ++i) prepare(query.returns[i], "return", i);
}

void SemanticAnalyzer::analyze_query(ParsedQuery& query)
{
  logd("Analyzing query: {}", query.name);

  for (auto& pattern : query.patterns) {
    if (!pattern.fact_type.empty()) {
      if (auto resolved_type = resolve_type(
              pattern.fact_type, query.source_package, query.source_imports))
      {
        pattern.fact_type = *resolved_type;
      } else {
        add_error(pattern.pos,
                  "In query '" + query.name
                      + "', pattern uses undeclared or unresolvable fact type '"
                      + pattern.fact_type + "'.");
      }
    }
  }

  SymbolTable symbols;
  int depth = 0;
  ParsedRule dummy_context;
  dummy_context.name = "query \"" + query.name + "\"";
  dummy_context.pos = query.pos;
  dummy_context.source_package = query.source_package;
  dummy_context.source_imports = query.source_imports;
  analyze_pattern_list(query.patterns, symbols, depth, dummy_context);

  std::set<std::string> used;
  for (auto& output : query.returns) {
    if (!used.insert(output.name).second) {
      add_error(output.pos, "Duplicate query return '" + output.name + "'.");
      continue;
    }
    auto found = symbols.find(output.name);
    if (found == symbols.end()) {
      add_error(output.pos, "Unbound query return '" + output.name + "'.");
      continue;
    }

    auto const& symbol = found->second;
    output.id = symbol.id;
    if (symbol.source_field_of_binding) {
      output.source_field = *symbol.source_field_of_binding;
    } else if (std::holds_alternative<ParsedAccumulate>(symbol.pattern->source)) {
      output.source_field = "result";
    }

    if (output.scalar) {
      auto actual = output.source_field.empty() ? std::nullopt :
          resolve_field_path(*symbol.pattern, output.source_field, dummy_context);
      if (!actual || !compatible_query_value(*output.scalar, scalar_type(*actual), actual)) {
        add_error(output.pos, "Incompatible query return type for '" + output.name + "'.");
      }
    } else if (binding_shape(symbol, *this, dummy_context).kind != BindingKind::Fact ||
               symbol.pattern->fact_type != output.projection.fact_type) {
      add_error(output.pos, "Incompatible fact return type for '" + output.name + "'.");
    }
  }
}

void SemanticAnalyzer::analyze_pattern_list(
    std::vector<ParsedPattern>& patterns,
    SymbolTable& symbols,
    int& depth,
    ParsedRule const& rule)
{
  for (auto& pattern : patterns) {
    // A pattern adds a fact to the token if it's:
    // - A standard pattern with no source (monostate)
    // - A standard pattern with entry-point source (std::string)
    // - A pattern with accumulate source
    // - A pattern with unnest source
    bool adds_fact_to_token = pattern_adds_fact_to_token(pattern);

    if (adds_fact_to_token && !pattern.binding.empty()) {
      if (symbols.count(pattern.binding)) {
        add_error(pattern.pos,
                  "In rule '" + rule.name + "', duplicate binding '"
                      + pattern.binding + "' is declared.");
      } else {
        logd(
            "  -> Found new binding '{}' at depth {}", pattern.binding, depth);
        pattern.binding_id = allocate_binding_id();
        std::optional<std::string> field;
        if (!pattern.binding_field.empty()) field = pattern.binding_field;
        symbols[pattern.binding] = SymbolInfo {&pattern, depth, std::move(field), pattern.binding_id};
      }
    } else if (!pattern.binding.empty()
               && !std::holds_alternative<ParsedQueryCall>(pattern.source)) {
      add_error(pattern.pos,
                "In rule '" + rule.name
                    + "', pattern binding is only supported for fact-producing patterns.");
    }
    analyze_pattern(pattern, symbols, rule, pattern.pos, depth);
    if (auto* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
      query_call->projections.clear();
      if (auto const* query = find_query_by_name(state_.parsed_queries, query_call->query_name)) {
        if (query->returns.size() != query_call->output_names.size()) {
          add_error(pattern.pos, "Query call '" + query_call->query_name + "' has the wrong return arity.");
        } else {
          for (std::size_t index = 0; index < query->returns.size(); ++index) {
            auto const& output = query->returns[index];
            auto const& name = query_call->output_names[index];
            if (symbols.contains(name)) {
              add_error(pattern.pos, "Query call projects duplicate binding '" + name + "'.");
              continue;
            }
            auto id = allocate_binding_id();
            auto const& carrier = output.projection;
            query_call->projections.push_back({id, name, carrier.fact_type, output.name, carrier.binding_field});
            std::optional<std::string> field;
            if (output.scalar) field = carrier.binding_field;
            symbols[name] = SymbolInfo{&carrier, depth++, std::move(field), id};
          }
        }
      }
    }
    if (adds_fact_to_token) {
      depth++;
    }
  }
}

void SemanticAnalyzer::analyze_pattern(ParsedPattern& pattern,
                                       SymbolTable& symbols,
                                       ParsedRule const& rule,
                                       SourcePosition const& pattern_pos,
                                       int depth)
{
  logd("Analyzing pattern in rule '{}': type={}, fact_type={}, binding={}",
            rule.name,
            ENUM_NAME(pattern.type),
            pattern.fact_type,
            pattern.binding);
  if (pattern.type == PatternType::NOT || pattern.type == PatternType::EXISTS) {
    SymbolTable nested_symbols = symbols;
    if (!pattern.nested_patterns.empty()) {
      int nested_depth = 0;
      logd("  -> Analyzing nested patterns for NOT/EXISTS");
      analyze_pattern_list(
          pattern.nested_patterns, nested_symbols, nested_depth, rule);
    }
    return;
  }

  if (!pattern.fact_type.empty()) {
    if (auto resolved_type_opt = resolve_type(
            pattern.fact_type, rule.source_package, rule.source_imports))
    {
      pattern.fact_type = *resolved_type_opt;
    } else {
      add_error(pattern_pos,
                "In rule '" + rule.name
                    + "', pattern uses undeclared or unresolvable fact type '"
                    + pattern.fact_type + "'.");
    }
  }

  std::visit(
      [&](auto&& arg)
      {
        using T = std::decay_t<decltype(arg)>;

        if constexpr (std::is_same_v<T, ParsedAccumulate>) {
          logd("  -> Analyzing 'accumulate' source pattern");
          if (!arg.source_pattern) {
            return;
          }

          // Resolve the source pattern's fact type
          if (!arg.source_pattern->fact_type.empty()) {
            if (auto resolved = resolve_type(arg.source_pattern->fact_type,
                                             rule.source_package,
                                             rule.source_imports)) {
              arg.source_pattern->fact_type = *resolved;
            }
          }

          if (arg.max_groups) {
            auto const& source = *arg.source_pattern;
            auto const result = resolve_field_path(pattern, "result", rule);
            if (rule.condition_groups.size() != 1 || rule.condition_groups.front().size() != 1 ||
                &rule.condition_groups.front().front() != &pattern || pattern.window_info || !source.window_info ||
                !std::holds_alternative<std::string>(source.source) ||
                source.fact_type == pattern.fact_type || !result || result->type != FT_Double) {
              add_error(pattern_pos, "group_by requires a single root window over an entry point and a separate result type with result: double.");
              return;
            }
            for (auto const& key : arg.group_fields) {
              auto const input = resolve_field_path(source, key, rule);
              auto const output = resolve_field_path(pattern, key, rule);
              if (!input || input->type != FT_String || !output || output->type != FT_String) {
                add_error(pattern_pos, "group_by field '" + key + "' must be String on source and result.");
                return;
              }
            }
          }

          if (!arg.collect_element_type.empty()) {
            auto element = resolve_type(arg.collect_element_type, rule.source_package, rule.source_imports);
            auto schema = element ? type_schemas_.find(*element) : type_schemas_.end();
            if (!element || *element != arg.source_pattern->fact_type ||
                parse_field_type(*element) != FT_Unknown || schema == type_schemas_.end() ||
                !std::holds_alternative<ParsedDeclaration const*>(schema->second)) {
              add_error(pattern_pos, "collect source type '" + arg.source_pattern->fact_type +
                  "' must match the declared List element type '" + arg.collect_element_type + "'.");
              return;
            }
            arg.collect_element_type = std::move(*element);
          }

          SymbolTable source_symbols = symbols;
          if (!arg.source_pattern->binding.empty()) {
            arg.source_pattern->binding_id = allocate_binding_id();
            source_symbols[arg.source_pattern->binding] =
                SymbolInfo {arg.source_pattern.get(), 0, std::nullopt,
                            arg.source_pattern->binding_id};
          }

          SymbolTable source_new_symbols;
          if (arg.source_pattern->constraint_root) {
            analyze_constraint_node_recursive(
                arg.source_pattern->constraint_root.get(),
                *arg.source_pattern,
                0,
                source_symbols,
                source_new_symbols,
                *this,
                rule);
          }
          SymbolTable combined_source_scope = source_symbols;
          combined_source_scope.insert(source_new_symbols.begin(),
                                       source_new_symbols.end());

          if (!arg.argument) return;

          // Bind the argument's real AST references to the candidate or an
          // enclosing token. Source-local names never escape the aggregate.
          auto resolve_reference = [&](std::string const& binding,
                                       std::string const& field,
                                       ScalarType* type_out = nullptr)
              -> std::optional<ScalarReference> {
            std::string resolved_field = field;
            std::string type = arg.source_pattern->fact_type;
            std::optional<BindingId> declaration;
            if (!binding.empty()) {
              auto symbol = combined_source_scope.find(binding);
              if (symbol == combined_source_scope.end()) {
                add_error(pattern_pos, "In rule '" + rule.name +
                    "', accumulate uses undeclared binding '" + binding + "'.");
                return std::nullopt;
              }
              auto const& info = symbol->second;
              if (info.pattern != arg.source_pattern.get()) declaration = info.id;
              type = info.pattern->fact_type;
              if (info.source_field_of_binding) {
                resolved_field = *info.source_field_of_binding;
                if (field != "this") resolved_field += "." + field;
              }
            }
            auto shape = resolve_field_path(type, resolved_field, rule);
            if (!shape) {
               add_error(pattern_pos, "In rule '" + rule.name +
                   "', accumulate field '" + resolved_field + "' not found on type '" + type + "'.");
               return std::nullopt;
            }
            if (type_out) *type_out = scalar_type(*shape);
            return ScalarReference{binding, std::move(resolved_field), declaration};
          };

          auto require_number = [&](ScalarKind kind) {
            if (kind != ScalarKind::Unknown && kind != ScalarKind::Numeric &&
                kind != ScalarKind::SignedInteger && kind != ScalarKind::Floating &&
                kind != ScalarKind::Nil) {
              add_error(pattern_pos, "In rule '" + rule.name + "', aggregate '" + arg.function +
                  "' requires a signed integer or floating-point argument.");
            }
          };
          if (auto* reference = std::get_if<ScalarReference>(&*arg.argument)) {
            ScalarType type;
            if (auto resolved = resolve_reference(reference->binding, reference->field, &type)) {
              *reference = std::move(*resolved);
              require_number(type.kind);
            }
          } else if (auto const* program = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&*arg.argument)) {
            auto ast = (*program)->inspect_ast();
            std::vector<ScalarType> types(ast.variables->size());
            for (auto const& variable : *ast.variables)
              if (auto resolved = resolve_reference(variable.binding, variable.field, &types[variable.ordinal]))
                (*program)->bind_lhs_variable(variable.ordinal, std::move(*resolved));
            require_number(validate_scalar_expression(ast, types, *this, pattern_pos, rule).kind);
          } else {
            require_number(scalar_kind(std::get<ConstraintValue>(*arg.argument)));
          }
        }

        if constexpr (std::is_same_v<T, ParsedUnnest>) {
          auto source = symbols.find(arg.source_binding);
          if (source == symbols.end() || source->second.pattern == &pattern) {
            add_error(pattern_pos, "In rule '" + rule.name +
                "', unnest uses undeclared preceding binding '" + arg.source_binding + "'.");
            return;
          }
          auto const& info = source->second;
          auto path = arg.source_field;
          if (info.source_field_of_binding) {
            path = *info.source_field_of_binding;
            if (arg.source_field != "this") path += "." + arg.source_field;
          }
          auto leaf = resolve_field_path(*info.pattern, path, rule);
          if (!leaf) {
            add_error(pattern_pos, "In rule '" + rule.name + "', unnest field '" +
                path + "' not found on fact type '" + info.pattern->fact_type + "'.");
            return;
          }
          if (leaf->type != FT_List && leaf->type != FT_Unknown) {
            add_error(pattern_pos, "In rule '" + rule.name + "', unnest requires a list field.");
            return;
          }
          arg.source_id = info.id;
          arg.source_field = std::move(path);
        }

        if constexpr (std::is_same_v<T, ParsedQueryCall>) {
          if (!pattern.binding.empty()) {
            add_error(pattern_pos,
                      "In rule '" + rule.name
                          + "', query call row binding is not supported; use the query result pattern bindings.");
            return;
          }
          auto const* query = find_query_by_name(state_.parsed_queries, arg.query_name);
          if (query == nullptr) {
            add_error(pattern_pos,
                      "In rule '" + rule.name + "', query call references unknown query '"
                          + arg.query_name + "'.");
            return;
          }
          if (arg.inputs.size() != query->parameters.size()) {
            add_error(pattern_pos, "Query call '" + arg.query_name + "' expects " +
                std::to_string(query->parameters.size()) + " argument(s).");
            return;
          }
          arg.query_name = query->name;
          arg.fact_inputs.resize(arg.inputs.size());

          auto bind_reference = [&](ScalarReference& reference) -> std::optional<ParsedField> {
            auto found = symbols.find(reference.binding);
            if (found == symbols.end()) {
              add_error(pattern_pos, "Query argument uses undeclared binding '" + reference.binding + "'.");
              return std::nullopt;
            }
            auto const& info = found->second;
            if (info.source_field_of_binding) {
              auto path = *info.source_field_of_binding;
              if (reference.field != "this") path += "." + reference.field;
              reference.field = std::move(path);
            }
            reference.declaration_id = info.id;
            auto type = resolve_field_path(*info.pattern, reference.field, rule);
            if (!type) add_error(pattern_pos, "Invalid query argument path '" + reference.field + "'.");
            return type;
          };

          for (std::size_t i = 0; i < arg.inputs.size(); ++i) {
            auto& argument = arg.inputs[i];
            auto const& parameter = query->parameters[i];
            auto* reference = std::get_if<ScalarReference>(&argument);
            if (!parameter.scalar) {
              auto symbol = reference ? symbols.find(reference->binding) : symbols.end();
              if (symbol == symbols.end() || reference->field != "this" ||
                  binding_shape(symbol->second, *this, rule).kind != BindingKind::Fact ||
                  symbol->second.pattern->fact_type != parameter.projection.fact_type) {
                add_error(pattern_pos, "Query argument '" + parameter.name + "' requires a fact of type '" +
                    parameter.projection.fact_type + "'.");
              } else {
                arg.fact_inputs[i] = symbol->second.id;
              }
              continue;
            }

            ScalarType actual;
            std::optional<ParsedField> shape;
            if (reference) {
              shape = bind_reference(*reference);
              if (!shape) continue;
              actual = scalar_type(*shape);
            } else if (auto* expression = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&argument)) {
              if (!resolve_expression_enums(**expression, pattern_pos, rule)) continue;
              auto ast = (*expression)->inspect_ast();
              std::vector<ScalarType> types(ast.variables->size());
              for (auto const& variable : *ast.variables) {
                ScalarReference access{variable.binding, variable.field, std::nullopt};
                if (auto type = bind_reference(access)) {
                  types[variable.ordinal] = scalar_type(*type);
                  (*expression)->bind_lhs_variable(variable.ordinal, std::move(access));
                }
              }
              actual = validate_scalar_expression(ast, types, *this, pattern_pos, rule);
            } else {
              actual = scalar_type(std::get<ConstraintValue>(argument));
            }
            if (!compatible_query_value(*parameter.scalar, actual, shape)) {
              add_error(pattern_pos, "Incompatible query argument type for '" + parameter.name + "'.");
            }
          }
        }

      },
      pattern.source);

  if (pattern.constraint_root) {
    SymbolTable newly_declared_in_this_pattern;
    analyze_constraint_node_recursive(pattern.constraint_root.get(),
                                      pattern,
                                      depth,
                                      symbols,
                                      newly_declared_in_this_pattern,
                                      *this,
                                      rule);
    symbols.insert(newly_declared_in_this_pattern.begin(),
                   newly_declared_in_this_pattern.end());
  }
  if (pattern.eval) {
    // The syntax tree distinguishes real references from quoted literal text.
    std::set<std::string> unbound;
    auto bind_eval_reference = [&](std::string const& binding, std::string const& field,
                                    ScalarType* type = nullptr)
        -> std::optional<ScalarReference> {
      auto symbol = symbols.find(binding);
      if (symbol == symbols.end()) {
        unbound.insert(binding);
        return std::nullopt;
      }
      auto const& info = symbol->second;
      auto path = field;
      if (info.source_field_of_binding) {
        path = *info.source_field_of_binding;
        if (field != "this") path += "." + field;
      }
      auto shape = resolve_field_path(*info.pattern, path, rule);
      if (!shape) {
        add_error(pattern.pos, "In " + rule.name + ", eval field '" + path +
            "' not found on fact type '" + info.pattern->fact_type + "'.");
        return std::nullopt;
      }
      if (type) *type = scalar_type(*shape);
      return ScalarReference{binding, std::move(path), info.id};
    };
    auto bind_expression = [&](ExpressionDescriptor& program) {
      if (!resolve_expression_enums(program, pattern.pos, rule)) return;
      auto ast = program.inspect_ast();
      std::vector<ScalarType> types(ast.variables->size());
      for (auto const& variable : *ast.variables)
        if (auto resolved = bind_eval_reference(variable.binding, variable.field, &types[variable.ordinal]))
          program.bind_lhs_variable(variable.ordinal, std::move(*resolved));
      validate_scalar_expression(ast, types, *this, pattern.pos, rule);
    };
    auto& body = pattern.eval->body;
    if (auto const* program = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&body)) {
      bind_expression(**program);
    } else {
      for (auto& argument : std::get<NativeEvalCall>(body).arguments) {
        if (auto* reference = std::get_if<ScalarReference>(&argument)) {
          if (auto resolved = bind_eval_reference(reference->binding, reference->field))
            *reference = std::move(*resolved);
        } else if (auto const* expression = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&argument))
          bind_expression(**expression);
      }
    }
    for (auto const& binding : unbound) {
      add_error(pattern.pos, "In " + rule.name +
          ", eval() uses undeclared variable '" + binding + "'.");
    }
  }
}

void SemanticAnalyzer::analyze_rhs(ParsedRule& rule,
                                   RhsBindingScope const& bindings,
                                   std::unordered_set<std::string> const& occupied_bindings)
{
  if (rule.compiled_actions.empty()) return;

  if (auto error = rulesforge::RhsParser::bind_actions(rule.compiled_actions, bindings, occupied_bindings, rule.rhs_binding_names)) {
    add_error({rule.pos.source, error->line, error->column},
              "In rule '" + rule.name + "', " + error->message);
    return;
  }

  // Recursively resolve type names in all INSERT / INSERT_LOGICAL actions (including nested control flow)
  auto resolve_inserts = [&](auto const& self, std::vector<CompiledAction>& actions) -> bool {
    for (auto& action : actions) {
      if (action.type == RhsActionType::INSERT || action.type == RhsActionType::INSERT_LOGICAL) {
        if (auto resolved = resolve_type(action.target_type, rule.source_package, rule.source_imports)) {
          action.target_type = *resolved;
        } else {
          add_error(rule.pos, "In rule '" + rule.name + "', INSERT uses undeclared type '" + action.target_type + "'");
          return false;
        }
      }
      if (!self(self, action.then_actions) || !self(self, action.else_actions)) {
        return false;
      }
    }
    return true;
  };
  if (!resolve_inserts(resolve_inserts, rule.compiled_actions)) {
    return;
  }

  logd("Native RHS analysis completed successfully for rule '{}' with {} actions",
       rule.name, rule.compiled_actions.size());
}

void SemanticAnalyzer::add_error(SourcePosition const& pos,
                                 std::string const& message)
{
  logd("Semantic Error Added: file={}, line={}, col={}, message='{}'",
           source_name_,
           pos.line,
           pos.column,
           message);
  errors_.push_back({.file_name = pos.source.empty() ? source_name_ : pos.source,
                     .line = pos.line,
                     .column = pos.column,
                     .message = message});
}

bool SemanticAnalyzer::build_and_analyze_declarations()
{
  logd("Semantic Analysis - Phase 1: Building schema...");
  errors_.clear();
  build_schema();
  // In the future, you could add validation for declarations here.
  logd("Semantic Analysis - Phase 1 finished. Found {} errors.",
            errors_.size());
  return errors_.empty();
}

bool SemanticAnalyzer::analyze_rules_and_queries()
{
  logd("Semantic Analysis - Phase 2: Analyzing rules and queries...");

  std::unordered_set<std::string> rule_names;
  rule_names.reserve(state_.parsed_rules.size());
  for (auto const& rule : state_.parsed_rules) {
    if (!rule_names.insert(rule.name).second) {
      add_error(rule.pos, "Duplicate rule name '" + rule.name + "'.");
    }
  }

  // Note: errors_ is NOT cleared here, to accumulate errors from both phases.
  std::set<std::string> query_names;
  for (auto& query : state_.parsed_queries) {
    if (!query_names.insert(query.name).second) add_error(query.pos, "Duplicate query name '" + query.name + "'.");
    prepare_query_fields(query);
  }
  if (!errors_.empty()) return false;

  auto const& queries = state_.parsed_queries;
  std::vector<std::size_t> dependencies(queries.size());
  std::vector<std::vector<std::size_t>> callers(queries.size());
  for (std::size_t i = 0; i < queries.size(); ++i) {
    auto add_dependency = [&](std::string const& name) {
      if (auto const* callee = find_query_by_name(queries, name)) {
        callers[callee - queries.data()].push_back(i);
        ++dependencies[i];
      }
    };
    for (auto const& pattern : queries[i].patterns) visit_query_calls(pattern, add_dependency);
  }
  std::vector<std::size_t> ready;
  for (std::size_t i = 0; i < queries.size(); ++i) {
    if (dependencies[i] == 0) ready.push_back(i);
  }
  for (std::size_t i = 0; i < ready.size(); ++i) {
    auto query = ready[i];
    analyze_query(state_.parsed_queries[query]);
    for (auto caller : callers[query]) {
      if (--dependencies[caller] == 0) ready.push_back(caller);
    }
  }
  for (std::size_t i = 0; i < dependencies.size(); ++i) {
    if (dependencies[i] != 0) {
      add_error(queries[i].pos, "Query '" + queries[i].name + "' depends on a recursive query.");
      return false;
    }
  }
  for (auto& rule : state_.parsed_rules) {
    analyze_rule(rule);
  }
  logd("Semantic Analysis - Phase 2 finished. Total errors: {}.",
            errors_.size());
  return errors_.empty();
}
