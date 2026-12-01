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

// Collection membership follows the stored ConstraintValue identity, including
// the existing ordered Set/Map comparator. A missing or invalid receiver is
// not an empty collection, and cannot satisfy a negated membership predicate.
static std::optional<bool> collection_membership(ConstraintValue const& collection,
                                                 ConstraintValue const& element) {
    if (auto const* list = std::get_if<std::shared_ptr<TypedList>>(&collection)) {
        if (!*list) return std::nullopt;
        return std::any_of((*list)->values.begin(), (*list)->values.end(),
            [&](ConstraintValue const& value) { return ConstraintValueEquals{}(value, element); });
    }
    if (auto const* set = std::get_if<std::shared_ptr<ValueSet>>(&collection)) {
        if (!*set) return std::nullopt;
        return (*set)->values.contains(element);
    }
    if (auto const* list = std::get_if<FactList>(&collection)) {
        auto const* id = std::get_if<int64_t>(&element);
        if (!id || *id <= 0) return std::nullopt;
        return std::any_of(list->facts.begin(), list->facts.end(),
            [&](Fact const* fact) { return fact && fact->id == *id; });
    }
    return std::nullopt;
}

bool evaluate_compare(CompareOp op, ConstraintValue const& lhs, ConstraintValue const& rhs) {
    if (op == CompareOp::ContainsKey || op == CompareOp::NotContainsKey) {
        auto const* map = std::get_if<std::shared_ptr<ValueMap>>(&lhs);
        if (!map || !*map) return false;
        bool const found = (*map)->entries.contains(rhs);
        return op == CompareOp::ContainsKey ? found : !found;
    }
    if (op == CompareOp::MemberOf || op == CompareOp::NotMemberOf) {
        auto found = collection_membership(rhs, lhs);
        return found && (op == CompareOp::MemberOf ? *found : !*found);
    }
    if (op == CompareOp::Contains || op == CompareOp::NotContains) {
        if (auto found = collection_membership(lhs, rhs))
            return op == CompareOp::Contains ? *found : !*found;
    }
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

std::string trim_ascii_copy(std::string value) {
    auto const not_space = [](unsigned char ch) { return std::isspace(ch) == 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

LhsFieldAccess make_lhs_field_access(std::optional<int> depth, std::string field,
                                     std::string owner_type) {
    auto path = field == "this" ? std::vector<PathSegment>{} : parse_field_path(field);
    return {depth, std::move(field), std::move(path), std::move(owner_type)};
}

LhsFieldAccess lower_lhs_field(ScalarReference const& reference,
                               LhsBindingLayout const& bindings) {
    if (!reference.declaration_id)
        return make_lhs_field_access(std::nullopt, reference.field);
    auto const& owner = bindings.at(*reference.declaration_id);
    return make_lhs_field_access(owner.depth, reference.field, owner.fact_type);
}

LhsFieldAccess lower_lhs_variable(ExpressionDescriptor::Variable const& variable,
                                  LhsBindingLayout const& bindings) {
    return lower_lhs_field(variable.lhs_reference.value(), bindings);
}

LhsExpressionPlan lower_lhs_expression(std::shared_ptr<ExpressionDescriptor> program,
                                       LhsBindingLayout const& bindings) {
    LhsExpressionPlan result;
    auto ast = program->inspect_ast();
    result.accesses.reserve(ast.variables->size());
    for (auto const& variable : *ast.variables)
        result.accesses.push_back(lower_lhs_variable(variable, bindings));
    result.program = std::move(program);
    return result;
}

LhsArgumentPlan lower_lhs_argument(ScalarArgument const& argument,
                                   LhsBindingLayout const& bindings) {
    if (auto const* literal = std::get_if<ConstraintValue>(&argument)) return *literal;
    if (auto const* reference = std::get_if<ScalarReference>(&argument))
        return lower_lhs_field(*reference, bindings);
    return lower_lhs_expression(std::get<std::shared_ptr<ExpressionDescriptor>>(argument), bindings);
}

namespace {
void append_expression_accesses(std::vector<LhsFieldAccess>& out,
    ExpressionDescriptor const& program, LhsBindingLayout const& bindings) {
    auto ast = program.inspect_ast();
    for (auto const& variable : *ast.variables)
        out.push_back(lower_lhs_variable(variable, bindings));
}
}

std::vector<LhsFieldAccess> predicate_accesses(
    std::span<ParsedConstraint const> constraints, LhsBindingLayout const& bindings) {
    std::vector<LhsFieldAccess> result;
    for (auto const& constraint : constraints) {
        if (constraint.right_bound_field)
            result.push_back(lower_lhs_field(*constraint.right_bound_field, bindings));
        if (constraint.temporal_constraint)
            result.push_back(lower_lhs_field(constraint.temporal_constraint->rhs, bindings));
        if (constraint.right_arith_program)
            append_expression_accesses(result, *constraint.right_arith_program, bindings);
    }
    return result;
}

std::vector<LhsFieldAccess> eval_accesses(ParsedEval const& eval,
                                         LhsBindingLayout const& bindings) {
    std::vector<LhsFieldAccess> result;
    if (auto const* expression = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&eval.body)) {
        append_expression_accesses(result, **expression, bindings);
    } else {
        for (auto const& argument : std::get<NativeEvalCall>(eval.body).arguments) {
            if (auto const* reference = std::get_if<ScalarReference>(&argument))
                result.push_back(lower_lhs_field(*reference, bindings));
            else if (auto const* program = std::get_if<std::shared_ptr<ExpressionDescriptor>>(&argument))
                append_expression_accesses(result, **program, bindings);
        }
    }
    return result;
}

Fact const* resolve_lhs_fact(Token const* token, int depth) noexcept {
    return token ? token->get_fact_at_depth(depth) : nullptr;
}

std::optional<ConstraintValue> read_lhs_field(
    LhsFieldAccess const& access, Fact const* candidate, Token const* token) {
    auto const* fact = access.token_depth
        ? resolve_lhs_fact(token, *access.token_depth) : candidate;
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
