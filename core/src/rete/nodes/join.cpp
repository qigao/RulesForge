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
#include <cstring>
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
    dispatch_alpha_router_single(alpha_router_, session, fact, session.fact_slots_for(fact), p_type);
}

void EntryPointNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    std::vector<FactSlot const*> slots;
    slots.reserve(facts.size());
    for (auto* fact : facts) {
        slots.push_back(session.fact_slots_for(fact));
    }
    dispatch_alpha_router_batch(alpha_router_, session, facts, slots, p_type);
}

void EntryPointNode::right_activate_with_slots(StatefulSession& session,
                                               Fact* fact,
                                               FactSlot const* slots,
                                               PropagationType p_type) {
    if (!fact) return;
    dispatch_alpha_router_single(alpha_router_, session, fact, slots, p_type);
}

void EntryPointNode::right_activate_batch_with_slots(StatefulSession& session,
                                                     std::vector<Fact*>& facts,
                                                     std::vector<FactSlot const*> const& fact_slots,
                                                     PropagationType p_type) {
    if (facts.empty()) return;
    dispatch_alpha_router_batch(alpha_router_, session, facts, fact_slots, p_type);
}

void EntryPointNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Entry Point (" << id << ")\", shape=house, style=filled, fillcolor=yellow];";
}

// --- HashedJoinNode ---
HashedJoinNode::HashedJoinNode(std::vector<ParsedConstraint> joins,
                               LhsBindingLayout bindings,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates,
                               LhsFieldAccess left_hash_key, LhsFieldAccess right_hash_key) :
    BaseJoinNode(NodeKind::HashedJoin,
                 std::move(joins),
                 std::move(bindings),
                 std::move(runtime_predicates)),
    left_hash_key_(std::move(left_hash_key)), right_hash_key_(std::move(right_hash_key)) {}

namespace {

inline bool try_read_native_i64_join_key(FieldDescriptor const* fd, Fact const& fact,
                                         int64_t& out) noexcept {
    if (!fd || !fd->is_native_inline || !fact.is_native_backed() ||
        !fact.is_field_present(fd->index)) {
        return false;
    }
    auto const* ptr = static_cast<uint8_t const*>(fact.native_payload) + fd->byte_offset;
    if (fd->cmeta_kind == CMETA_DATA_SINT) {
        if (fd->bit_width == 8) { int8_t t; std::memcpy(&t, ptr, 1); out = t; return true; }
        if (fd->bit_width == 16) { int16_t t; std::memcpy(&t, ptr, 2); out = t; return true; }
        if (fd->bit_width == 32) { int32_t t; std::memcpy(&t, ptr, 4); out = t; return true; }
        std::memcpy(&out, ptr, 8);
        return true;
    }
    if (fd->cmeta_kind == CMETA_DATA_UINT && fd->bit_width < 64) {
        if (fd->bit_width == 8) { uint8_t t; std::memcpy(&t, ptr, 1); out = t; return true; }
        if (fd->bit_width == 16) { uint16_t t; std::memcpy(&t, ptr, 2); out = t; return true; }
        uint32_t t; std::memcpy(&t, ptr, 4); out = static_cast<int64_t>(t); return true;
    }
    return false;
}

inline std::optional<int64_t> try_exact_i64_join_value(ConstraintValue const& v) noexcept {
    if (auto const* i = std::get_if<int64_t>(&v)) return *i;
    if (auto const* u = std::get_if<uint64_t>(&v)) {
        if (*u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return static_cast<int64_t>(*u);
        }
        return std::nullopt;
    }
    if (auto const* d = std::get_if<double>(&v)) {
        if (std::isfinite(*d) && std::trunc(*d) == *d &&
            *d >= -9223372036854775808.0 && *d < 9223372036854775808.0) {
            return static_cast<int64_t>(*d);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace

HashedJoinNode::JoinKeyLookup HashedJoinNode::lookup_key(StatefulSession const& session, Token const& token) const {
    JoinKeyLookup out;
    auto const* fact_at_depth = token.get_fact_at_depth(*left_hash_key_.token_depth);
    if (!fact_at_depth) return out;
    if (try_read_native_i64_join_key(left_native_field_, *fact_at_depth, out.i64)) {
        out.kind = JoinKeyLookup::Kind::Int64;
        return out;
    }
    if (left_hash_slot_ >= 0 && !(left_native_field_ && fact_at_depth->is_native_backed())) {
        if (auto const* slots = session.fact_slots_for(fact_at_depth)) {
            auto const& s = slots[left_hash_slot_];
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Missing)) return out;
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                out.kind = JoinKeyLookup::Kind::Int64;
                out.i64 = s.payload;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
            if (s.raw != nullptr) {
                out.kind = JoinKeyLookup::Kind::General;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
        }
    }
    out.owned = read_lhs_field(left_hash_key_, nullptr, &token);
    if (!out.owned) return out;
    if (auto const* i = std::get_if<int64_t>(&*out.owned)) {
        out.kind = JoinKeyLookup::Kind::Int64;
        out.i64 = *i;
        return out;
    }
    out.kind = JoinKeyLookup::Kind::General;
    return out;
}

HashedJoinNode::JoinKeyLookup HashedJoinNode::lookup_key(StatefulSession const& session, Fact const* fact) const {
    JoinKeyLookup out;
    if (!fact) return out;
    if (try_read_native_i64_join_key(right_native_field_, *fact, out.i64)) {
        out.kind = JoinKeyLookup::Kind::Int64;
        return out;
    }
    if (right_hash_slot_ >= 0 && !(right_native_field_ && fact->is_native_backed())) {
        if (auto const* slots = session.fact_slots_for(fact)) {
            auto const& s = slots[right_hash_slot_];
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Missing)) return out;
            if (s.kind == static_cast<int64_t>(ReteSlotKind::Int64)) {
                out.kind = JoinKeyLookup::Kind::Int64;
                out.i64 = s.payload;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
            if (s.raw != nullptr) {
                out.kind = JoinKeyLookup::Kind::General;
                out.ptr = static_cast<ConstraintValue const*>(s.raw);
                return out;
            }
        }
    }
    out.owned = read_lhs_field(right_hash_key_, fact, nullptr);
    if (!out.owned) return out;
    if (auto const* i = std::get_if<int64_t>(&*out.owned)) {
        out.kind = JoinKeyLookup::Kind::Int64;
        out.i64 = *i;
        return out;
    }
    out.kind = JoinKeyLookup::Kind::General;
    return out;
}

void HashedJoinNode::left_activate(StatefulSession& session, Token const& token) {
    if (session.maybe_stage_left_for_segment(*this, token)) return;
    auto& mem = session.net_mem().hashed_join[mem_slot];

    if (token.type != PropagationType::ASSERT) {
        if (auto ik = mem.left_i64_keys.find(token.wme); ik != mem.left_i64_keys.end()) {
            int64_t const key = ik->second;
            mem.left_i64_keys.erase(ik);
            if (auto bucket = mem.left_i64.find(key); bucket != mem.left_i64.end()) {
                bucket->second.remove(token.wme);
                if (bucket->second.empty()) mem.left_i64.erase(bucket);
            }
            if (auto right = mem.right_i64.find(key); right != mem.right_i64.end()) {
                right->second.for_each([&](Fact* fact) {
                    propagate_retract(session, token.wme, fact, mem.left_to_children);
                });
            }
            if (!mem.right.empty()) {
                ConstraintValue const probe(key);
                if (auto right = mem.right.find(probe); right != mem.right.end()) {
                    for (auto* fact : right->second) {
                        propagate_retract(session, token.wme, fact, mem.left_to_children);
                    }
                }
            }
        } else {
            auto previous = mem.left_keys.extract(token.wme);
            if (!previous.empty()) {
                auto const& key = previous.mapped();
                auto bucket = mem.left.find(key);
                if (bucket != mem.left.end()) {
                    remove_from_vector(bucket->second, token.wme);
                    if (bucket->second.empty()) mem.left.erase(bucket);
                }
                if (auto right = mem.right.find(key); right != mem.right.end()) {
                    for (auto* fact : right->second)
                        propagate_retract(session, token.wme, fact, mem.left_to_children);
                }
                if (!mem.right_i64.empty()) {
                    if (auto exact = try_exact_i64_join_value(key)) {
                        if (auto right = mem.right_i64.find(*exact); right != mem.right_i64.end()) {
                            right->second.for_each([&](Fact* fact) {
                                propagate_retract(session, token.wme, fact, mem.left_to_children);
                            });
                        }
                    }
                }
            }
        }
        if (token.type == PropagationType::RETRACT) return;
    }

    auto const key = lookup_key(session, token);
    if (key.kind == JoinKeyLookup::Kind::Missing) return;

    if (key.kind == JoinKeyLookup::Kind::Int64) {
        mem.left_i64_keys.emplace(token.wme, key.i64);
        mem.left_i64[key.i64].push_back(token.wme);
        if (auto it_right = mem.right_i64.find(key.i64); it_right != mem.right_i64.end()) {
            it_right->second.for_each([&](Fact* fact) {
                if (check_join(session, token, *fact)) {
                    propagate_assert(session, token, fact, mem.left_to_children);
                }
            });
        }
        if (!mem.right.empty()) {
            ConstraintValue const probe(key.i64);
            if (auto it_right = mem.right.find(probe); it_right != mem.right.end()) {
                for (auto* fact : it_right->second) {
                    if (check_join(session, token, *fact)) {
                        propagate_assert(session, token, fact, mem.left_to_children);
                    }
                }
            }
        }
        return;
    }

    ConstraintValue const& val = *key.value_ptr();
    mem.left_keys.emplace(token.wme, val);
    mem.left[val].push_back(token.wme);
    if (auto it_right = mem.right.find(val); it_right != mem.right.end()) {
        for (auto const& fact : it_right->second) {
            if (check_join(session, token, *fact)) {
                propagate_assert(session, token, fact, mem.left_to_children);
            }
        }
    }
    if (!mem.right_i64.empty()) {
        if (auto exact = try_exact_i64_join_value(val)) {
            if (auto it_right = mem.right_i64.find(*exact); it_right != mem.right_i64.end()) {
                it_right->second.for_each([&](Fact* fact) {
                    if (check_join(session, token, *fact)) {
                        propagate_assert(session, token, fact, mem.left_to_children);
                    }
                });
            }
        }
    }
}

void HashedJoinNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (!fact) return;
    if (session.maybe_stage_right(*this, fact, p_type)) return;
    auto& mem = session.net_mem().hashed_join[mem_slot];

    // Use the admitted key even when the new field is missing or changed.
    // Remove the old index membership and matches before reading the new key.
    if (p_type != PropagationType::ASSERT) {
        if (auto ik = mem.right_i64_keys.find(fact->id); ik != mem.right_i64_keys.end()) {
            int64_t const key = ik->second;
            mem.right_i64_keys.erase(ik);
            if (auto bucket = mem.right_i64.find(key); bucket != mem.right_i64.end()) {
                bucket->second.remove(fact);
                if (bucket->second.empty()) mem.right_i64.erase(bucket);
            }
            if (auto left = mem.left_i64.find(key); left != mem.left_i64.end()) {
                left->second.for_each([&](TokenWME const* wme) {
                    propagate_retract(session, wme, fact, mem.left_to_children);
                });
            }
            if (!mem.left.empty()) {
                ConstraintValue const probe(key);
                if (auto left = mem.left.find(probe); left != mem.left.end()) {
                    for (auto* wme : left->second)
                        propagate_retract(session, wme, fact, mem.left_to_children);
                }
            }
        } else {
            auto previous = mem.right_keys.extract(fact->id);
            if (!previous.empty()) {
                auto const& key = previous.mapped();
                auto bucket = mem.right.find(key);
                if (bucket != mem.right.end()) {
                    remove_from_vector(bucket->second, fact);
                    if (bucket->second.empty()) mem.right.erase(bucket);
                }
                if (auto left = mem.left.find(key); left != mem.left.end()) {
                    for (auto* wme : left->second)
                        propagate_retract(session, wme, fact, mem.left_to_children);
                }
                if (!mem.left_i64.empty()) {
                    if (auto exact = try_exact_i64_join_value(key)) {
                        if (auto left = mem.left_i64.find(*exact); left != mem.left_i64.end()) {
                            left->second.for_each([&](TokenWME const* wme) {
                                propagate_retract(session, wme, fact, mem.left_to_children);
                            });
                        }
                    }
                }
            }
        }
        if (p_type == PropagationType::RETRACT) return;
    }

    auto const key = lookup_key(session, fact);
    if (key.kind == JoinKeyLookup::Kind::Missing) return;

    if (key.kind == JoinKeyLookup::Kind::Int64) {
        mem.right_i64_keys.emplace(fact->id, key.i64);
        mem.right_i64[key.i64].push_back(fact);
        if (auto it_left = mem.left_i64.find(key.i64); it_left != mem.left_i64.end()) {
            it_left->second.for_each([&](TokenWME const* wme) {
                Token token{wme, PropagationType::ASSERT};
                if (check_join(session, token, *fact)) {
                    propagate_assert(session, token, fact, mem.left_to_children);
                }
            });
        }
        if (!mem.left.empty()) {
            ConstraintValue const probe(key.i64);
            if (auto it_left = mem.left.find(probe); it_left != mem.left.end()) {
                for (auto const& wme : it_left->second) {
                    Token token{wme, PropagationType::ASSERT};
                    if (check_join(session, token, *fact)) {
                        propagate_assert(session, token, fact, mem.left_to_children);
                    }
                }
            }
        }
        return;
    }

    ConstraintValue const& val = *key.value_ptr();
    mem.right_keys.emplace(fact->id, val);
    mem.right[val].push_back(fact);
    if (auto it_left = mem.left.find(val); it_left != mem.left.end()) {
        for (auto const& wme : it_left->second) {
            Token token{wme, PropagationType::ASSERT};
            if (check_join(session, token, *fact)) {
                propagate_assert(session, token, fact, mem.left_to_children);
            }
        }
    }
    if (!mem.left_i64.empty()) {
        if (auto exact = try_exact_i64_join_value(val)) {
            if (auto it_left = mem.left_i64.find(*exact); it_left != mem.left_i64.end()) {
                it_left->second.for_each([&](TokenWME const* wme) {
                    Token token{wme, PropagationType::ASSERT};
                    if (check_join(session, token, *fact)) {
                        propagate_assert(session, token, fact, mem.left_to_children);
                    }
                });
            }
        }
    }
}

void HashedJoinNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    if (session.maybe_stage_right_batch(*this, facts, p_type)) return;
    if (p_type != PropagationType::ASSERT) {
        for (auto* fact : facts) right_activate(session, fact, p_type);
        return;
    }
    auto& mem = session.net_mem().hashed_join[mem_slot];

    // Fast native-key batch indexing (zero ConstraintValue copy for Int64 keys).
    FlatHashMap<int64_t, SmallPtrList<Fact*>> i64_batch;
    std::unordered_map<ConstraintValue, std::vector<Fact*>, ConstraintValueHasher, ConstraintValueEquals> gen_batch;
    mem.right_i64_keys.reserve(mem.right_i64_keys.size() + facts.size());
    mem.right_i64.reserve(mem.right_i64.size() + facts.size());

    for (auto* fact : facts) {
        if (!fact) continue;
        auto const key = lookup_key(session, fact);
        if (key.kind == JoinKeyLookup::Kind::Missing) continue;
        if (key.kind == JoinKeyLookup::Kind::Int64) {
            mem.right_i64_keys.emplace(fact->id, key.i64);
            mem.right_i64[key.i64].push_back(fact);
            i64_batch[key.i64].push_back(fact);
        } else {
            ConstraintValue const& val = *key.value_ptr();
            mem.right_keys.emplace(fact->id, val);
            mem.right[val].push_back(fact);
            gen_batch[val].push_back(fact);
        }
    }

    auto emit_pair = [&](Token const& token, Fact* fact) {
        if (check_join(session, token, *fact)) {
            auto new_wme = session.create_wme_uncached(token.wme, fact);
            mem.left_to_children[token.wme].push_back(new_wme);
            Token new_token{new_wme, PropagationType::ASSERT};
            for (auto* c : children_raw) { c->left_activate(session, new_token); }
        }
    };

    for (auto const& [key, keyed_facts] : i64_batch) {
        if (auto it_left = mem.left_i64.find(key); it_left != mem.left_i64.end()) {
            it_left->second.for_each([&](TokenWME const* wme) {
                Token token{wme, PropagationType::ASSERT};
                keyed_facts.for_each([&](Fact* fact) { emit_pair(token, fact); });
            });
        }
        if (!mem.left.empty()) {
            ConstraintValue const probe(key);
            if (auto it_left = mem.left.find(probe); it_left != mem.left.end()) {
                for (auto const& wme : it_left->second) {
                    Token token{wme, PropagationType::ASSERT};
                    keyed_facts.for_each([&](Fact* fact) { emit_pair(token, fact); });
                }
            }
        }
    }

    for (auto const& [key, keyed_facts] : gen_batch) {
        if (auto it_left = mem.left.find(key); it_left != mem.left.end()) {
            for (auto const& wme : it_left->second) {
                Token token{wme, PropagationType::ASSERT};
                for (auto* fact : keyed_facts) emit_pair(token, fact);
            }
        }
        if (!mem.left_i64.empty()) {
            if (auto exact = try_exact_i64_join_value(key)) {
                if (auto it_left = mem.left_i64.find(*exact); it_left != mem.left_i64.end()) {
                    it_left->second.for_each([&](TokenWME const* wme) {
                        Token token{wme, PropagationType::ASSERT};
                        for (auto* fact : keyed_facts) emit_pair(token, fact);
                    });
                }
            }
        }
    }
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
                                           LhsBindingLayout bindings,
                                           std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates) :
    BaseJoinNode(NodeKind::CrossProductJoin, std::move(joins), std::move(bindings),
                 std::move(runtime_predicates)) {}

void CrossProductJoinNode::left_activate(StatefulSession& session, Token const& token) {
    if (session.maybe_stage_left_for_segment(*this, token)) return;
    auto& mem = session.net_mem().cross_product_join[mem_slot];
    if (token.type == PropagationType::RETRACT) {
        if (mem.left.erase(token.wme) > 0) {
            for (auto const& [fact_id, fact] : mem.right) { propagate_retract(session, token.wme, fact, mem.left_to_children); }
        }
        return;
    }

    bool const unconstrained = is_unconstrained();
    mem.left[token.wme] = token.wme;
    for (auto const& [fact_id, fact] : mem.right) {
        if (unconstrained || check_join(session, token, *fact)) {
            propagate_assert(session, token, fact, mem.left_to_children);
        }
    }
}

void CrossProductJoinNode::right_activate(StatefulSession& session, Fact* fact,
                                          PropagationType p_type) {
    if (!fact) return;
    if (session.maybe_stage_right(*this, fact, p_type)) return;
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

    bool const unconstrained = is_unconstrained();
    mem.right[fact->id] = fact;
    for (auto const& [ptr, wme] : mem.left) {
        Token token{wme, PropagationType::ASSERT};
        if (unconstrained || check_join(session, token, *fact)) {
            propagate_assert(session, token, fact, mem.left_to_children);
        }
    }
}

void CrossProductJoinNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (facts.empty()) return;
    if (session.maybe_stage_right_batch(*this, facts, p_type)) return;
    auto& mem = session.net_mem().cross_product_join[mem_slot];

    // Store all facts into right memory first
    mem.right.reserve(mem.right.size() + facts.size());
    for (auto& fact : facts) {
        mem.right[fact->id] = fact;
    }

    bool const unconstrained = is_unconstrained();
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
                 LhsBindingLayout const& bindings,
                 std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_) :
    BetaConditionNode(NodeKind::Not,
                      joins,
                      bindings,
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
                       LhsBindingLayout const& bindings,
                       std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_) :
    BetaConditionNode(NodeKind::Exists,
                      joins,
                      bindings,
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
