#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "rete/nodes/query.hpp"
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

// --- TerminalNode ---
TerminalNode::TerminalNode(ParsedRule const& r, rulesforge::RhsBindingLayout b) :
    ReteNode(NodeKind::Terminal), rule_name(r.name), cached_rule_(&r), rhs_bindings_(std::move(b)) {}

void TerminalNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().terminal[mem_slot];
    auto wme_ptr = token.wme;
    auto const* rule = cached_rule_;

    if (token.type == PropagationType::RETRACT) {
        if (auto entry = mem.memory.find(wme_ptr); entry != mem.memory.end()) {
            session.remove_activation(entry->second);
            mem.memory.erase(entry);
            for (auto& listener : session.get_listeners()) {
                listener->on_activation_retracted(rule->name, token.get_facts());
            }
        }
        session.logical_retract(wme_ptr);
    } else if (token.type == PropagationType::ASSERT) {
        auto [it, inserted] = mem.memory.try_emplace(wme_ptr, 0);
        if (inserted) {
            size_t hash = session.allocate_activation_id();
            it->second = hash;
            Activation activation{rule, token, hash, &rhs_bindings_};
            session.add_activation(activation);
            // Notify listeners about creation
            auto& listeners = session.get_listeners();
            if (!listeners.empty()) {
                for (auto& listener : listeners) {
                    listener->on_activation_created(rule->name, token.get_facts());
                }
            }
            if (rule->auto_focus && rule->agenda_group) {
                session.set_focus(*rule->agenda_group);
            }
        }
    }
}

void TerminalNode::left_activate_batch(StatefulSession& session, std::vector<Token>& tokens) {
    if (tokens.empty()) return;

    auto& mem = session.net_mem().terminal[mem_slot];
    auto const* rule = cached_rule_;

    // PHREAK: pre-reserve memory for batch insert
    mem.memory.reserve(mem.memory.size() + tokens.size());

    auto& listeners = session.get_listeners();
    bool const has_listeners = !listeners.empty();
    bool added_any = false;

    for (auto& token : tokens) {
        auto wme_ptr = token.wme;

        if (token.type == PropagationType::RETRACT) {
            if (auto entry = mem.memory.find(wme_ptr); entry != mem.memory.end()) {
                session.remove_activation(entry->second);
                mem.memory.erase(entry);
                if (has_listeners) {
                    for (auto& listener : listeners) {
                        listener->on_activation_retracted(rule->name, token.get_facts());
                    }
                }
            }
            session.logical_retract(wme_ptr);
        } else if (token.type == PropagationType::ASSERT) {
            auto [it, inserted] = mem.memory.try_emplace(wme_ptr, 0);
            if (inserted) {
                size_t hash = session.allocate_activation_id();
                it->second = hash;
                session.add_activation(Activation{rule, token, hash, &rhs_bindings_});
                added_any = true;
                if (has_listeners) {
                    for (auto& listener : listeners) {
                        listener->on_activation_created(rule->name, token.get_facts());
                    }
                }
            }
        }
    }

    if (added_any && rule->auto_focus && rule->agenda_group) {
        session.set_focus(*rule->agenda_group);
    }
}

void TerminalNode::right_activate_direct(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (!fact) return;
    auto& mem = session.net_mem().terminal[mem_slot];
    auto const* rule = cached_rule_;
    auto& listeners = session.get_listeners();
    bool const has_listeners = !listeners.empty();

    auto retract_existing = [&]() {
        if (auto entry = mem.direct_memory.find(fact->id); entry != mem.direct_memory.end()) {
            size_t const act_id = entry->second.activation_id;
            TokenWME const* wme = entry->second.wme;
            mem.direct_memory.erase(entry);
            session.remove_activation(act_id);
            if (has_listeners && wme) {
                Token tok{wme, PropagationType::RETRACT};
                for (auto& listener : listeners) {
                    listener->on_activation_retracted(rule->name, tok.get_facts());
                }
            }
            if (wme) {
                session.logical_retract(wme);
            }
        }
    };

    if (p_type == PropagationType::RETRACT) {
        retract_existing();
        return;
    }
    if (p_type == PropagationType::MODIFY) {
        retract_existing();
    }

    auto [it, inserted] = mem.direct_memory.try_emplace(fact->id);
    if (inserted) {
        TokenWME const* wme = session.create_wme_uncached(session.get_dummy_wme(), fact);
        size_t const hash = session.allocate_activation_id();
        it->second.activation_id = hash;
        it->second.wme = wme;
        Token tok{wme, PropagationType::ASSERT};
        session.add_activation(Activation{rule, tok, hash, &rhs_bindings_});
        if (has_listeners) {
            for (auto& listener : listeners) {
                listener->on_activation_created(rule->name, tok.get_facts());
            }
        }
        if (rule->auto_focus && rule->agenda_group) {
            session.set_focus(*rule->agenda_group);
        }
    }
}

void TerminalNode::right_activate_direct_batch(StatefulSession& session, std::span<Fact* const> facts) {
    if (facts.empty()) return;
    auto& mem = session.net_mem().terminal[mem_slot];
    auto const* rule = cached_rule_;
    auto& listeners = session.get_listeners();
    bool const has_listeners = !listeners.empty();
    TokenWME const* dummy = session.get_dummy_wme();

    mem.direct_memory.reserve(mem.direct_memory.size() + facts.size());
    bool added_any = false;
    for (Fact* fact : facts) {
        auto [it, inserted] = mem.direct_memory.try_emplace(fact->id);
        if (inserted) {
            TokenWME const* wme = session.create_wme_uncached(dummy, fact);
            size_t const hash = session.allocate_activation_id();
            it->second.activation_id = hash;
            it->second.wme = wme;
            Token tok{wme, PropagationType::ASSERT};
            session.add_activation(Activation{rule, tok, hash, &rhs_bindings_});
            added_any = true;
            if (has_listeners) {
                for (auto& listener : listeners) {
                    listener->on_activation_created(rule->name, tok.get_facts());
                }
            }
        }
    }
    if (added_any && rule->auto_focus && rule->agenda_group) {
        session.set_focus(*rule->agenda_group);
    }
}

void TerminalNode::right_activate_direct_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (p_type != PropagationType::ASSERT) {
        right_activate_direct(session, fact, p_type);
        return;
    }
    auto& mem = session.net_mem().terminal[mem_slot];
    mem.pending_facts.push_back(fact);
    mem.dirty = true;
    session.mark_pending_deferred();
}

void TerminalNode::right_activate_direct_batch_deferred(StatefulSession& session,
                                                        std::span<Fact* const> facts,
                                                        PropagationType p_type) {
    if (p_type != PropagationType::ASSERT) {
        for (Fact* fact : facts) {
            right_activate_direct(session, fact, p_type);
        }
        return;
    }
    auto& mem = session.net_mem().terminal[mem_slot];
    mem.pending_facts.insert(mem.pending_facts.end(), facts.begin(), facts.end());
    mem.dirty = true;
    session.mark_pending_deferred();
}

bool TerminalNode::flush_pending(StatefulSession& session) {
    auto& mem = session.net_mem().terminal[mem_slot];
    if (!mem.dirty) return false;
    mem.dirty = false;
    auto pending = std::move(mem.pending_facts);
    mem.pending_facts.clear();
    right_activate_direct_batch(session, pending);
    return true;
}

void TerminalNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"TerminalNode (" << id << ")\\nRule: " << rule_name
       << "\", shape=box, style=filled, fillcolor=lightgreen, peripheries=2];";
}

QueryTerminalNode::QueryTerminalNode(std::vector<Column> columns)
    : ReteNode(NodeKind::QueryTerminal), columns_(std::move(columns)) {}

void QueryTerminalNode::left_activate(StatefulSession& session, Token const& token) {
    auto& results = session.net_mem().query_terminal[mem_slot].results;
    if (token.type == PropagationType::ASSERT) {
        results.insert_or_assign(token.wme, token);
    } else {
        results.erase(token.wme);
    }
}

std::map<TokenWME const*, Token> const& QueryTerminalNode::get_results(StatefulSession const& session) const {
    return session.net_mem().query_terminal[mem_slot].results;
}

void QueryTerminalNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Query Terminal (" << id << ")\\n";
    bool first = true;
    for (auto const& column : columns_) {
        if (!first) os << ", ";
        os << column.name << "->" << column.depth;
        first = false;
    }
    os << "\", shape=Mdiamond, style=filled, fillcolor=lemonchiffon, peripheries=2];";
}

QueryInputNode::QueryInputNode(std::vector<Parameter> parameters)
    : ReteNode(NodeKind::QueryInput), parameters_(std::move(parameters)) {}

void QueryInputNode::left_activate(StatefulSession& session, Token const& token) {
    for (auto* child : children_raw) child->left_activate(session, token);
}

void QueryInputNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Query Input (" << id
       << ")\", shape=invhouse, style=filled, fillcolor=yellow];";
}

namespace {

using QueryCallRow = NetworkMemory::QueryCallMem::Row;

std::size_t hash_query_row(std::vector<QueryValue> const& values) {
    std::size_t hash = 0;
    for (auto const& cell : values) {
        auto const* fact = std::get_if<Fact*>(&cell);
        auto cell_hash = fact ? std::hash<Fact*>{}(*fact)
                              : ConstraintValueHasher{}(std::get<ConstraintValue>(cell));
        hash ^= cell_hash + 0x9e3779b9u + (hash << 6) + (hash >> 2);
    }
    return hash;
}

bool equal_query_rows(std::vector<QueryValue> const& a, std::vector<QueryValue> const& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](auto const& lhs, auto const& rhs) {
        if (lhs.index() != rhs.index()) return false;
        if (auto const* fact = std::get_if<Fact*>(&lhs)) return *fact == std::get<Fact*>(rhs);
        return ConstraintValueEquals{}(std::get<ConstraintValue>(lhs), std::get<ConstraintValue>(rhs));
    });
}

void retract_query_row(StatefulSession& session, std::vector<ReteNode*> const& children, QueryCallRow const& row) {
    if (row.token) {
        for (auto* child : children) child->left_activate(session, {row.token, PropagationType::RETRACT});
    }
    for (auto const& scalar : row.scalars) session.net_mem().fact_slots.erase_temporary(scalar.get());
}

} // namespace

QueryCallNode::QueryCallNode(std::string query_name, std::vector<Argument> arguments,
                             std::vector<std::string> scalar_types)
    : ReteNode(NodeKind::QueryCall), query_name_(std::move(query_name)),
      arguments_(std::move(arguments)), scalar_types_(std::move(scalar_types)) {}

void QueryCallNode::left_activate(StatefulSession& session, Token const& token) {
    auto& left = session.net_mem().query_call[mem_slot].left;
    if (token.type == PropagationType::RETRACT) {
        auto match = left.extract(token.wme);
        if (!match.empty()) {
            for (auto const& row : match.mapped().rows) retract_query_row(session, children_raw, row);
        }
        return;
    }
    left.try_emplace(token.wme, NetworkMemory::QueryCallMem::Match{token, {}});
    update_rows(session, token, nullptr);
}

void QueryCallNode::update_rows(StatefulSession& session, Token const& token, Fact const* modified) {
    std::vector<QueryValue> arguments;
    arguments.reserve(arguments_.size());
    for (auto const& argument : arguments_) {
        if (auto const* depth = std::get_if<int>(&argument)) {
            auto* fact = token.get_fact_at_depth(*depth);
            if (!fact) throw std::logic_error("Missing fact argument to query '" + query_name_ + "'.");
            arguments.emplace_back(fact);
        } else {
            auto value = evaluate_lhs_argument(std::get<LhsArgumentPlan>(argument), nullptr, &token);
            if (!value) break;
            arguments.emplace_back(std::move(*value));
        }
    }

    std::vector<QueryRow> rows;
    if (arguments.size() == arguments_.size()) {
        auto result = session.execute_query(query_name_, arguments);
        if (!result.success()) throw std::invalid_argument(result.error_message());
        rows = std::move(result.rows_);
    }

    auto& left = session.net_mem().query_call[mem_slot].left;
    auto& previous = left.at(token.wme).rows;
    std::unordered_multimap<std::size_t, std::size_t> retained;
    retained.reserve(previous.size());
    for (std::size_t i = 0; i < previous.size(); ++i) {
        auto const& values = previous[i].values;
        if (modified && std::any_of(values.begin(), values.end(), [&](auto const& value) {
                auto const* fact = std::get_if<Fact*>(&value);
                return fact && *fact == modified;
            })) continue;
        retained.emplace(hash_query_row(values), i);
    }

    std::vector<QueryCallRow> next;
    next.reserve(rows.size());
    std::vector<bool> matched(previous.size());
    for (auto& row : rows) {
        // Match each occurrence once so equal projections of different tuples
        // still produce independent RETE activations.
        auto [first, last] = retained.equal_range(hash_query_row(row.values));
        auto present = std::find_if(first, last, [&](auto const& entry) {
            return equal_query_rows(previous[entry.second].values, row.values);
        });
        if (present != last) {
            auto index = present->second;
            matched[index] = true;
            next.push_back(std::move(previous[index]));
            retained.erase(present);
        } else {
            next.push_back({std::move(row.values), {}, nullptr});
        }
    }
    // Logical retraction can change working memory and refresh this node.
    // Commit the surviving rows before emitting any RETE transitions.
    auto retired = std::exchange(previous, std::move(next));
    for (std::size_t i = 0; i < retired.size(); ++i) {
        if (!matched[i]) retract_query_row(session, children_raw, retired[i]);
    }

    for (std::size_t i = 0; ; ++i) {
        auto match = left.find(token.wme);
        if (match == left.end() || i >= match->second.rows.size()) return;
        auto& row = match->second.rows[i];
        if (row.token) continue;
        auto const* projected = token.wme;
        for (std::size_t i = 0; i < row.values.size(); ++i) {
            Fact* fact;
            if (auto const* value = std::get_if<ConstraintValue>(&row.values[i])) {
                auto carrier = std::make_unique<Fact>();
                carrier->type = scalar_types_.at(i);
                carrier->fields["value"] = *value;
                fact = carrier.get();
                row.scalars.push_back(std::move(carrier));
                session.sync_temporary_slots(*fact);
            } else {
                fact = std::get<Fact*>(row.values[i]);
            }
            projected = session.create_wme_uncached(projected, fact);
        }
        row.token = projected;
        for (auto* child : children_raw) child->left_activate(session, {projected, PropagationType::ASSERT});
    }
}

void QueryCallNode::refresh(StatefulSession& session, Fact const* modified) {
    auto& left = session.net_mem().query_call[mem_slot].left;
    std::vector<Token> parents;
    parents.reserve(left.size());
    for (auto const& [identity, match] : left) parents.push_back(match.parent);
    for (auto const& token : parents) {
        if (left.contains(token.wme)) update_rows(session, token, modified);
    }
}

void QueryCallNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Query Call (" << id << ")\\n"
       << query_name_ << "\", shape=component, style=filled, fillcolor=lightcyan];";
}
