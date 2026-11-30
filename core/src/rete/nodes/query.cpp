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
TerminalNode::TerminalNode(ParsedRule const& r,std::map<std::string, int> b) :
    ReteNode(NodeKind::Terminal), rule_name(r.name), cached_rule_(&r), binding_to_token_idx(std::move(b)) {}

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
            Activation activation{rule, token, hash, &this->binding_to_token_idx};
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
                session.add_activation(Activation{rule, token, hash, &this->binding_to_token_idx});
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
        session.add_activation(Activation{rule, tok, hash, &this->binding_to_token_idx});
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
            session.add_activation(Activation{rule, tok, hash, &this->binding_to_token_idx});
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

// --- QueryTerminalNode ---
QueryTerminalNode::QueryTerminalNode(std::map<std::string, int> bindings) : ReteNode(NodeKind::QueryTerminal), binding_to_token_idx(std::move(bindings)) {}

void QueryTerminalNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().query_terminal[mem_slot];
    auto const* wme = token.wme;
    if (token.type == PropagationType::ASSERT) {
        mem.results[wme] = token;
    } else {
        mem.results.erase(wme);
    }
}

void QueryTerminalNode::clear_results(StatefulSession& session) {
    session.net_mem().query_terminal[mem_slot].results.clear();
}

std::map<TokenWME const*, Token> const& QueryTerminalNode::get_results(StatefulSession& session) {
    return session.net_mem().query_terminal[mem_slot].results;
}

void QueryTerminalNode::set_bindings(std::map<std::string, int> const& bindings) { binding_to_token_idx = bindings; }

void QueryTerminalNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Query Terminal (" << id << ")\\n";
    os << "Bindings: ";
    bool first = true;
    for (auto const& [name, idx] : binding_to_token_idx) {
        if (!first) os << ", ";
        os << name << "->" << idx;
        first = false;
    }
    os << "\", shape=Mdiamond, style=filled, fillcolor=lemonchiffon, peripheries=2];";
}

// --- QueryInputNode ---
QueryInputNode::QueryInputNode(std::shared_ptr<QueryTerminalNode> terminal) : ReteNode(NodeKind::QueryInput), terminal_node(terminal) {}

void QueryInputNode::execute(StatefulSession& session, std::vector<Fact*> const& args) {
    if (auto terminal = terminal_node.lock()) {
        terminal->clear_results(session);
    } else {
        return;
    }

    TokenWME const* current_wme = session.get_dummy_wme();
    for (auto* arg_fact : args) {
        if (arg_fact) {
            session.sync_fact_slots(*arg_fact);
        }
        current_wme = session.get_or_create_wme(current_wme, arg_fact);
    }
    Token initial_token{current_wme, PropagationType::ASSERT};
    for (auto* c : children_raw) { c->left_activate(session, initial_token); }
}

void QueryInputNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"Query Input (" << id << ")\", shape=invhouse, style=filled, fillcolor=yellow];";
}

// --- QueryCallNode ---
QueryCallNode::QueryCallNode(ParsedQueryCall call,
                             std::map<std::string, int> bindings,
                             std::vector<std::string> output_bindings)
    : ReteNode(NodeKind::QueryCall),
      call_(std::move(call)),
      binding_to_token_idx_(std::move(bindings)),
      output_bindings_(std::move(output_bindings)) {}

std::vector<TokenWME const*> QueryCallNode::project_query_results(StatefulSession& session, Token const& token) const {
    std::vector<TokenWME const*> projected;
    std::vector<Fact*> args;
    args.reserve(call_.arguments.size());
    for (auto const& argument : call_.arguments) {
        auto binding_it = binding_to_token_idx_.find(argument);
        if (binding_it == binding_to_token_idx_.end()) {
            return projected;
        }
        auto* fact = token.get_fact_at_depth(binding_it->second);
        if (fact == nullptr) {
            return projected;
        }
        args.push_back(fact);
    }

    auto result = session.execute_query(call_.query_name, args);
    if (!result.success()) {
        return projected;
    }
    if (output_bindings_.empty()) {
        if (result.size() > 0) {
            projected.push_back(token.wme);
        }
        return projected;
    }
    for (auto row : result) {
        auto* current_wme = token.wme;
        bool complete = true;
        for (auto const& binding : output_bindings_) {
            auto fact_opt = row.get(binding);
            if (!fact_opt || *fact_opt == nullptr) {
                complete = false;
                break;
            }
            current_wme = session.get_or_create_wme(current_wme, *fact_opt);
        }
        if (complete && current_wme != nullptr) {
            projected.push_back(current_wme);
        }
    }
    return projected;
}

void QueryCallNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().query_call[mem_slot];

    if (token.type == PropagationType::RETRACT) {
        mem.left.erase(token.wme);
        auto child_it = mem.parent_to_children.find(token.wme);
        if (child_it != mem.parent_to_children.end()) {
            for (auto const* child_wme : child_it->second) {
                Token retract_token{child_wme, PropagationType::RETRACT};
                for (auto* child : children_raw) {
                    child->left_activate(session, retract_token);
                }
            }
            mem.parent_to_children.erase(child_it);
        }
        return;
    }

    mem.left[token.wme] = token;
    auto projected = project_query_results(session, token);
    auto child_it = mem.parent_to_children.find(token.wme);
    if (child_it != mem.parent_to_children.end()) {
        auto const& previous = child_it->second;
        for (auto const* child_wme : previous) {
            if (std::find(projected.begin(), projected.end(), child_wme) != projected.end()) {
                continue;
            }
            Token retract_token{child_wme, PropagationType::RETRACT};
            for (auto* child : children_raw) {
                child->left_activate(session, retract_token);
            }
        }
        for (auto const* child_wme : projected) {
            if (std::find(previous.begin(), previous.end(), child_wme) != previous.end()) {
                continue;
            }
            Token assert_token{child_wme, PropagationType::ASSERT};
            for (auto* child : children_raw) {
                child->left_activate(session, assert_token);
            }
        }
        if (projected.empty()) {
            mem.parent_to_children.erase(child_it);
        } else {
            child_it->second = std::move(projected);
        }
        return;
    }

    if (!projected.empty()) {
        auto& stored = mem.parent_to_children[token.wme];
        stored = std::move(projected);
        for (auto const* child_wme : stored) {
            Token assert_token{child_wme, PropagationType::ASSERT};
            for (auto* child : children_raw) {
                child->left_activate(session, assert_token);
            }
        }
    }
}

void QueryCallNode::refresh(StatefulSession& session) {
    auto& mem = session.net_mem().query_call[mem_slot];
    std::vector<Token> tokens;
    tokens.reserve(mem.left.size());
    for (auto const& [wme, token] : mem.left) {
        (void)wme;
        tokens.push_back(token);
    }
    for (auto& token : tokens) {
        token.type = PropagationType::ASSERT;
        left_activate(session, token);
    }
}

void QueryCallNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"QueryCallNode (" << id << ")\\n"
       << call_.query_name << "(";
    for (std::size_t index = 0; index < call_.arguments.size(); ++index) {
        if (index != 0) {
            os << ", ";
        }
        os << call_.arguments[index];
    }
    os << ")\", shape=component, style=filled, fillcolor=lightcyan];";
}
