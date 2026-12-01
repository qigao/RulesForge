#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "rete/nodes/base.hpp"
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
#include "diagnostics/rete_counters.hpp"

using namespace rulesforge::rete_detail;

// --- ReteNode ---
void ReteNode::add_child(std::shared_ptr<ReteNode> const& child) {
    if (child) {
        children.push_back(child);
        children_raw.push_back(child.get());
        child->parents.push_back(shared_from_this());
    }
}

// --- BetaConditionNode ---
BetaConditionNode::BetaConditionNode(NodeKind k, std::vector<ParsedConstraint> const& joins,
                                     std::map<std::string, int> const& bindings,
                                     std::map<std::string, std::string> scalar_binding_fields,
                                     std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_) :
    ReteNode(k),
    join_constraints(joins),
    binding_to_token_idx(bindings),
    scalar_binding_to_field(std::move(scalar_binding_fields)),
    runtime_predicates(std::move(runtime_predicates_)) {
        // Pre-parse paths for join constraints
        for (auto& join : join_constraints) {
            if (join.left_field.find('.') != std::string::npos || join.left_field.find('[') != std::string::npos) {
                join.cached_left_field_path = parse_field_path(join.left_field);
            }
            if (join.right_bound_field) {
                auto const& r_field = join.right_bound_field->second;
                if (r_field.find('.') != std::string::npos || r_field.find('[') != std::string::npos) {
                    join.cached_right_field_path = parse_field_path(r_field);
                }
                if (!left_hash_key_ && join.op == CompareOp::EQ && !join.left_binding && !join.right_arith_program) {
                    auto const binding = binding_to_token_idx.find(join.right_bound_field->first);
                    if (binding != binding_to_token_idx.end()) {
                        left_hash_key_ = std::pair{r_field, binding->second};
                        right_hash_key_ = join.left_field;
                    }
                }
            }
        }
        pure_single_eq_hash_ =
            left_hash_key_.has_value()
            && join_constraints.size() == 1
            && join_constraints[0].op == CompareOp::EQ
            && !join_constraints[0].left_binding.has_value()
            && !join_constraints[0].right_arith_program.has_value()
            && !join_constraints[0].temporal_constraint.has_value();
    }

void BetaConditionNode::set_fact_types(std::string const& right_type,
                                       std::map<std::string, std::string> const& binding_types) {
    if (!fact_types_initialized_) {
        right_fact_type_ = right_type;
        binding_to_fact_type_ = binding_types;
        fact_types_initialized_ = true;
        return;
    }
    if (right_fact_type_ != right_type) {
        right_fact_type_.clear();
    }
    for (auto it = binding_to_fact_type_.begin(); it != binding_to_fact_type_.end();) {
        auto other = binding_types.find(it->first);
        if (other == binding_types.end() || other->second != it->second) {
            it = binding_to_fact_type_.erase(it);
        } else {
            ++it;
        }
    }
}

bool BetaConditionNode::check_join(StatefulSession const& session, Token const& token, Fact const& fact) const {
    g_join_checks.fetch_add(1, std::memory_order_relaxed);
    return execute_rete_predicate(
        join_program_, fact, session.fact_slots_for(&fact), &token, &session.net_mem().fact_slots);
}

namespace {

std::optional<int64_t> try_exact_i64_from_value(ConstraintValue const& v) {
    if (auto const* i = std::get_if<int64_t>(&v)) {
        return *i;
    }
    if (auto const* u = std::get_if<uint64_t>(&v)) {
        if (*u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(*u);
        }
        return std::nullopt;
    }
    if (auto const* d = std::get_if<double>(&v)) {
        if (std::isfinite(*d) && std::trunc(*d) == *d
            && *d >= -9223372036854775808.0 && *d < 9223372036854775808.0) {
            return static_cast<int64_t>(*d);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace

BetaConditionNode::HashKeyLookup BetaConditionNode::lookup_hash_key(
    StatefulSession const& session, Token const& token) const {
    HashKeyLookup out;
    if (!left_hash_key_) return out;
    auto const* fact = token.get_fact_at_depth(left_hash_key_->second);
    if (!fact) return out;
    if (left_hash_slot_ >= 0) {
        if (auto const* slots = session.fact_slots_for(fact)) {
            auto const& s = slots[left_hash_slot_];
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Missing)) return out;
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                out.kind = HashKeyLookup::Kind::Int64;
                out.i64 = s.payload;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
            if (s.raw != nullptr) {
                out.kind = HashKeyLookup::Kind::General;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
        }
    }
    out.owned = fact->get_field(left_hash_key_->first);
    if (!out.owned) return out;
    if (auto const* i = std::get_if<int64_t>(&*out.owned)) {
        out.kind = HashKeyLookup::Kind::Int64;
        out.i64 = *i;
        return out;
    }
    out.kind = HashKeyLookup::Kind::General;
    return out;
}

BetaConditionNode::HashKeyLookup BetaConditionNode::lookup_hash_key(
    StatefulSession const& session, Fact const* fact) const {
    HashKeyLookup out;
    if (!left_hash_key_ || !fact) return out;
    if (right_hash_slot_ >= 0) {
        if (auto const* slots = session.fact_slots_for(fact)) {
            auto const& s = slots[right_hash_slot_];
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Missing)) return out;
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                out.kind = HashKeyLookup::Kind::Int64;
                out.i64 = s.payload;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
            if (s.raw != nullptr) {
                out.kind = HashKeyLookup::Kind::General;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
        }
    }
    out.owned = fact->get_field(right_hash_key_);
    if (!out.owned) return out;
    if (auto const* i = std::get_if<int64_t>(&*out.owned)) {
        out.kind = HashKeyLookup::Kind::Int64;
        out.i64 = *i;
        return out;
    }
    out.kind = HashKeyLookup::Kind::General;
    return out;
}

void BetaConditionNode::propagate_condition_transition(StatefulSession& session,
                                                        TokenWME const* wme,
                                                        size_t old_match_count,
                                                        size_t new_match_count) {
    bool const passed_before = was_passing(old_match_count);
    bool const passes_now = condition_passes(new_match_count);
    if (passed_before && !passes_now) {
        Token token{wme, PropagationType::RETRACT};
        for (auto* child : children_raw) { child->left_activate(session, token); }
    } else if (!passed_before && passes_now) {
        Token token{wme, PropagationType::ASSERT};
        for (auto* child : children_raw) { child->left_activate(session, token); }
    }
}

void BetaConditionNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().beta_condition[mem_slot];

    if (token.type == PropagationType::RETRACT) {
        auto const item = mem.left.find(token.wme);
        if (item != mem.left.end()) {
            if (auto const ik = mem.left_i64_keys.find(token.wme); ik != mem.left_i64_keys.end()) {
                auto bucket = mem.left_i64_index.find(ik->second);
                if (bucket != mem.left_i64_index.end()) {
                    bucket->second.remove(token.wme);
                    if (bucket->second.empty()) mem.left_i64_index.erase(bucket);
                }
                mem.left_i64_keys.erase(ik);
            } else if (auto const key = mem.left_keys.find(token.wme); key != mem.left_keys.end()) {
                auto bucket = mem.left_index.find(key->second);
                if (bucket != mem.left_index.end()) {
                    remove_from_vector(bucket->second, token.wme);
                    if (bucket->second.empty()) mem.left_index.erase(bucket);
                }
                mem.left_keys.erase(key);
            } else {
                remove_from_vector(mem.left_unindexed, token.wme);
            }
            mem.left.erase(item);
            for (auto* child : children_raw) { child->left_activate(session, token); }
        }
        return;
    }

    NetworkMemory::BetaConditionMem::LeftMemoryItem new_item;
    new_item.wme = token.wme;
    auto const key = lookup_hash_key(session, token);

    auto record_match = [&](Fact* fact) {
        if (check_join(session, token, *fact)) {
            new_item.matched_fact_ids.insert(fact->id);
        }
    };

    if (left_hash_key_ && key.kind == HashKeyLookup::Kind::Int64) {
        if (auto const bucket = mem.right_i64_index.find(key.i64); bucket != mem.right_i64_index.end()) {
            if (pure_single_eq_hash_) {
                bucket->second.for_each([&](Fact* fact) {
                    new_item.matched_fact_ids.insert(fact->id);
                });
            } else {
                bucket->second.for_each(record_match);
            }
        }
        if (!mem.right_index.empty()) {
            ConstraintValue const probe(key.i64);
            if (auto const bucket = mem.right_index.find(probe); bucket != mem.right_index.end()) {
                for (auto* fact : bucket->second) record_match(fact);
            }
        }
        for (auto* fact : mem.right_unindexed) record_match(fact);
    } else if (left_hash_key_ && key.kind == HashKeyLookup::Kind::General) {
        ConstraintValue const& val = *key.value_ptr();
        if (auto const bucket = mem.right_index.find(val); bucket != mem.right_index.end()) {
            for (auto* fact : bucket->second) record_match(fact);
        }
        if (!mem.right_i64_index.empty()) {
            if (auto exact = try_exact_i64_from_value(val)) {
                if (auto const bucket = mem.right_i64_index.find(*exact); bucket != mem.right_i64_index.end()) {
                    bucket->second.for_each(record_match);
                }
            }
        }
        for (auto* fact : mem.right_unindexed) record_match(fact);
    } else {
        for (auto const& [fact_id, fact] : mem.right) {
            (void)fact_id;
            record_match(fact);
        }
    }

    auto const match_count = new_item.matched_fact_ids.size();
    mem.left[token.wme] = std::move(new_item);
    if (left_hash_key_ && key.kind == HashKeyLookup::Kind::Int64) {
        mem.left_i64_index[key.i64].push_back(token.wme);
        mem.left_i64_keys.emplace(token.wme, key.i64);
    } else if (left_hash_key_ && key.kind == HashKeyLookup::Kind::General) {
        ConstraintValue const& val = *key.value_ptr();
        mem.left_index[val].push_back(token.wme);
        mem.left_keys.emplace(token.wme, val);
    } else if (left_hash_key_) {
        mem.left_unindexed.push_back(token.wme);
    }

    if (condition_passes(match_count)) {
        for (auto* child : children_raw) { child->left_activate(session, token); }
    }
}

void BetaConditionNode::left_activate_batch(StatefulSession& session, std::vector<Token>& tokens) {
    if (tokens.empty()) return;
    auto& mem = session.net_mem().beta_condition[mem_slot];
    mem.left.reserve(mem.left.size() + tokens.size());
    if (left_hash_key_) {
        mem.left_i64_index.reserve(mem.left_i64_index.size() + tokens.size());
        mem.left_i64_keys.reserve(mem.left_i64_keys.size() + tokens.size());
    }

    std::vector<Token> passing;
    passing.reserve(tokens.size());

    for (auto const& token : tokens) {
        if (token.type == PropagationType::RETRACT) {
            if (!passing.empty()) {
                for (auto* child : children_raw) { child->left_activate_batch(session, passing); }
                passing.clear();
            }
            left_activate(session, token);
            continue;
        }

        NetworkMemory::BetaConditionMem::LeftMemoryItem new_item;
        new_item.wme = token.wme;
        auto const key = lookup_hash_key(session, token);

        auto record_match = [&](Fact* fact) {
            if (check_join(session, token, *fact)) {
                new_item.matched_fact_ids.insert(fact->id);
            }
        };

        if (left_hash_key_ && key.kind == HashKeyLookup::Kind::Int64) {
            if (auto const bucket = mem.right_i64_index.find(key.i64); bucket != mem.right_i64_index.end()) {
                if (pure_single_eq_hash_) {
                    bucket->second.for_each([&](Fact* fact) {
                        new_item.matched_fact_ids.insert(fact->id);
                    });
                } else {
                    bucket->second.for_each(record_match);
                }
            }
            if (!mem.right_index.empty()) {
                ConstraintValue const probe(key.i64);
                if (auto const bucket = mem.right_index.find(probe); bucket != mem.right_index.end()) {
                    for (auto* fact : bucket->second) record_match(fact);
                }
            }
            for (auto* fact : mem.right_unindexed) record_match(fact);
        } else if (left_hash_key_ && key.kind == HashKeyLookup::Kind::General) {
            ConstraintValue const& val = *key.value_ptr();
            if (auto const bucket = mem.right_index.find(val); bucket != mem.right_index.end()) {
                for (auto* fact : bucket->second) record_match(fact);
            }
            if (!mem.right_i64_index.empty()) {
                if (auto exact = try_exact_i64_from_value(val)) {
                    if (auto const bucket = mem.right_i64_index.find(*exact); bucket != mem.right_i64_index.end()) {
                        bucket->second.for_each(record_match);
                    }
                }
            }
            for (auto* fact : mem.right_unindexed) record_match(fact);
        } else {
            for (auto const& [fact_id, fact] : mem.right) {
                (void)fact_id;
                record_match(fact);
            }
        }

        auto const match_count = new_item.matched_fact_ids.size();
        mem.left[token.wme] = std::move(new_item);
        if (left_hash_key_ && key.kind == HashKeyLookup::Kind::Int64) {
            mem.left_i64_index[key.i64].push_back(token.wme);
            mem.left_i64_keys.emplace(token.wme, key.i64);
        } else if (left_hash_key_ && key.kind == HashKeyLookup::Kind::General) {
            ConstraintValue const& val = *key.value_ptr();
            mem.left_index[val].push_back(token.wme);
            mem.left_keys.emplace(token.wme, val);
        } else if (left_hash_key_) {
            mem.left_unindexed.push_back(token.wme);
        }

        if (condition_passes(match_count)) {
            passing.push_back(token);
        }
    }

    if (!passing.empty()) {
        for (auto* child : children_raw) { child->left_activate_batch(session, passing); }
    }
}

void BetaConditionNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().beta_condition[mem_slot];
    if (!fact) return;

    bool const existed = mem.right.find(fact->id) != mem.right.end();
    if (p_type == PropagationType::RETRACT && !existed) return;

    HashKeyLookup old_key;
    if (existed) {
        if (auto const ik = mem.right_i64_keys.find(fact->id); ik != mem.right_i64_keys.end()) {
            old_key.kind = HashKeyLookup::Kind::Int64;
            old_key.i64 = ik->second;
        } else if (auto const gk = mem.right_keys.find(fact->id); gk != mem.right_keys.end()) {
            old_key.kind = HashKeyLookup::Kind::General;
            old_key.owned = gk->second;
        }
    }
    HashKeyLookup const new_key =
        (p_type == PropagationType::RETRACT) ? HashKeyLookup{} : lookup_hash_key(session, fact);

    if (!mem.left.empty()) {
        auto append_candidates = [&](HashKeyLookup const& key,
                                     std::unordered_set<TokenWME const*>& out) {
            if (!left_hash_key_ || key.kind == HashKeyLookup::Kind::Missing) {
                for (auto const& [wme, item] : mem.left) {
                    (void)item;
                    out.insert(wme);
                }
                return;
            }
            if (key.kind == HashKeyLookup::Kind::Int64) {
                if (auto const bucket = mem.left_i64_index.find(key.i64); bucket != mem.left_i64_index.end()) {
                    bucket->second.for_each([&](TokenWME const* wme) { out.insert(wme); });
                }
                if (!mem.left_index.empty()) {
                    ConstraintValue const probe(key.i64);
                    if (auto const bucket = mem.left_index.find(probe); bucket != mem.left_index.end()) {
                        out.insert(bucket->second.begin(), bucket->second.end());
                    }
                }
            } else {
                ConstraintValue const& val = *key.value_ptr();
                if (auto const bucket = mem.left_index.find(val); bucket != mem.left_index.end()) {
                    out.insert(bucket->second.begin(), bucket->second.end());
                }
                if (!mem.left_i64_index.empty()) {
                    if (auto exact = try_exact_i64_from_value(val)) {
                        if (auto const bucket = mem.left_i64_index.find(*exact); bucket != mem.left_i64_index.end()) {
                            bucket->second.for_each([&](TokenWME const* wme) { out.insert(wme); });
                        }
                    }
                }
            }
            out.insert(mem.left_unindexed.begin(), mem.left_unindexed.end());
        };

        std::unordered_set<TokenWME const*> old_candidates;
        std::unordered_set<TokenWME const*> new_candidates;
        if (existed) append_candidates(old_key, old_candidates);
        if (p_type != PropagationType::RETRACT) append_candidates(new_key, new_candidates);
        auto affected = old_candidates;
        affected.insert(new_candidates.begin(), new_candidates.end());

        for (auto const* wme : affected) {
            auto item_it = mem.left.find(wme);
            if (item_it == mem.left.end()) continue;
            auto& item = item_it->second;
            size_t const old_match_count = item.matched_fact_ids.size();
            if (existed) item.matched_fact_ids.erase(fact->id);
            if (p_type != PropagationType::RETRACT && new_candidates.contains(wme)) {
                Token token{item.wme, PropagationType::ASSERT};
                if (check_join(session, token, *fact)) {
                    item.matched_fact_ids.insert(fact->id);
                }
            }
            propagate_condition_transition(session, item.wme, old_match_count,
                                           item.matched_fact_ids.size());
        }
    }

    if (existed) {
        if (old_key.kind == HashKeyLookup::Kind::Int64) {
            auto bucket = mem.right_i64_index.find(old_key.i64);
            if (bucket != mem.right_i64_index.end()) {
                bucket->second.remove(fact);
                if (bucket->second.empty()) mem.right_i64_index.erase(bucket);
            }
            mem.right_i64_keys.erase(fact->id);
        } else if (old_key.kind == HashKeyLookup::Kind::General) {
            auto bucket = mem.right_index.find(*old_key.value_ptr());
            if (bucket != mem.right_index.end()) {
                remove_from_vector(bucket->second, fact);
                if (bucket->second.empty()) mem.right_index.erase(bucket);
            }
            mem.right_keys.erase(fact->id);
        } else if (left_hash_key_) {
            remove_from_vector(mem.right_unindexed, fact);
        }
    }

    if (p_type == PropagationType::RETRACT) {
        mem.right.erase(fact->id);
    } else {
        mem.right[fact->id] = fact;
        if (left_hash_key_ && new_key.kind == HashKeyLookup::Kind::Int64) {
            mem.right_i64_index[new_key.i64].push_back(fact);
            mem.right_i64_keys.emplace(fact->id, new_key.i64);
        } else if (left_hash_key_ && new_key.kind == HashKeyLookup::Kind::General) {
            ConstraintValue const& val = *new_key.value_ptr();
            mem.right_index[val].push_back(fact);
            mem.right_keys.emplace(fact->id, val);
        } else if (left_hash_key_) {
            mem.right_unindexed.push_back(fact);
        }
    }
}

void BetaConditionNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    if (p_type == PropagationType::ASSERT) {
        auto& mem = session.net_mem().beta_condition[mem_slot];
        mem.right.reserve(mem.right.size() + facts.size());
        if (left_hash_key_) {
            mem.right_i64_index.reserve(mem.right_i64_index.size() + facts.size());
            mem.right_i64_keys.reserve(mem.right_i64_keys.size() + facts.size());
        }
        if (mem.left.empty()) {
            for (auto* fact : facts) {
                if (!fact) continue;
                mem.right[fact->id] = fact;
                if (left_hash_key_) {
                    auto const key = lookup_hash_key(session, fact);
                    if (key.kind == HashKeyLookup::Kind::Int64) {
                        mem.right_i64_index[key.i64].push_back(fact);
                        mem.right_i64_keys.emplace(fact->id, key.i64);
                    } else if (key.kind == HashKeyLookup::Kind::General) {
                        ConstraintValue const& val = *key.value_ptr();
                        mem.right_index[val].push_back(fact);
                        mem.right_keys.emplace(fact->id, val);
                    } else {
                        mem.right_unindexed.push_back(fact);
                    }
                }
            }
            return;
        }
    }
    for (auto* fact : facts) right_activate(session, fact, p_type);
}

void BetaConditionNode::right_activate_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().beta_condition[mem_slot];
    mem.pending_facts.push_back(fact);
    mem.dirty = true;
    session.mark_pending_deferred();
}

void BetaConditionNode::right_activate_batch_deferred(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().beta_condition[mem_slot];
    mem.pending_facts.insert(mem.pending_facts.end(), facts.begin(), facts.end());
    mem.dirty = true;
    session.mark_pending_deferred();
}

bool BetaConditionNode::flush_pending(StatefulSession& session) {
    auto& mem = session.net_mem().beta_condition[mem_slot];
    if (!mem.dirty) return false;
    mem.dirty = false;
    auto pending = std::move(mem.pending_facts);
    mem.pending_facts.clear();
    right_activate_batch(session, pending, PropagationType::ASSERT);
    return true;
}

// --- BaseJoinNode ---
BaseJoinNode::BaseJoinNode(NodeKind k,
                           std::vector<ParsedConstraint> joins,
                           std::map<std::string, int> bindings,
                           std::map<std::string, std::string> scalar_binding_fields,
                           std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates) :
    ReteNode(k),
    join_constraints_(std::move(joins)),
    binding_to_token_idx_(std::move(bindings)),
    scalar_binding_to_field_(std::move(scalar_binding_fields)),
    runtime_predicates_(std::move(runtime_predicates)) {}

void BaseJoinNode::set_fact_types(std::string const& right_type,
                                  std::map<std::string, std::string> const& binding_types) {
    if (!fact_types_initialized_) {
        right_fact_type_ = right_type;
        binding_to_fact_type_ = binding_types;
        fact_types_initialized_ = true;
        return;
    }
    if (right_fact_type_ != right_type) {
        right_fact_type_.clear();
    }
    for (auto it = binding_to_fact_type_.begin(); it != binding_to_fact_type_.end();) {
        auto other = binding_types.find(it->first);
        if (other == binding_types.end() || other->second != it->second) {
            it = binding_to_fact_type_.erase(it);
        } else {
            ++it;
        }
    }
}

bool BaseJoinNode::check_join(StatefulSession const& session, Token const& token, Fact const& fact) const {
    g_join_checks.fetch_add(1, std::memory_order_relaxed);
    return execute_rete_predicate(
        join_program_, fact, session.fact_slots_for(&fact), &token, &session.net_mem().fact_slots);
}

void BaseJoinNode::propagate_assert(StatefulSession& session, Token const& token, Fact* fact,
                                    ChildMap& left_to_children) {
    auto new_wme = session.get_or_create_wme(token.wme, fact);
    left_to_children[token.wme].push_back(new_wme);
    Token new_token{new_wme, PropagationType::ASSERT};
    for (auto* c : children_raw) { c->left_activate(session, new_token); }
}

void BaseJoinNode::propagate_retract(StatefulSession& session, TokenWME const* wme, Fact* fact,
                                     ChildMap& left_to_children) {
    auto it_left = left_to_children.find(wme);
    if (it_left == left_to_children.end()) return;

    TokenWME const* child_to_retract = nullptr;
    for (auto const& child_wme : it_left->second) {
        if (child_wme->fact->id == fact->id) {
            child_to_retract = child_wme;
            break;
        }
    }

    if (child_to_retract) {
        Token retract_token{child_to_retract, PropagationType::RETRACT};
        for (auto* c : children_raw) { c->left_activate(session, retract_token); }
        remove_from_vector(it_left->second, child_to_retract);
        if (it_left->second.empty()) left_to_children.erase(it_left);

        // Invalidate WME cache so that subsequent ASSERT can create a fresh WME
        session.invalidate_wme_cache(child_to_retract->hash);
    }
}
