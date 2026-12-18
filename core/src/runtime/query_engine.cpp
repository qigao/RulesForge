#include "runtime/query_engine.hpp"

#include "rete/compiler/compiled_network.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/stateful_session.hpp"

#include <exception>
#include <utility>

QueryEngine::QueryEngine(std::shared_ptr<KnowledgeBase const> kb) : kb_(std::move(kb)) {}

QueryResult QueryEngine::execute(std::string const& query_name,
                                 std::vector<QueryValue> const& args,
                                 StatefulSession& session) const {
    auto const& queries = kb_->network().queries;
    auto found = queries.find(query_name);
    if (found == queries.end()) {
        return QueryResult::error("Query '" + query_name + "' not found.");
    }

    auto const& [input, terminal] = found->second;
    std::span<QueryInputNode::Parameter const> parameters;
    if (input) parameters = input->parameters();
    if (args.size() != parameters.size()) {
        return QueryResult::error("Query '" + query_name + "' expects " +
                                  std::to_string(parameters.size()) + " argument(s).");
    }

    auto inputs = args;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto const& parameter = parameters[i];
        auto const label = "Query '" + query_name + "' parameter '" + parameter.name + "'";
        if (parameter.scalar) {
            auto* value = std::get_if<ConstraintValue>(&inputs[i]);
            if (!value) return QueryResult::error(label + " requires a value.");
            try {
                session.schema_validator_->prepare_assignment(parameter.fact_type, *parameter.scalar, *value,
                                                               SchemaValidator::CollectionTypes::All);
            } catch (SchemaValidationException const& error) {
                return QueryResult::error(label + ": " + error.what());
            }
        } else {
            auto const* actual = std::get_if<Fact*>(&inputs[i]);
            if (!actual || !*actual || (*actual)->type != parameter.fact_type ||
                session.get_fact_by_id((*actual)->id) != *actual) {
                return QueryResult::error(label + " requires a live fact of type '" + parameter.fact_type + "'.");
            }
        }
    }

    std::vector<std::string> columns;
    for (auto const& column : terminal->columns()) columns.push_back(column.name);
    std::vector<QueryRow> rows;
    auto project = [&] {
        auto const& matches = terminal->get_results(session);
        rows.reserve(matches.size());
        for (auto const& [identity, token] : matches) {
            QueryRow row;
            row.values.reserve(columns.size());
            for (auto const& column : terminal->columns()) {
                auto* fact = token.get_fact_at_depth(column.depth);
                if (!fact) throw std::logic_error("Missing query return binding: " + column.name);
                if (column.scalar) {
                    auto value = fact->get_field(column.source_field).value_or(NilValue{});
                    session.schema_validator_->prepare_assignment(query_name, *column.scalar, value,
                                                                   SchemaValidator::CollectionTypes::All);
                    row.values.emplace_back(std::move(value));
                } else {
                    row.values.emplace_back(fact);
                }
            }
            rows.push_back(std::move(row));
        }
    };
    if (!input) {
        session.refresh_query_call_nodes_if_dirty();
        if (auto const* plan = kb_->network().phreak_plan()) {
            if (auto it = plan->query_terminal_to_path.find(terminal);
                it != plan->query_terminal_to_path.end()) {
                session.evaluate_phreak_path(it->second);
            }
        }
        project();
        return QueryResult(std::move(columns), std::move(rows), kb_);
    }
    session.refresh_query_call_nodes_if_dirty();

    // A fresh left token isolates the invocation. Right-side memories remain
    // indexed by the running session across calls.
    auto work = session.query_workspaces_.emplace(session.query_workspaces_.end());
    auto* enclosing = std::exchange(session.query_scratch_, &*work);
    auto const* root = session.get_dummy_wme();
    bool asserted = false;
    auto release = [&] {
        session.query_scratch_ = enclosing;
        for (auto const& fact : work->facts) session.net_mem().fact_slots.erase_temporary(fact.get());
        for (auto* token : work->tokens) session.token_pool_.destroy_token(token);
        session.query_workspaces_.erase(work);
    };

    try {
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            Fact* fact;
            if (auto* value = std::get_if<ConstraintValue>(&inputs[i])) {
                fact = session.make_query_fact(parameters[i].fact_type);
                fact->fields["value"] = std::move(*value);
                session.sync_temporary_slots(*fact);
            } else {
                fact = std::get<Fact*>(inputs[i]);
            }
            root = session.create_wme_uncached(root, fact);
        }
        asserted = true;
        input->left_activate(session, {root, PropagationType::ASSERT});
        project();
    } catch (...) {
        auto error = std::current_exception();
        try {
            if (asserted) input->left_activate(session, {root, PropagationType::RETRACT});
            release();
        } catch (...) {
            session.query_scratch_ = enclosing;
            session.is_consistent_ = false;
        }
        std::rethrow_exception(error);
    }

    try {
        input->left_activate(session, {root, PropagationType::RETRACT});
    } catch (...) {
        // RETE may still reference this workspace. Reset clears the network
        // before destroying its storage.
        session.query_scratch_ = enclosing;
        session.is_consistent_ = false;
        throw;
    }
    release();
    return QueryResult(std::move(columns), std::move(rows), kb_);
}
