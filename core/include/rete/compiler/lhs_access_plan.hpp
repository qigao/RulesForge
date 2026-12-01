#pragma once

#include "model/fact.hpp"
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace rulesforge {

class ExpressionDescriptor;

// Physical field access lowered from a logical reference in one RETE context.
// An absent depth selects the candidate; a present depth selects a token slot.
// An empty path reads fact identity. Field text is retained for diagnostics
// and MIR slot discovery, never parsed during execution.
struct LhsFieldAccess {
    std::optional<int> token_depth;
    std::string field;
    std::vector<PathSegment> path;
    std::string owner_type; // For an outer slot; candidate type comes from the node.

    // Paths are canonical derivatives of field. Sharing is physical, never
    // based on the rule-local spelling or declaration number.
    bool operator==(LhsFieldAccess const& other) const {
        return token_depth == other.token_depth && field == other.field &&
            owner_type == other.owner_type;
    }
};

// The vector is indexed by the scalar IR's logical variable ordinal. Each
// RETE use owns its own layout; the immutable MIR expression can be shared.
struct LhsExpressionPlan {
    std::shared_ptr<ExpressionDescriptor> program;
    std::vector<LhsFieldAccess> accesses;
};

using LhsArgumentPlan = std::variant<ConstraintValue, LhsFieldAccess, LhsExpressionPlan>;

} // namespace rulesforge
