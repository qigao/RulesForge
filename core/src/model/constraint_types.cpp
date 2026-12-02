#include "model/constraint_types.hpp"
#include "expression_descriptor.hpp"
#include <sstream>

std::optional<bool> rulesforge::compare_enum_operands(CompareOp op, ConstraintValue const& lhs,
                                                     ConstraintValue const& rhs) {
    auto const* left = std::get_if<EnumValue>(&lhs);
    auto const* right = std::get_if<EnumValue>(&rhs);
    if (!left && !right) return std::nullopt;
    bool const equal = left && right && *left == *right;
    if (op == CompareOp::EQ) return equal;
    if (op == CompareOp::NE) return !equal;
    if (!left || !right || left->type_name != right->type_name ||
        left->value.index() != right->value.index()) return false;
    switch (op) {
        case CompareOp::LT: return left->value < right->value;
        case CompareOp::LE: return left->value <= right->value;
        case CompareOp::GT: return left->value > right->value;
        case CompareOp::GE: return left->value >= right->value;
        default: return false;
    }
}

// --- TypeParameter copy operations ---
TypeParameter::TypeParameter(TypeParameter const& other)
    : base_type(other.base_type), custom_type(other.custom_type) {
    if (other.nested) {
        nested = std::make_unique<TypeParameter>(*other.nested);
    }
}

TypeParameter& TypeParameter::operator=(TypeParameter const& other) {
    if (this != &other) {
        base_type = other.base_type;
        custom_type = other.custom_type;
        nested = other.nested ? std::make_unique<TypeParameter>(*other.nested) : nullptr;
    }
    return *this;
}

ParsedConstraint::ParsedConstraint(ParsedConstraint const& other)
    : field_binding(other.field_binding),
      field_binding_id(other.field_binding_id),
      left_field(other.left_field),
      op(other.op),
      right_literal(other.right_literal),
      right_enum_member(other.right_enum_member),
      right_bound_field(other.right_bound_field),
      right_value_list(other.right_value_list),
      unresolved_value_list(other.unresolved_value_list),
      temporal_constraint(other.temporal_constraint),
      right_arith_program(other.right_arith_program),
      cached_left_field_path(other.cached_left_field_path)
{
}

ParsedConstraint& ParsedConstraint::operator=(ParsedConstraint const& other) {
    if (this != &other) {
        field_binding = other.field_binding;
        field_binding_id = other.field_binding_id;
        left_field = other.left_field;
        op = other.op;
        right_literal = other.right_literal;
        right_enum_member = other.right_enum_member;
        right_bound_field = other.right_bound_field;
        right_value_list = other.right_value_list;
        unresolved_value_list = other.unresolved_value_list;
        temporal_constraint = other.temporal_constraint;
        right_arith_program = other.right_arith_program;
        cached_left_field_path = other.cached_left_field_path;
    }
    return *this;
}

// Added equality operator
bool ParsedConstraint::operator==(ParsedConstraint const& other) const {
    if (op != other.op) return false;
    if (left_field != other.left_field) return false;
    if (field_binding != other.field_binding) return false;
    if (right_literal != other.right_literal) return false;
    if (right_enum_member != other.right_enum_member ||
        unresolved_value_list != other.unresolved_value_list) return false;
    if (right_bound_field.has_value() != other.right_bound_field.has_value()) return false;
    if (right_bound_field && !right_bound_field->same_shape(*other.right_bound_field)) return false;
    if (right_value_list != other.right_value_list) return false;
    if (static_cast<bool>(right_arith_program) != static_cast<bool>(other.right_arith_program))
        return false;
    if (right_arith_program && !right_arith_program->structurally_equal(*other.right_arith_program))
        return false;

    // Check temporal constraints
    bool this_has_temp = temporal_constraint.has_value();
    bool other_has_temp = other.temporal_constraint.has_value();
    if (this_has_temp != other_has_temp) return false;
    if (this_has_temp) {
        auto const& t1 = *temporal_constraint;
        auto const& t2 = *other.temporal_constraint;
        if (t1.op != t2.op) return false;
        if (t1.lhs_field != t2.lhs_field) return false;
        if (!t1.rhs.same_shape(t2.rhs)) return false;
        if (t1.window_ms != t2.window_ms) return false;
    }

    return true;
}

// --- Implementation for constraint_to_string ---
std::string constraint_to_string(ParsedConstraint const& c) {
    std::ostringstream oss;
    if (c.temporal_constraint) {
        auto const& tc = *c.temporal_constraint;
        oss << "temporal " << tc.lhs_field << " " << temporal_op_str(tc.op) << " "
            << tc.rhs.binding << "." << tc.rhs.field;
        if (tc.op == TemporalOp::Within) { oss << " " << tc.window_ms << "ms"; }
        return oss.str();
    }

    oss << "fact." << c.left_field << " " << compare_op_str(c.op) << " ";

    if (c.right_bound_field) {
        oss << c.right_bound_field->binding << "." << c.right_bound_field->field;
    } else if (c.right_literal) {
        oss << to_string(*c.right_literal);
    } else if (c.right_enum_member) {
        oss << c.right_enum_member->name;
    } else if (c.right_arith_program) {
        oss << c.right_arith_program->expression_string();
    }
    return oss.str();
}

// --- Implementations for custom constructors / operators ---
ConstraintNode::ConstraintNode(NodeType t) : type(t) {}

ConstraintNode::ConstraintNode() : type(NodeType::LEAF) {}

ConstraintNode::ConstraintNode(ConstraintNode const& other) : type(other.type), constraint(other.constraint) {
    for (auto const& child : other.children) { children.push_back(std::make_unique<ConstraintNode>(*child)); }
}

ConstraintNode& ConstraintNode::operator=(ConstraintNode const& other) {
    if (this != &other) {
        type = other.type;
        constraint = other.constraint;
        children.clear();
        for (auto const& child : other.children) { children.push_back(std::make_unique<ConstraintNode>(*child)); }
    }
    return *this;
}
