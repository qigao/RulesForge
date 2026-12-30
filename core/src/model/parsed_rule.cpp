#include "model/parsed_rule.hpp"

ParsedAccumulate::ParsedAccumulate() {}

ParsedAccumulate::ParsedAccumulate(ParsedAccumulate const& other) :
    group_fields(other.group_fields), max_groups(other.max_groups),
    function(other.function), argument(other.argument), collect_element_type(other.collect_element_type) {
    if (other.source_pattern) { source_pattern = std::make_unique<ParsedPattern>(*other.source_pattern); }
}

ParsedAccumulate& ParsedAccumulate::operator=(ParsedAccumulate const& other) {
    if (this == &other) return *this;
    function = other.function;
    group_fields = other.group_fields;
    max_groups = other.max_groups;
    argument = other.argument;
    collect_element_type = other.collect_element_type;
    source_pattern = other.source_pattern ? std::make_unique<ParsedPattern>(*other.source_pattern) : nullptr;
    return *this;
}

ParsedQuery::ParsedQuery() = default;

ParsedPattern::ParsedPattern() = default;

ParsedRule::ParsedRule() = default;

ParsedPattern::ParsedPattern(ParsedPattern const& other) :
    type(other.type), pos(other.pos), binding(other.binding), binding_field(other.binding_field), binding_id(other.binding_id), fact_type(other.fact_type),
    nested_patterns(other.nested_patterns), eval(other.eval), forall_info(other.forall_info),
    window_info(other.window_info),
    source(other.source) {
    constraint_root = other.constraint_root ? std::make_unique<ConstraintNode>(*other.constraint_root) : nullptr;
}

ParsedPattern& ParsedPattern::operator=(ParsedPattern const& other) {
    if (this == &other) return *this;
    type = other.type;
    pos = other.pos;
    binding = other.binding;
    binding_field = other.binding_field;
    binding_id = other.binding_id;
    fact_type = other.fact_type;
    constraint_root = other.constraint_root ? std::make_unique<ConstraintNode>(*other.constraint_root) : nullptr;
    nested_patterns = other.nested_patterns;
    eval = other.eval;
    forall_info = other.forall_info;
    window_info = other.window_info;
    source = other.source;
    return *this;
}
