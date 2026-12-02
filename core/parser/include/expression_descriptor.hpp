#ifndef EXPRESSION_DESCRIPTOR_HPP
#define EXPRESSION_DESCRIPTOR_HPP

#include <functional>
#include <memory>
#include <span>
#include "rfl_token.hpp"
#include <string>
#include <vector>
#include "model/fact.hpp"
#include "model/parsed_eval.hpp"
#include "model/rule_bindings.hpp"

namespace rulesforge {

class ExpressionDescriptor {
public:
    // Immutable access plan. Name/binding are owned; paths are parsed once.
    struct Variable {
        std::string name;
        std::string binding;
        std::string field;
        std::vector<PathSegment> path;
        BindingAddress rhs_address; // Assigned once by the RHS semantic binder.
        size_t ordinal = 0; // Logical index into this expression's access layout.
        // One normalized logical LHS operand, assigned by semantic binding.
        // Original variable spelling/path also serves standalone scalar and RHS use.
        std::optional<ScalarReference> lhs_reference;
    };
    enum class ScalarOp : uint8_t {
        Literal, Variable, Add, Sub, Mul, Div, Neg, Plus, Not, And, Or, Compare, Function,
        EnumMember
    };
    // Owned, post-order expression tree. The scalar parser is its sole producer;
    // both the RHS frontend and text-expression callers lower the same tree.
    struct ScalarNode {
        ScalarOp operation;
        // argument: variable/enum member ordinal, ScalarFunction or CompareOp.
        size_t left = 0, right = 0, argument = 0, depth = 1;
        ConstraintValue literal = NilValue{};
    };
    struct ScalarSyntax {
        std::vector<ScalarNode> nodes;
        std::vector<Variable> variables;
        std::vector<std::string> names;
        std::vector<EnumMemberReference> enum_members;
        size_t root = 0;
        std::string source; // Diagnostic display only, never reparsed by MIR.
    };
    struct ScalarNodeView {
        ScalarOp op = ScalarOp::Literal;
        size_t left = 0;
        size_t right = 0;
        size_t argument = 0;
        ConstraintValue const* literal = nullptr;
    };
    struct ScalarAstView {
        std::vector<ScalarNodeView> nodes;
        std::vector<Variable> const* variables = nullptr;
        size_t root = 0;
    };
    using Resolver = std::optional<ConstraintValue> (*)(void*, Variable const&);
    static constexpr size_t max_operations = 256, max_variables = 64;
    static constexpr size_t max_depth = 64, max_source_bytes = 16384;
    static std::shared_ptr<ExpressionDescriptor> compile(
        std::string const& expr,
        std::string* error_out = nullptr);

    // Parse one expression prefix from the original RFL tokens. consumed is the
    // raw token index of the first unconsumed token, including on syntax failure.
    // The caller owns the surrounding grammar and requires its delimiter.
    enum class Scope { Lexical, CandidateFields, PredicateOperand };
    static ScalarSyntax parse_tokens(std::span<RflToken const> tokens, size_t& consumed,
                                     Scope scope = Scope::Lexical);
    static ScalarArgument lower_argument(ScalarSyntax syntax);
    static std::shared_ptr<ExpressionDescriptor> compile_syntax(ScalarSyntax syntax);

    std::vector<std::string> const& variables() const;
    std::string const& expression_string() const;
    ScalarAstView inspect_ast() const;
    // Before the rule is published, resolve the original variable ordinal to
    // a lexical address. MIR still consumes the same scalar IR and ordinals.
    void bind_rhs_variable(size_t ordinal, BindingAddress address);
    void bind_lhs_variable(size_t ordinal, ScalarReference reference);
    // Lower symbolic members to owned literals before generating their MIR.
    bool resolve_enum_members(
        std::function<std::optional<EnumValue>(EnumMemberReference const&)> const& resolve);
    size_t structural_hash() const;
    bool structurally_equal(ExpressionDescriptor const& other) const;
    static std::shared_ptr<ExpressionDescriptor> compile_required(std::string const& expr);
    // Synchronous, reentrant execution. Native code returns an explicit host
    // request before invoking any allocating/throwing operation, then resumes.
    std::optional<ConstraintValue> evaluate(Resolver resolver, void* context) const;
    static bool truthy(ConstraintValue const& value);

private:
    struct Impl;
    explicit ExpressionDescriptor(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

}  // namespace rulesforge

#endif  // EXPRESSION_DESCRIPTOR_HPP
