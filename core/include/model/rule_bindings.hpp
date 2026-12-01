#pragma once

#include <map>
#include <string>

namespace rulesforge {

// Semantic identity of an LHS binding; only a live fact is a mutation target.
enum class BindingKind { Fact, Field, Aggregate, Element };

using RhsBindingScope = std::map<std::string, BindingKind>;

// Physical access plan for one rule terminal (one OR branch).
// An empty field denotes a fact; a nonempty field denotes its inline value.
struct RhsBindingSlot {
    int depth;
    std::string field;
};
using RhsBindingLayout = std::map<std::string, RhsBindingSlot>;

} // namespace rulesforge
