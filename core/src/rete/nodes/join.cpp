#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "rete/nodes/join.hpp"
#include "runtime/stateful_session.hpp"
#include "expression_descriptor.hpp"
#include "text/scalar_text.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iosfwd>
#include <chrono>

#include <sstream>
#include <span>
#include <stdexcept>
#include <typeinfo>
#include <utility>

using namespace rulesforge;

#include "rete/detail/evaluation.hpp"

using namespace rulesforge::rete_detail;

#include "diagnostics/rete_counters.hpp"

// --- AlphaNode ---
AlphaNode::AlphaNode(ParsedConstraint const& c) :
    AlphaNode(c, std::nullopt) {}

AlphaNode::AlphaNode(ParsedConstraint const& c,
                     std::optional<rulesforge::RuntimePredicateRef> runtime_predicate_ref) :
    ReteNode(NodeKind::Alpha), constraint(c),
    runtime_predicate_ref_(std::move(runtime_predicate_ref)) {
    // Pre-parse path if complex
    if (constraint.left_field.find('.') != std::string::npos || constraint.left_field.find('[') != std::string::npos) {
        constraint.cached_left_field_path = parse_field_path(constraint.left_field);
    }
}

void AlphaNode::left_activate(StatefulSession&, Token const&) {}

void AlphaNode::right_activate(StatefulSession&, Fact*, PropagationType) {
    throw std::logic_error("AlphaNode must be dispatched via EntryPointNode MIR router");
}

void AlphaNode::right_activate_batch(StatefulSession&, std::vector<Fact*>&, PropagationType) {
    throw std::logic_error("AlphaNode must be dispatched via EntryPointNode MIR router");
}

void AlphaNode::right_activate_deferred(StatefulSession&, Fact*, PropagationType) {
    throw std::logic_error("AlphaNode must be dispatched via EntryPointNode MIR router");
}

void AlphaNode::right_activate_batch_deferred(StatefulSession&, std::vector<Fact*>&, PropagationType) {
    throw std::logic_error("AlphaNode must be dispatched via EntryPointNode MIR router");
}

bool AlphaNode::check_constraint(StatefulSession const&, Fact const&) const {
    throw std::logic_error("AlphaNode must be dispatched via EntryPointNode MIR router");
}

void AlphaNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"AlphaNode (" << id << ")\\n";
    if (!constraint.left_field.empty()) {
        os << constraint.left_field << " " << compare_op_str(constraint.op) << " "
           << ::to_string(constraint.right_literal.value_or(NilValue{}));
        if (runtime_predicate_ref_) {
            os << "\\nRuntime predicate: " << static_cast<int>(runtime_predicate_ref_->kind)
               << "#" << runtime_predicate_ref_->predicate_id;
        }
    } else {
        os << "(No Constraint)";
    }
    os << "\", shape=ellipse, style=filled, fillcolor=orange];";
}

// --- EntryPointNode ---
void EntryPointNode::left_activate(StatefulSession&, Token const&) {
    // An EntryPointNode is the start of an alpha chain. It does not receive left activations.
}

void EntryPointNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (!fact) return;
    dispatch_alpha_router_single(alpha_router_, session, fact, session.fact_slots_for(fact), p_type, false);
}

void EntryPointNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    std::vector<FactSlot const*> slots;
    slots.reserve(facts.size());
    for (auto* fact : facts) {
        slots.push_back(session.fact_slots_for(fact));
    }
    dispatch_alpha_router_batch(alpha_router_, session, facts, slots, p_type, false);
}

void EntryPointNode::right_activate_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (!fact) return;
    dispatch_alpha_router_single(alpha_router_, session, fact, session.fact_slots_for(fact), p_type, true);
}

void EntryPointNode::right_activate_batch_deferred(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    std::vector<FactSlot const*> slots;
    slots.reserve(facts.size());
    for (auto* fact : facts) {
        slots.push_back(session.fact_slots_for(fact));
    }
    dispatch_alpha_router_batch(alpha_router_, session, facts, slots, p_type, true);
}

void EntryPointNode::right_activate_with_slots(StatefulSession& session,
                                               Fact* fact,
                                               FactSlot const* slots,
                                               PropagationType p_type) {
    if (!fact) return;
    dispatch_alpha_router_single(alpha_router_, session, fact, slots, p_type, false);
}

void EntryPointNode::right_activate_batch_with_slots(StatefulSession& session,
                                                     std::vector<Fact*>& facts,
                                                     std::vector<FactSlot const*> const& fact_slots,
                                                     PropagationType p_type) {
    if (facts.empty()) return;
    dispatch_alpha_router_batch(alpha_router_, session, facts, fact_slots, p_type, false);
}

void EntryPointNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Entry Point (" << id << ")\", shape=house, style=filled, fillcolor=yellow];";
}

// --- HashedJoinNode ---
HashedJoinNode::HashedJoinNode(std::vector<ParsedConstraint> joins,
                               std::map<std::string, int> bindings,
                               std::map<std::string, std::string> scalar_binding_fields,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates,
                               std::pair<std::string, int> left_hash_key, std::string right_hash_key) :
    BaseJoinNode(NodeKind::HashedJoin,
                 std::move(joins),
                 std::move(bindings),
                 std::move(scalar_binding_fields),
                 std::move(runtime_predicates)),
    left_hash_key_(make_lhs_field_access(left_hash_key.second, std::move(left_hash_key.first))),
    right_hash_key_(make_lhs_field_access(std::nullopt, std::move(right_hash_key))) {}

std::optional<ConstraintValue> HashedJoinNode::get_key(StatefulSession const& session, Token const& token) const {
    auto fact_at_depth = token.get_fact_at_depth(*left_hash_key_.token_depth);
    if (!fact_at_depth) return std::nullopt;
    if (left_hash_slot_ >= 0) {
        if (auto const* slots = session.fact_slots_for(fact_at_depth)) {
            auto const& s = slots[left_hash_slot_];
            if (s.kind == 0) return std::nullopt;
            if (s.raw != nullptr) return *static_cast<ConstraintValue const*>(s.raw);
        }
    }
    return read_lhs_field(left_hash_key_, nullptr, &token);
}

std::optional<ConstraintValue> HashedJoinNode::get_key(StatefulSession const& session, Fact const* fact) const {
    if (!fact) return std::nullopt;
    if (right_hash_slot_ >= 0) {
        if (auto const* slots = session.fact_slots_for(fact)) {
            auto const& s = slots[right_hash_slot_];
            if (s.kind == 0) return std::nullopt;
            if (s.raw != nullptr) return *static_cast<ConstraintValue const*>(s.raw);
        }
    }
    return read_lhs_field(right_hash_key_, fact, nullptr);
}

void HashedJoinNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().hashed_join[mem_slot];
    auto key_opt = get_key(session, token);
    if (!key_opt) return;
    auto const& key = *key_opt;

    if (token.type == PropagationType::RETRACT) {
        auto mem_it = mem.left.find(key);
        if (mem_it != mem.left.end()) {
            remove_from_vector(mem_it->second, token.wme);
            if (mem_it->second.empty()) mem.left.erase(mem_it);
        }
        auto fact_it = mem.right.find(key);
        if (fact_it != mem.right.end()) {
            for (auto const& fact : fact_it->second) { propagate_retract(session, token.wme, fact, mem.left_to_children); }
        }
        return;
    }

    mem.left[key].push_back(token.wme);
    auto it_right = mem.right.find(key);
    if (it_right != mem.right.end()) {
        for (auto const& fact : it_right->second) {
            if (check_join(session, token, *fact)) {
                propagate_assert(session, token, fact, mem.left_to_children);
            }
        }
    }
}

void HashedJoinNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().hashed_join[mem_slot];
    auto key_opt = get_key(session, fact);
    if (!key_opt) return;
    auto const& key = *key_opt;

    if (p_type == PropagationType::RETRACT) {
        auto mem_it = mem.right.find(key);
        if (mem_it != mem.right.end()) {
            remove_from_vector(mem_it->second, fact);
            if (mem_it->second.empty()) mem.right.erase(mem_it);
        }
        auto token_it = mem.left.find(key);
        if (token_it != mem.left.end()) {
            for (auto const& wme : token_it->second) { propagate_retract(session, wme, fact, mem.left_to_children); }
        }
        return;
    }

    // For MODIFY: first retract old matches, then assert new ones
    if (p_type == PropagationType::MODIFY) {
        auto mem_it = mem.right.find(key);
        if (mem_it != mem.right.end()) {
            // Check if fact is in the memory for this key
            auto fact_it = std::find(mem_it->second.begin(), mem_it->second.end(), fact);
            if (fact_it != mem_it->second.end()) {
                auto token_it = mem.left.find(key);
                if (token_it != mem.left.end()) {
                    for (auto const& wme : token_it->second) { propagate_retract(session, wme, fact, mem.left_to_children); }
                }
                // Remove from memory - will be re-added below
                remove_from_vector(mem_it->second, fact);
                if (mem_it->second.empty()) mem.right.erase(mem_it);
            }
        }
    }

    mem.right[key].push_back(fact);
    auto it_left = mem.left.find(key);
    if (it_left != mem.left.end()) {
        for (auto const& wme : it_left->second) {
            Token token{wme, PropagationType::ASSERT};
            if (check_join(session, token, *fact)) {
                propagate_assert(session, token, fact, mem.left_to_children);
            }
        }
    }
}

void HashedJoinNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().hashed_join[mem_slot];

    // Index all incoming facts by hash key, store into right memory
    std::unordered_map<ConstraintValue, std::vector<Fact*>, ConstraintValueHasher, ConstraintValueEquals> facts_by_key;
    for (auto& fact : facts) {
        auto key_opt = get_key(session, fact);
        if (!key_opt) continue;
        mem.right[*key_opt].push_back(fact);
        facts_by_key[*key_opt].push_back(fact);
    }

    // Single pass over left memory per key bucket
    for (auto& [key, keyed_facts] : facts_by_key) {
        auto it_left = mem.left.find(key);
        if (it_left == mem.left.end()) continue;
        for (auto const& wme : it_left->second) {
            Token token{wme, PropagationType::ASSERT};
            for (auto& fact : keyed_facts) {
                if (check_join(session, token, *fact)) {
                    // Inline: uncached WME + skip right_to_children
                    auto new_wme = session.create_wme_uncached(token.wme, fact);
                    mem.left_to_children[token.wme].push_back(new_wme);
                    Token new_token{new_wme, PropagationType::ASSERT};
                    for (auto* c : children_raw) { c->left_activate(session, new_token); }
                }
            }
        }
    }
}

void HashedJoinNode::right_activate_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().hashed_join[mem_slot];
    mem.pending_facts.push_back(fact);
    mem.dirty = true;
    session.mark_pending_deferred();
}

void HashedJoinNode::right_activate_batch_deferred(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().hashed_join[mem_slot];
    mem.pending_facts.insert(mem.pending_facts.end(), facts.begin(), facts.end());
    mem.dirty = true;
    session.mark_pending_deferred();
}

bool HashedJoinNode::flush_pending(StatefulSession& session) {
    auto& mem = session.net_mem().hashed_join[mem_slot];
    if (!mem.dirty) return false;
    mem.dirty = false;
    auto pending = std::move(mem.pending_facts);
    mem.pending_facts.clear();
    right_activate_batch(session, pending, PropagationType::ASSERT);
    return true;
}

void HashedJoinNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"HashedJoinNode (" << id << ")\\nIndex: " << right_hash_key_.field << " == $"
       << *left_hash_key_.token_depth << "." << left_hash_key_.field;
    if (!join_constraints_.empty()) {
        os << "\\nJoins:";
        print_join_constraints_with_runtime_predicates(os,
                                            join_constraints_,
                                            runtime_predicates_);
    }
    os << "\", shape=box, style=filled, fillcolor=lightblue];";
}

// --- CrossProductJoinNode ---
CrossProductJoinNode::CrossProductJoinNode(std::vector<ParsedConstraint> joins,
                                           std::map<std::string, int> bindings,
                                           std::map<std::string, std::string> scalar_binding_fields,
                                           std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates) :
    BaseJoinNode(NodeKind::CrossProductJoin, std::move(joins), std::move(bindings), std::move(scalar_binding_fields),
                 std::move(runtime_predicates)) {}

void CrossProductJoinNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];
    if (token.type == PropagationType::RETRACT) {
        if (mem.left.erase(token.wme) > 0) {
            for (auto const& [fact_id, fact] : mem.right) { propagate_retract(session, token.wme, fact, mem.left_to_children); }
        }
        return;
    }

    bool const unconstrained = join_constraints_.empty();
    mem.left[token.wme] = token.wme;
    for (auto const& [fact_id, fact] : mem.right) {
        if (unconstrained || check_join(session, token, *fact)) {
            propagate_assert(session, token, fact, mem.left_to_children);
        }
    }
}

void CrossProductJoinNode::right_activate(StatefulSession& session, Fact* fact,
                                          PropagationType p_type) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];

    if (p_type == PropagationType::RETRACT) {
        if (mem.right.erase(fact->id) > 0) {
            for (auto const& [ptr, wme] : mem.left) { propagate_retract(session, wme, fact, mem.left_to_children); }
        }
        return;
    }

    // For MODIFY: first retract old matches, then assert new ones
    if (p_type == PropagationType::MODIFY && mem.right.count(fact->id) > 0) {
        for (auto const& [ptr, wme] : mem.left) { propagate_retract(session, wme, fact, mem.left_to_children); }
    }

    bool const unconstrained = join_constraints_.empty();
    mem.right[fact->id] = fact;
    for (auto const& [ptr, wme] : mem.left) {
        Token token{wme, PropagationType::ASSERT};
        if (unconstrained || check_join(session, token, *fact)) {
            propagate_assert(session, token, fact, mem.left_to_children);
        }
    }
}

void CrossProductJoinNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];

    // Store all facts into right memory first
    mem.right.reserve(mem.right.size() + facts.size());
    for (auto& fact : facts) {
        mem.right[fact->id] = fact;
    }

    bool const unconstrained = join_constraints_.empty();
    // PHREAK: set-oriented propagation — batch WME creation + batch left_activate
    for (auto const& [ptr, wme] : mem.left) {
        Token token{wme, PropagationType::ASSERT};

        // Pre-reserve left_to_children vector for this token
        auto& child_vec = mem.left_to_children[token.wme];
        child_vec.reserve(child_vec.size() + facts.size());

        // Collect all matching tokens for batch propagation
        std::vector<Token> batch_tokens;
        batch_tokens.reserve(facts.size());

        for (auto& fact : facts) {
            if (unconstrained || check_join(session, token, *fact)) {
                auto new_wme = session.create_wme_uncached(token.wme, fact);
                child_vec.push_back(new_wme);
                batch_tokens.push_back(Token{new_wme, PropagationType::ASSERT});
            }
        }

        // Batch propagate to children
        if (!batch_tokens.empty()) {
            for (auto* c : children_raw) { c->left_activate_batch(session, batch_tokens); }
        }
    }
}

void CrossProductJoinNode::right_activate_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];
    mem.pending_facts.push_back(fact);
    mem.dirty = true;
    session.mark_pending_deferred();
}

void CrossProductJoinNode::right_activate_batch_deferred(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];
    mem.pending_facts.insert(mem.pending_facts.end(), facts.begin(), facts.end());
    mem.dirty = true;
    session.mark_pending_deferred();
}

bool CrossProductJoinNode::flush_pending(StatefulSession& session) {
    auto& mem = session.net_mem().cross_product_join[mem_slot];
    if (!mem.dirty) return false;
    mem.dirty = false;
    auto pending = std::move(mem.pending_facts);
    mem.pending_facts.clear();
    right_activate_batch(session, pending, PropagationType::ASSERT);
    return true;
}

void CrossProductJoinNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"CrossProductJoinNode (" << id << ")";
    if (!join_constraints_.empty()) {
        os << "\\nJoins:";
        print_join_constraints_with_runtime_predicates(os,
                                            join_constraints_,
                                            runtime_predicates_);
    }
    os << "\", shape=box, style=filled, fillcolor=lightgrey];";
}

// --- NotNode ---
NotNode::NotNode(std::vector<ParsedConstraint> const& joins,
                 std::map<std::string, int> const& bindings,
                 std::map<std::string, std::string> scalar_binding_fields,
                 std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_) :
    BetaConditionNode(NodeKind::Not,
                      joins,
                      bindings,
                      std::move(scalar_binding_fields),
                      std::move(runtime_predicates_)) {}

void NotNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"NotNode (" << id << ")";
    if (!join_constraints.empty()) {
        os << "\\nJoins:";
        print_join_constraints_with_runtime_predicates(os,
                                            join_constraints,
                                            runtime_predicates);
    }
    os << "\", shape=octagon, style=filled, fillcolor=salmon];";
}

// --- ExistsNode ---
ExistsNode::ExistsNode(std::vector<ParsedConstraint> const& joins,
                       std::map<std::string, int> const& bindings,
                       std::map<std::string, std::string> scalar_binding_fields,
                       std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_) :
    BetaConditionNode(NodeKind::Exists,
                      joins,
                      bindings,
                      std::move(scalar_binding_fields),
                      std::move(runtime_predicates_)) {}

void ExistsNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"ExistsNode (" << id << ")";
    if (!join_constraints.empty()) {
        os << "\\nJoins:";
        print_join_constraints_with_runtime_predicates(os,
                                            join_constraints,
                                            runtime_predicates);
    }
    os << "\", shape=octagon, style=filled, fillcolor=khaki];";
}
