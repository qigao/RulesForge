#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"
#include "expression_descriptor.hpp"
#include "text/scalar_text.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <regex>
#include <sstream>
#include <span>
#include <stdexcept>
#include <utility>

using namespace rulesforge;

#include "rete/detail/evaluation.hpp"
#include "diagnostics/rete_counters.hpp"

namespace rulesforge::rete_detail {

bool changed_fields_contains(rulesforge::ModifiedFieldsHint const* changed_fields,
                             std::string_view field) {
    if (!changed_fields) return true;
    return changed_fields->contains(field);
}


std::optional<RuntimeNumeric> comparison_numeric(ConstraintValue const& value) {
    if (auto const* i = std::get_if<int64_t>(&value)) {
        return *i;
    }
    if (auto const* u = std::get_if<uint64_t>(&value)) {
        return *u;
    }
    if (auto const* d = std::get_if<double>(&value)) {
        return *d;
    }
    if (auto const* duration = std::get_if<DurationValue>(&value)) {
        return duration->milliseconds;
    }
    if (auto const* enumeration = std::get_if<EnumValue>(&value)) {
        return std::visit([](auto numeric) -> RuntimeNumeric { return numeric; }, enumeration->value);
    }
    return std::nullopt;
}

std::optional<double> numeric_value(ConstraintValue const& value) {
    auto numeric = comparison_numeric(value);
    if (!numeric) return std::nullopt;
    return std::visit([](auto number) { return static_cast<double>(number); }, *numeric);
}

int compare_numeric(RuntimeNumeric const& lhs, RuntimeNumeric const& rhs) {
    if (auto const* lhs_double = std::get_if<double>(&lhs)) {
        double const rhs_double = std::visit([](auto value) { return static_cast<double>(value); }, rhs);
        return *lhs_double < rhs_double ? -1 : (*lhs_double > rhs_double ? 1 : 0);
    }
    if (auto const* rhs_double = std::get_if<double>(&rhs)) {
        double const lhs_double = std::visit([](auto value) { return static_cast<double>(value); }, lhs);
        return lhs_double < *rhs_double ? -1 : (lhs_double > *rhs_double ? 1 : 0);
    }
    if (auto const* lhs_signed = std::get_if<int64_t>(&lhs)) {
        if (auto const* rhs_signed = std::get_if<int64_t>(&rhs)) {
            return *lhs_signed < *rhs_signed ? -1 : (*lhs_signed > *rhs_signed ? 1 : 0);
        }
        if (*lhs_signed < 0) return -1;
        auto const lhs_unsigned = static_cast<uint64_t>(*lhs_signed);
        auto const rhs_unsigned = std::get<uint64_t>(rhs);
        return lhs_unsigned < rhs_unsigned ? -1 : (lhs_unsigned > rhs_unsigned ? 1 : 0);
    }
    auto const lhs_unsigned = std::get<uint64_t>(lhs);
    if (auto const* rhs_signed = std::get_if<int64_t>(&rhs)) {
        if (*rhs_signed < 0) return 1;
        auto const rhs_unsigned = static_cast<uint64_t>(*rhs_signed);
        return lhs_unsigned < rhs_unsigned ? -1 : (lhs_unsigned > rhs_unsigned ? 1 : 0);
    }
    auto const rhs_unsigned = std::get<uint64_t>(rhs);
    return lhs_unsigned < rhs_unsigned ? -1 : (lhs_unsigned > rhs_unsigned ? 1 : 0);
}

bool evaluate_ordered_compare(CompareOp op, int comparison) {
    switch (op) {
        case CompareOp::EQ: return comparison == 0;
        case CompareOp::NE: return comparison != 0;
        case CompareOp::GT: return comparison > 0;
        case CompareOp::LT: return comparison < 0;
        case CompareOp::GE: return comparison >= 0;
        case CompareOp::LE: return comparison <= 0;
        default: return false;
    }
}

std::optional<uint64_t> bit_mask_value(ConstraintValue const& value) {
    if (auto const* unsigned_value = std::get_if<uint64_t>(&value)) {
        return *unsigned_value;
    }
    if (auto const* signed_value = std::get_if<int64_t>(&value); signed_value && *signed_value >= 0) {
        return static_cast<uint64_t>(*signed_value);
    }
    return std::nullopt;
}

bool evaluate_compare(CompareOp op, ConstraintValue const& lhs, ConstraintValue const& rhs) {
    if (op == CompareOp::HasFlag) {
        auto const lhs_bits = bit_mask_value(lhs);
        auto const mask = bit_mask_value(rhs);
        return lhs_bits && mask && *mask != 0 && (*lhs_bits & *mask) == *mask;
    }
    if (auto lhs_num = comparison_numeric(lhs)) {
        if (auto rhs_num = comparison_numeric(rhs)) {
            return evaluate_ordered_compare(op, compare_numeric(*lhs_num, *rhs_num));
        }
    }

    auto const* raw_lhs_str = std::get_if<std::string>(&lhs);
    if (raw_lhs_str && op == CompareOp::LengthIs) {
        if (auto rhs_num = comparison_numeric(rhs)) {
            return compare_numeric(RuntimeNumeric{static_cast<uint64_t>(raw_lhs_str->size())},
                                   *rhs_num) == 0;
        }
        return false;
    }
    ScalarTextView const lhs_str(lhs);
    ScalarTextView const rhs_str(rhs);
    if (lhs_str && rhs_str) {
        switch (op) {
            case CompareOp::EQ: return *lhs_str == *rhs_str;
            case CompareOp::NE: return *lhs_str != *rhs_str;
            case CompareOp::GT: return *lhs_str > *rhs_str;
            case CompareOp::LT: return *lhs_str < *rhs_str;
            case CompareOp::GE: return *lhs_str >= *rhs_str;
            case CompareOp::LE: return *lhs_str <= *rhs_str;
            case CompareOp::Contains: return lhs_str->find(*rhs_str) != std::string::npos;
            case CompareOp::NotContains: return lhs_str->find(*rhs_str) == std::string::npos;
            case CompareOp::StartsWith: return lhs_str->rfind(*rhs_str, 0) == 0;
            case CompareOp::EndsWith:
                return lhs_str->size() >= rhs_str->size()
                    && lhs_str->compare(lhs_str->size() - rhs_str->size(), rhs_str->size(), *rhs_str) == 0;
            case CompareOp::Matches:
                return std::regex_match(lhs_str->begin(), lhs_str->end(), std::regex(rhs_str->begin(), rhs_str->end()));
            case CompareOp::NotMatches:
                return !std::regex_match(lhs_str->begin(), lhs_str->end(), std::regex(rhs_str->begin(), rhs_str->end()));
            default: return false;
        }
    }

    if (op == CompareOp::EQ || op == CompareOp::NE) {
        bool const equal = ConstraintValueEquals{}(lhs, rhs);
        return op == CompareOp::EQ ? equal : !equal;
    }
    return false;
}

bool evaluate_literal_membership(ParsedConstraint const& constraint, ConstraintValue const& value) {
    if (!constraint.right_value_list)
        throw std::logic_error("IN predicate is missing its literal list");
    bool found = std::any_of(constraint.right_value_list->begin(), constraint.right_value_list->end(),
        [&](ConstraintValue const& candidate) { return evaluate_compare(CompareOp::EQ, value, candidate); });
    return constraint.op == CompareOp::In ? found : !found;
}

bool evaluate_temporal(TemporalOp op, std::int64_t lhs, std::int64_t rhs, std::int64_t window_ms) {
    switch (op) {
        case TemporalOp::After:
            return lhs > rhs;
        case TemporalOp::Before:
            return lhs < rhs;
        case TemporalOp::Within:
            return window_ms >= 0 && std::llabs(lhs - rhs) <= window_ms;
        case TemporalOp::Coincides:
            return lhs == rhs;
        case TemporalOp::During:
            return lhs >= rhs;
        case TemporalOp::None:
            return false;
    }
    return false;
}

std::string trim_ascii_copy(std::string value) {
    auto const not_space = [](unsigned char ch) { return std::isspace(ch) == 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

LhsFieldAccess lower_lhs_field(
    std::string const& binding, std::string const& field,
    std::map<std::string, int> const* bindings,
    std::map<std::string, std::string> const* scalar_fields,
    std::map<std::string, std::string> const* candidate_bindings,
    bool allow_candidate_field) {
    LhsFieldAccess result;
    result.field = field;
    auto apply_alias = [&](std::string const& alias) {
        if (alias == "this") return;
        result.field = field == "this" ? alias : alias + "." + field;
    };
    if (!binding.empty()) {
        bool local = false;
        if (candidate_bindings) {
            auto it = candidate_bindings->find(binding);
            if (it != candidate_bindings->end()) {
                apply_alias(it->second);
                local = true;
            }
        }
        if (!local) {
            if (bindings && bindings->contains(binding)) {
                result.token_depth = bindings->at(binding);
                if (scalar_fields) {
                    auto alias = scalar_fields->find(binding);
                    if (alias != scalar_fields->end()) apply_alias(alias->second);
                }
            } else if (allow_candidate_field && field == "this" && binding.starts_with('$')) {
                // The current dialect admits a schema-validated bare $field
                // in comparison operands. Resolve that form at lowering time.
                result.field = binding.substr(1);
            } else {
                throw std::invalid_argument("Unresolved LHS binding: " + binding);
            }
        }
    }
    if (result.field != "this") result.path = parse_field_path(result.field);
    return result;
}

LhsFieldAccess lower_lhs_variable(
    ExpressionDescriptor::Variable const& variable,
    std::map<std::string, int> const* bindings,
    std::map<std::string, std::string> const* scalar_fields,
    std::map<std::string, std::string> const* candidate_bindings,
    bool allow_candidate_field) {
    if (variable.lhs_candidate_field)
        return lower_lhs_field({}, *variable.lhs_candidate_field, nullptr);
    return lower_lhs_field(variable.binding, variable.field,
        bindings, scalar_fields, candidate_bindings, allow_candidate_field);
}

LhsExpressionPlan lower_lhs_expression(
    std::shared_ptr<ExpressionDescriptor> program,
    std::map<std::string, int> const* bindings,
    std::map<std::string, std::string> const* scalar_fields,
    std::map<std::string, std::string> const* candidate_bindings,
    bool allow_candidate_field) {
    LhsExpressionPlan result;
    auto ast = program->inspect_ast();
    result.accesses.reserve(ast.variables->size());
    for (auto const& variable : *ast.variables) {
        result.accesses.push_back(lower_lhs_variable(variable,
            bindings, scalar_fields, candidate_bindings, allow_candidate_field));
    }
    result.program = std::move(program);
    return result;
}

LhsArgumentPlan lower_lhs_argument(
    ScalarArgument const& argument, std::map<std::string, int> const* bindings,
    std::map<std::string, std::string> const* scalar_fields,
    std::map<std::string, std::string> const* candidate_bindings,
    bool allow_candidate_field) {
    if (auto const* literal = std::get_if<ConstraintValue>(&argument)) return *literal;
    if (auto const* reference = std::get_if<ScalarReference>(&argument))
        return lower_lhs_field(reference->binding, reference->field,
            bindings, scalar_fields, candidate_bindings, allow_candidate_field);
    return lower_lhs_expression(std::get<std::shared_ptr<ExpressionDescriptor>>(argument),
        bindings, scalar_fields, candidate_bindings, allow_candidate_field);
}

Fact const* resolve_lhs_fact(Fact const* candidate, Token const* token, int depth) noexcept {
    if (!token) return depth == 0 ? candidate : nullptr;
    if (depth == token->get_depth()) return candidate;
    return token->get_fact_at_depth(depth);
}

std::optional<ConstraintValue> read_lhs_field(
    LhsFieldAccess const& access, Fact const* candidate, Token const* token) {
    auto const* fact = access.token_depth
        ? resolve_lhs_fact(candidate, token, *access.token_depth) : candidate;
    if (!fact) return std::nullopt;
    if (access.path.empty()) return ConstraintValue{fact->id};
    return fact->get_field(access.path);
}

std::optional<ConstraintValue> evaluate_lhs_expression(
    LhsExpressionPlan const& plan, Fact const* candidate, Token const* token) {
    struct Context {
        LhsExpressionPlan const& plan;
        Fact const* candidate;
        Token const* token;
    } context{plan, candidate, token};
    return plan.program->evaluate([](void* opaque, ExpressionDescriptor::Variable const& variable)
        -> std::optional<ConstraintValue> {
        auto const& c = *static_cast<Context*>(opaque);
        return read_lhs_field(c.plan.accesses[variable.ordinal], c.candidate, c.token);
    }, &context);
}

std::optional<ConstraintValue> evaluate_lhs_argument(
    LhsArgumentPlan const& plan, Fact const* candidate, Token const* token) {
    if (auto const* literal = std::get_if<ConstraintValue>(&plan)) return *literal;
    if (auto const* reference = std::get_if<LhsFieldAccess>(&plan))
        return read_lhs_field(*reference, candidate, token);
    return evaluate_lhs_expression(std::get<LhsExpressionPlan>(plan), candidate, token);
}

bool alpha_constraint_affected(ParsedConstraint const& c,
                               rulesforge::ModifiedFieldsHint const* changed_fields) {
    if (!changed_fields) return true;
    if (c.right_arith_program) return true;  // conservative: expression dependencies are not tracked
    if (c.left_field == "this" || c.left_field.empty()) return true;

    if (!c.cached_left_field_path.empty() && !c.cached_left_field_path[0].name.empty()) {
        return changed_fields_contains(changed_fields, c.cached_left_field_path[0].name);
    }

    size_t end = c.left_field.find_first_of(".[");
    std::string_view root = (end == std::string::npos)
        ? std::string_view(c.left_field)
        : std::string_view(c.left_field.data(), end);
    if (root.empty()) return true;
    return changed_fields_contains(changed_fields, root);
}

[[noreturn]] void throw_lhs_runtime_not_lowered(char const* feature) {
    std::ostringstream message;
    message << feature << " reached RETE runtime without native lowering";
    throw std::runtime_error(message.str());
}

[[noreturn]] void throw_lhs_runtime_predicate_failed(
    rulesforge::RuntimePredicateRef const& predicate,
    char const* feature) {
    if (predicate.backend == rulesforge::RuntimePredicateBackend::Native) {
        std::ostringstream message;
        message << feature << " native";
        if (!predicate.external_name.empty()) {
            message << " '" << predicate.external_name << "'";
        }
        message << " predicate failed at runtime";
        throw std::runtime_error(message.str());
    }
    throw_lhs_runtime_not_lowered(feature);
}

void print_join_constraints_with_runtime_predicates(
    std::ostream& os,
    std::vector<ParsedConstraint> const& joins,
    std::vector<std::optional<rulesforge::RuntimePredicateRef>> const& runtime_predicates) {
    for (std::size_t index = 0; index < joins.size(); ++index) {
        os << "\\n" << constraint_to_string(joins[index]);
        if (index < runtime_predicates.size() && runtime_predicates[index]) {
            auto const& predicate = *runtime_predicates[index];
            os << " [mir#" << static_cast<int>(predicate.kind) << ":" << predicate.predicate_id << "]";
        }
    }
}

} // namespace rulesforge::rete_detail
