#pragma once

#include <cstddef>
#include <limits>
#include <map>
#include <vector>
#include <string>

namespace rulesforge {

// Semantic identity of an LHS binding; only a live fact is a mutation target.
enum class BindingKind { Fact, Field, Aggregate, Element };

using RhsBindingScope = std::map<std::string, BindingKind>;

// Rule-local logical identity. The match IDs index every branch's layout
// in exactly the same order; iterator and result IDs identify declarations.
using BindingId = std::size_t;
inline constexpr BindingId invalid_binding_id = std::numeric_limits<BindingId>::max();
enum class BindingSource { Unresolved, Match, Global, Iterator, ScriptResult };
struct BindingAddress {
    BindingSource source = BindingSource::Unresolved;
    BindingId id = invalid_binding_id;
};

// Physical access plan for one rule terminal (one OR branch).
// An empty field denotes a fact; a nonempty field denotes its inline value.
struct RhsBindingSlot {
    int depth;
    std::string field;
};
using RhsBindingLayout = std::vector<RhsBindingSlot>;

} // namespace rulesforge
