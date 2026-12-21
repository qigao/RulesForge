#include "diagnostics/logging_control.hpp"

#include "diagnostics/exceptions.hpp"
#include "runtime/query_engine.hpp"
#include "execution/rhs_executor.hpp"
#include "runtime/query_result.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/nodes.hpp"
#include "runtime/stateful_session.hpp"
#include "runtime/tms.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>
#include <sstream>
#include <stdexcept>

using namespace rulesforge;

// Local helper to prevent code duplication
namespace {
    // Network propagation can stop after publishing partial state. Outside an
    // RHS transaction, only reset may make that session usable again. Inside
    // an RHS transaction, the transaction owner decides consistency by rollback.
    struct MutationFailureScope {
        bool& consistent;
        bool const& transaction;
        int exceptions = std::uncaught_exceptions();
        ~MutationFailureScope() {
            if (std::uncaught_exceptions() > exceptions && !transaction) consistent = false;
        }
    };

    // Zero-allocation version: walk token chain directly
    size_t compute_noloop_key_from_token(ParsedRule const* rule, TokenWME const* wme) {
        size_t hash = reinterpret_cast<uintptr_t>(rule);
        auto* curr = wme;
        while (curr && curr->depth > 0) {
            if (curr->fact) {
                hash ^= static_cast<size_t>(curr->fact->id) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            }
            curr = curr->parent;
        }
        return hash;
    }

    bool wme_references_fact(TokenWME const* wme, int64_t fact_id) {
        auto curr = wme;
        while (curr && curr->depth > 0) {
            if (curr->fact && curr->fact->id == fact_id) {
                return true;
            }
            curr = curr->parent;
        }
        return false;
    }

}   // namespace

StatefulSession::StatefulSession(private_key, std::shared_ptr<KnowledgeBase const> kb) :
    kb_(std::move(kb)),
    token_pool_(1024), // Initial capacity: 1024 tokens
    fact_store_(rulesforge::NativeFactStore::kDefaultMaxMemoryBytes)   // 64MB hard quota
{
    // Initialize native RHS executor
    rhs_executor_ = std::make_unique<RhsExecutor>(*this);
    query_engine_ = std::make_unique<QueryEngine>(kb_);

    tms_ = std::make_unique<TruthMaintenanceSystem>(*this);
    auto const& state = kb_->get_parser_state();
    schema_validator_ = std::make_unique<SchemaValidator>(state.parsed_declarations,
                                                          state.parsed_enums);

    // Root WME is managed by TokenPool
    dummy_wme_ = token_pool_.get_root();

}

StatefulSession::~StatefulSession() {
}

TokenWME* StatefulSession::allocate_query_wme(TokenWME const* parent, Fact const* fact) {
    query_scratch_->tokens.push_back(nullptr);
    auto& token = query_scratch_->tokens.back();
    token = token_pool_.create_token(parent, fact);
    return token;
}

Fact* StatefulSession::make_query_fact(std::string const& type) {
    auto fact = std::make_unique<Fact>();
    fact->type = type;
    auto& stored = query_scratch_->facts.emplace_back(std::move(fact));
    return stored.get();
}

void StatefulSession::sync_temporary_slots(Fact const& fact) {
    if (auto const* layout = kb_->network().layout_for_type(fact.type)) {
        net_mem_.fact_slots.sync_temporary(fact, *layout);
    }
}

void StatefulSession::allocate_network_memory(MemSlotCounts const& counts) {
    net_mem_.allocate(counts);
    phreak_runtime_.init(kb_->network().phreak_plan());
}

void StatefulSession::index_cached_wme_facts(TokenWME const* wme, size_t hash) {
    auto const* cur = wme;
    while (cur && cur->depth > 0) {
        if (cur->fact && cur->fact->id > 0) {
            fact_to_wme_hashes_[cur->fact->id].push_back(hash);
        }
        cur = cur->parent;
    }
}

void StatefulSession::cleanup_cached_wmes_for_fact(int64_t fact_id) {
    auto it = fact_to_wme_hashes_.find(fact_id);
    if (it == fact_to_wme_hashes_.end()) return;
    auto hashes = std::move(it->second);
    fact_to_wme_hashes_.erase(it);
    for (size_t h : hashes) {
        auto wit = wme_cache_.find(h);
        if (wit == wme_cache_.end()) continue;
        bool references_fact = false;
        for (auto const* wme : wit->second) {
            if (wme_references_fact(wme, fact_id)) {
                references_fact = true;
                break;
            }
        }
        if (references_fact) {
            for (auto const* wme : wit->second) {
                logical_retract(wme);
            }
            wme_cache_.erase(wit);
        }
    }
}

void StatefulSession::mark_wm_mutated(Fact const* modified) {
    ++wm_epoch_;
    if (modified != nullptr && !kb_->network().query_call_nodes.empty()) {
        pending_modified_for_query_calls_.push_back(modified);
    }
}

void StatefulSession::flush_phreak_deletes_if_needed(bool force) {
    if (!phreak_runtime_.has_pending_delete_paths()) return;
    if (force || !listeners_.empty() || (tms_ && tms_->has_justifications())) {
        phreak_runtime_.flush_delete_paths(*this, agenda_);
    }
}

bool StatefulSession::stage_left_for_segment_slow(ReteNode const& node, Token const& token) {
    auto const* plan = phreak_runtime_.plan();
    if (!plan) return false;
    auto const* info = plan->info_for_node(node.id);
    if (info && info->segment_id != phreak_current_eval_seg_) {
        phreak_runtime_.stage_left_tuple(info->segment_id, token, agenda_);
        return true;
    }
    return false;
}

bool StatefulSession::stage_left_batch_for_segment_slow(ReteNode const& node,
                                                        std::vector<Token> const& tokens) {
    auto const* plan = phreak_runtime_.plan();
    if (!plan) return false;
    auto const* info = plan->info_for_node(node.id);
    if (info && info->segment_id != phreak_current_eval_seg_) {
        for (auto const& tok : tokens) {
            phreak_runtime_.stage_left_tuple(info->segment_id, tok, agenda_);
        }
        return true;
    }
    return false;
}

void StatefulSession::refresh_query_call_nodes_if_dirty() {
    auto const& nodes = kb_->network().query_call_nodes;
    if (nodes.empty() || wm_epoch_ == query_call_epoch_ || refreshing_query_calls_) {
        return;
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    refreshing_query_calls_ = true;
    struct RefreshGuard {
        bool& flag;
        ~RefreshGuard() { flag = false; }
    } guard{refreshing_query_calls_};

    query_call_epoch_ = wm_epoch_;
    auto modified_list = std::move(pending_modified_for_query_calls_);
    pending_modified_for_query_calls_.clear();

    if (modified_list.empty()) {
        for (auto* node : nodes) {
            if (node != nullptr) node->refresh(*this, nullptr);
        }
    } else {
        for (Fact const* mod : modified_list) {
            for (auto* node : nodes) {
                if (node != nullptr) node->refresh(*this, mod);
            }
        }
    }
}

std::size_t StatefulSession::pending_activation_count() {
    {
        MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
        refresh_query_call_nodes_if_dirty();
        if (agenda_.size() == 0 && phreak_runtime_.enabled() && agenda_.has_pending_rules_in_focus()) {
            phreak_runtime_.flush_all_linked_in_focus(*this, agenda_);
        }
    }
    return agenda_.size();
}

void StatefulSession::evaluate_phreak_path(uint32_t path_id) {
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    phreak_runtime_.evaluate_path(*this, path_id, agenda_);
}

void StatefulSession::prime_network_state() {
    static const rulesforge::RhsBindingLayout empty_bindings;
    // Handle rules with no conditions - immediate activation
    for (auto const& rule : kb_->get_rules()) {
        if (!rule.enabled) continue;
        if (rule.condition_groups.empty() || (rule.condition_groups.size() == 1 && rule.condition_groups[0].empty())) {
            Token dummy_token{get_dummy_wme(), PropagationType::ASSERT};
            size_t hash = allocate_activation_id();
            add_activation(Activation{&rule, dummy_token, hash, &empty_bindings});
        }
    }

    // Prime beta root nodes with dummy token
    Token dummy_token{get_dummy_wme(), PropagationType::ASSERT};
    auto const& net = kb_->network();

    // Optimization: Use pre-calculated beta root nodes instead of scanning all nodes
    for (auto* node : net.beta_root_nodes) {
        node->left_activate(*this, dummy_token);
    }
}

void StatefulSession::ensure_consistent_for_mutation(char const* operation) const {
    if (is_consistent_) {
        return;
    }
    throw SessionInconsistentException(
        std::string("Session is inconsistent after a failed mutation or RHS rollback. "
                    "Call reset() before ") +
        operation + ".");
}

void StatefulSession::validate_fact_for_insert(Fact const& fact) const {
    if (!schema_validator_) {
        return;
    }
    // Pure native-backed facts allocated through TypeCatalog are already layout-typed;
    // verify the declaration exists and validate any populated dynamic fields.
    if (fact.is_native_backed() && fact.fields.empty()) {
        if (!schema_validator_->has_declaration(fact.type)) {
            throw SchemaValidationException({{fact.type, "", "Unknown fact type - no declaration found"}});
        }
        return;
    }

    auto errors = schema_validator_->validate(fact);
    if (!errors.empty()) {
        throw SchemaValidationException(std::move(errors));
    }
}

rulesforge::FactSlot const* StatefulSession::sync_fact_slots(Fact const& fact) {
    auto const* layout = kb_->network().layout_for_type(fact.type);
    if (!layout) return nullptr;
    if (fact.is_native_backed() && layout->all_fields_native && fact.fields.empty()) {
        return nullptr;
    }
    bool unused_has_fact_list = false;
    return net_mem_.fact_slots.sync(fact, *layout, unused_has_fact_list);
}

rulesforge::FactSlot const* StatefulSession::sync_fact_slots(
    Fact const& fact,
    rulesforge::FactTypeLayout const* layout,
    bool& has_fact_list) {
    if (!layout) {
        has_fact_list = false;
        for (auto const& [key, val] : fact.fields) {
            if (std::holds_alternative<FactList>(val)) {
                has_fact_list = true;
                break;
            }
        }
        return nullptr;
    }
    if (fact.is_native_backed() && layout->all_fields_native && fact.fields.empty()) {
        has_fact_list = false;
        return nullptr;
    }
    return net_mem_.fact_slots.sync(fact, *layout, has_fact_list);
}

void StatefulSession::add_fact(Fact* fact) {
    add_fact_impl(fact, FactOrigin::Host);
}

void StatefulSession::add_rhs_fact(Fact* fact) {
    add_fact_impl(fact, FactOrigin::Rule);
}

void StatefulSession::add_fact_impl(Fact* fact, FactOrigin origin) {
    if (!fact) return;
    ensure_consistent_for_mutation("adding facts");
    if (origin != FactOrigin::Aggregate) {
        fact->type = canonicalize_fact_type_name(fact->type);
        if (origin != FactOrigin::Rule || !schema_validator_->prepare_rhs_insert(*fact)) {
            validate_fact_for_insert(*fact);
        }
        if (fact->is_native_backed() && !fact->fields.empty()) {
            fact_store_.sync_fields_to_native(*fact);
        }
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};

    if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }

    auto const& net = kb_->network();
    auto it = net.alpha_entry_points.find(fact->type);
    EntryPointNode* entry = (it != net.alpha_entry_points.end() && it->second->kind == NodeKind::EntryPoint)
        ? static_cast<EntryPointNode*>(it->second.get())
        : nullptr;
    rulesforge::FactTypeLayout const* layout = entry ? entry->fact_layout() : net.layout_for_type(fact->type);
    bool has_fact_list = false;
    auto const* slots = sync_fact_slots(*fact, layout, has_fact_list);
    if (has_fact_list) {
        working_memory_.assign_nested_ids(*fact);
    }

    tracer_.trace_fact_added(fact->id, fact->type);

    facts_inserted_total_++;


    if (in_rhs_transaction_) {
        transaction_inserted_facts_.push_back(fact->id);
    }

    working_memory_.insert(fact);
    if (entry) {
        entry->right_activate_with_slots(*this, fact, slots, PropagationType::ASSERT);
    } else if (it != net.alpha_entry_points.end()) {
        it->second->right_activate(*this, fact, PropagationType::ASSERT);
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
}

void StatefulSession::add_fact(std::shared_ptr<Fact> const& fact) {
    if (!fact) return;
    add_fact(fact.get());
    retain_shared_fact(fact);
}

void StatefulSession::add_facts(std::vector<Fact*> const& facts) {
    if (facts.empty()) return;
    ensure_consistent_for_mutation("adding facts");

    std::vector<Fact*> validated_facts;
    validated_facts.reserve(facts.size());
    bool single_type = true;
    std::string const* first_type = nullptr;
    std::string last_raw_type;
    std::string last_canonical_type;
    bool has_last_type = false;
    bool const needs_validation = (schema_validator_ != nullptr);
    for (auto* fact : facts) {
        if (!fact) continue;
        if (has_last_type && fact->type == last_raw_type) {
            if (fact->type != last_canonical_type) {
                fact->type = last_canonical_type;
            }
        } else if (has_last_type && fact->type == last_canonical_type) {
            // Already canonicalized to the cached type.
        } else {
            last_raw_type = fact->type;
            last_canonical_type = canonicalize_fact_type_name(fact->type);
            has_last_type = true;
            if (fact->type != last_canonical_type) {
                fact->type = last_canonical_type;
            }
        }
        if (needs_validation) {
            validate_fact_for_insert(*fact);
        }
        if (!first_type) {
            first_type = &fact->type;
        } else if (single_type && fact->type != *first_type) {
            single_type = false;
        }
        validated_facts.push_back(fact);
    }
    if (validated_facts.empty()) return;
    for (auto* fact : validated_facts) {
        if (fact->is_native_backed() && !fact->fields.empty()) {
            fact_store_.sync_fields_to_native(*fact);
        }
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};

    // Pre-size hash map to avoid rehashing during bulk insert
    working_memory_.reserve_for_additional(validated_facts.size());

    auto const& net = kb_->network();
    if (single_type) {
        auto it = net.alpha_entry_points.find(*first_type);
        EntryPointNode* entry = (it != net.alpha_entry_points.end() && it->second->kind == NodeKind::EntryPoint)
            ? static_cast<EntryPointNode*>(it->second.get())
            : nullptr;
        rulesforge::FactTypeLayout const* layout = entry ? entry->fact_layout() : net.layout_for_type(*first_type);
        std::vector<rulesforge::FactSlot const*> fact_slots;
        fact_slots.reserve(validated_facts.size());
        bool const trace_on = tracer_.is_enabled();

        for (auto* fact : validated_facts) {
            if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
            bool has_fact_list = false;
            fact_slots.push_back(sync_fact_slots(*fact, layout, has_fact_list));
            if (has_fact_list) {
                working_memory_.assign_nested_ids(*fact);
            }
            if (trace_on) {
                tracer_.trace_fact_added(fact->id, fact->type);
            }
            facts_inserted_total_++;
            if (in_rhs_transaction_) {
                transaction_inserted_facts_.push_back(fact->id);
            }
            working_memory_.insert(fact);
        }
        if (entry) {
            entry->right_activate_batch_with_slots(*this, validated_facts, fact_slots, PropagationType::ASSERT);
        } else if (it != net.alpha_entry_points.end()) {
            it->second->right_activate_batch(*this, validated_facts, PropagationType::ASSERT);
        }
        mark_wm_mutated();
        flush_phreak_deletes_if_needed(false);
        return;
    }

    // Multi-type batch path
    std::map<std::string, std::pair<std::vector<Fact*>, std::vector<rulesforge::FactSlot const*>>> facts_by_type;
    for (auto* fact : validated_facts) {
        if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
        bool has_fact_list = false;
        auto const* slots = sync_fact_slots(*fact, net.layout_for_type(fact->type), has_fact_list);
        if (has_fact_list) {
            working_memory_.assign_nested_ids(*fact);
        }
        tracer_.trace_fact_added(fact->id, fact->type);
        facts_inserted_total_++;
        if (in_rhs_transaction_) {
            transaction_inserted_facts_.push_back(fact->id);
        }
        working_memory_.insert(fact);
        auto& bucket = facts_by_type[fact->type];
        bucket.first.push_back(fact);
        bucket.second.push_back(slots);
    }

    for (auto& [type, bucket] : facts_by_type) {
        auto it = net.alpha_entry_points.find(type);
        if (it != net.alpha_entry_points.end()) {
            if (it->second->kind == NodeKind::EntryPoint) {
                static_cast<EntryPointNode*>(it->second.get())->right_activate_batch_with_slots(
                    *this, bucket.first, bucket.second, PropagationType::ASSERT);
            } else {
                it->second->right_activate_batch(*this, bucket.first, PropagationType::ASSERT);
            }
        }
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
}

void StatefulSession::add_facts(std::vector<std::shared_ptr<Fact>> const& facts) {
    if (facts.empty()) return;

    std::vector<Fact*> raw;
    raw.reserve(facts.size());
    for (auto const& fact : facts) {
        if (fact) raw.push_back(fact.get());
    }

    add_facts(raw);

    for (auto const& fact : facts) {
        retain_shared_fact(fact);
    }
}
Fact* StatefulSession::insert_cmeta(uint32_t type_id, void const* native_data, size_t size) {
    ensure_consistent_for_mutation("inserting native CMeta fact");
    if (!native_data) {
        throw std::invalid_argument("insert_cmeta: native_data is NULL");
    }
    auto const* desc = kb_->type_catalog().find_by_id(type_id);
    if (!desc) {
        throw std::invalid_argument("insert_cmeta: unknown type_id " + std::to_string(type_id));
    }
    Fact* fact = fact_store_.create_native_fact(*desc, native_data, size);
    try {
        add_fact_impl(fact, FactOrigin::Host);
    } catch (...) {
        fact_store_.release_fact(fact);
        throw;
    }
    return fact;
}

std::vector<Fact*> StatefulSession::insert_cmeta_batch(uint32_t type_id,
                                                       void const* native_array,
                                                       size_t element_size,
                                                       size_t count) {
    ensure_consistent_for_mutation("inserting native CMeta fact batch");
    std::vector<Fact*> result;
    if (count == 0) return result;
    if (!native_array) {
        throw std::invalid_argument("insert_cmeta_batch: native_array is NULL");
    }
    auto const* desc = kb_->type_catalog().find_by_id(type_id);
    if (!desc) {
        throw std::invalid_argument("insert_cmeta_batch: unknown type_id " + std::to_string(type_id));
    }
    if (element_size != desc->payload_size) {
        throw std::invalid_argument("insert_cmeta_batch: element_size mismatch for type '" +
                                    desc->name + "'");
    }
    if (element_size > std::numeric_limits<size_t>::max() / count) {
        throw std::invalid_argument("insert_cmeta_batch: native array length overflow");
    }
    result.reserve(count);
    auto const* base = static_cast<uint8_t const*>(native_array);
    try {
        for (size_t i = 0; i < count; ++i) {
            result.push_back(fact_store_.create_native_fact(*desc, base + i * element_size, element_size));
        }
        add_facts(result);
    } catch (...) {
        for (auto* f : result) {
            if (f && !working_memory_.contains(f->id)) {
                fact_store_.release_fact(f);
            }
        }
        throw;
    }
    return result;
}

void StatefulSession::update_cmeta(Fact* fact, void const* native_data, size_t size) {
    if (!fact || working_memory_.get(fact->id) != fact) {
        throw std::invalid_argument("update_cmeta: fact does not belong to this session");
    }
    ensure_consistent_for_mutation("updating native CMeta fact");
    if (!fact->is_native_backed()) {
        throw std::invalid_argument("update_cmeta: target fact is not native-backed");
    }
    if (!native_data || size != fact->native_payload_size) {
        throw std::invalid_argument("Invalid native update payload for type '" + fact->type + "'");
    }
    // Trivial copies validate and allocate before writing. A non-trivial
    // CMeta provider may fail after it has already reset the old value.
    if (fact->type_desc->has_trivial_lifecycle) {
        fact_store_.update_native_payload(*fact, native_data, size);
    } else {
        MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
        fact_store_.update_native_payload(*fact, native_data, size);
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    auto const* slots = sync_fact_slots(*fact);
    auto alpha_it = kb_->network().alpha_entry_points.find(fact->type);
    if (alpha_it != kb_->network().alpha_entry_points.end()) {
        if (alpha_it->second->kind == NodeKind::EntryPoint) {
            static_cast<EntryPointNode*>(alpha_it->second.get())->right_activate_with_slots(
                *this, fact, slots, PropagationType::MODIFY);
        } else {
            alpha_it->second->right_activate(*this, fact, PropagationType::MODIFY);
        }
    }
    mark_wm_mutated(fact);
    flush_phreak_deletes_if_needed(false);
}

Fact* StatefulSession::insert_cmeta_into(std::string const& stream_name, uint32_t type_id,
                                         void const* native_data, size_t size,
                                         std::optional<std::int64_t> event_time_ms) {
    ensure_consistent_for_mutation("inserting native CMeta event");
    if (!native_data) {
        throw std::invalid_argument("insert_cmeta_into: native_data is NULL");
    }
    auto const* desc = kb_->type_catalog().find_by_id(type_id);
    if (!desc) {
        throw std::invalid_argument("insert_cmeta_into: unknown type_id " + std::to_string(type_id));
    }
    auto entry_point = require_entry_point_route(stream_name, desc->name);
    Fact* fact = fact_store_.create_native_fact(*desc, native_data, size);
    if (event_time_ms) {
        fact->event_time_ms = *event_time_ms;
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
    auto const* slots = sync_fact_slots(*fact);
    if (event_time_ms) {
        fact_event_times_ms_[fact] = *event_time_ms;
    }
    tracer_.trace_fact_added(fact->id, fact->type);
    facts_inserted_total_++;
    if (in_rhs_transaction_) {
        transaction_inserted_facts_.push_back(fact->id);
    }
    working_memory_.insert(fact);
    if (entry_point->kind == NodeKind::EntryPoint) {
        static_cast<EntryPointNode*>(entry_point.get())->right_activate_with_slots(
            *this, fact, slots, PropagationType::ASSERT);
    } else {
        entry_point->right_activate(*this, fact, PropagationType::ASSERT);
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
    return fact;
}

void StatefulSession::insert_into(std::string const& stream_name, Fact* fact) {
    if (!fact) return;
    ensure_consistent_for_mutation("adding facts");
    fact->type = canonicalize_fact_type_name(fact->type);
    validate_fact_for_insert(*fact);
    auto entry_point = require_entry_point_route(stream_name, fact->type);
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
    auto const* slots = sync_fact_slots(*fact);
    working_memory_.assign_nested_ids(*fact);

    tracer_.trace_fact_added(fact->id, fact->type);
    facts_inserted_total_++;


    if (in_rhs_transaction_) {
        transaction_inserted_facts_.push_back(fact->id);
    }

    working_memory_.insert(fact);

    if (entry_point->kind == NodeKind::EntryPoint) {
        static_cast<EntryPointNode*>(entry_point.get())->right_activate_with_slots(
            *this, fact, slots, PropagationType::ASSERT);
    } else {
        entry_point->right_activate(*this, fact, PropagationType::ASSERT);
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
}

void StatefulSession::insert_into(std::string const& stream_name,
                                  std::shared_ptr<Fact> const& fact) {
    if (!fact) return;
    insert_into(stream_name, fact.get());
    retain_shared_fact(fact);
}

void StatefulSession::insert_event_into(std::string const& stream_name,
                                        std::shared_ptr<Fact> const& fact,
                                        std::int64_t event_time_ms) {
    if (!fact) return;
    ensure_consistent_for_mutation("adding events");
    fact->type = canonicalize_fact_type_name(fact->type);
    validate_fact_for_insert(*fact);
    auto entry_point = require_entry_point_route(stream_name, fact->type);
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
    auto const* slots = sync_fact_slots(*fact);
    working_memory_.assign_nested_ids(*fact);

    fact_event_times_ms_[fact.get()] = event_time_ms;
    tracer_.trace_fact_added(fact->id, fact->type);
    facts_inserted_total_++;
    working_memory_.insert(fact.get());
    if (entry_point->kind == NodeKind::EntryPoint) {
        static_cast<EntryPointNode*>(entry_point.get())->right_activate_with_slots(
            *this, fact.get(), slots, PropagationType::ASSERT);
    } else {
        entry_point->right_activate(*this, fact.get(), PropagationType::ASSERT);
    }
    retain_shared_fact(fact);
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
}

std::optional<std::int64_t> StatefulSession::fact_event_time(Fact const* fact) const {
    auto it = fact_event_times_ms_.find(fact);
    if (it == fact_event_times_ms_.end()) return std::nullopt;
    return it->second;
}

std::shared_ptr<ReteNode> StatefulSession::require_entry_point_route(
    std::string const& stream_name, std::string const& fact_type) const {
    auto stream_it = kb_->network().named_entry_points.find(stream_name);
    if (stream_it == kb_->network().named_entry_points.end()) {
        throw std::invalid_argument("Unknown entry point '" + stream_name + "'");
    }
    auto type_it = stream_it->second.find(fact_type);
    if (type_it == stream_it->second.end() || !type_it->second) {
        throw std::invalid_argument("Entry point '" + stream_name
                                    + "' does not accept fact type '" + fact_type + "'");
    }
    return type_it->second;
}

void StatefulSession::validate_entry_point_route(std::string const& stream_name,
                                                 std::string const& fact_type) const {
    (void)require_entry_point_route(stream_name, canonicalize_fact_type_name(fact_type));
}

void StatefulSession::retract_from(std::string const& stream_name, Fact* fact) {
    if (!fact) return;
    ensure_consistent_for_mutation("retracting facts");
    auto* existing = working_memory_.get(fact->id);
    if (!existing) return;
    if (existing != fact) throw std::invalid_argument("Cannot retract another session's event");
    auto entry_point = require_entry_point_route(stream_name, existing->type);
    working_memory_.remove(existing->id);
    facts_retracted_total_++;
    agenda_.remove_activations_with_fact_id(existing->id);
    tms_->on_fact_retracted(existing);
    entry_point->right_activate(*this, existing, PropagationType::RETRACT);
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(true);
    fact_event_times_ms_.erase(existing);
    net_mem_.fact_slots.erase(existing);
    release_retracted_fact(existing);
}

void StatefulSession::retract_facts(std::vector<Fact*> const& facts) {
    if (facts.empty()) return;
    ensure_consistent_for_mutation("retracting facts");

    for (auto* fact : facts) {
        if (fact && working_memory_.get(fact->id) != fact) {
            throw std::invalid_argument("Cannot retract a fact that does not belong to this session");
        }
    }
    std::map<std::string, std::vector<Fact*>> facts_by_type;
    for (auto* fact : facts) {
        if (!fact) continue;
        auto* existing = working_memory_.get(fact->id);
        if (existing) {
            tracer_.trace_fact_retracted(fact->id, fact->type);
            facts_retracted_total_++;
            if (in_rhs_transaction_) {
                transaction_retracted_facts_.push_back(existing);
            }
            facts_by_type[fact->type].push_back(fact);
            working_memory_.remove(fact->id);
        }
    }

    auto const& net = kb_->network();
    for (auto& [type, type_facts] : facts_by_type) {
        auto it = net.alpha_entry_points.find(type);
        if (it != net.alpha_entry_points.end()) {
            it->second->right_activate_batch(*this, type_facts, PropagationType::RETRACT);
        }
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(true);

    for (auto const& [type, type_facts] : facts_by_type) {
        for (auto* fact : type_facts) {
            net_mem_.fact_slots.erase(fact);
            if (!in_rhs_transaction_) release_retracted_fact(fact);
        }
    }
}

void StatefulSession::_internal_add_fact(Fact* fact) {
    if (!fact) return;
    if (fact->id == 0) { fact->id = working_memory_.reserve_next_id(); }
    working_memory_.insert(fact);
}

void StatefulSession::_internal_add_facts_batch(std::vector<Fact*> const& facts) {
    working_memory_.insert_batch(facts);
}

void StatefulSession::_internal_remove_fact(int64_t fact_id) {

    working_memory_.remove(fact_id);
    release_retained_fact(fact_id);
}

int StatefulSession::fire_all_rules(int max_rules) {
    return fire_all_rules_impl(max_rules);
}

std::size_t StatefulSession::advance_event_time(std::int64_t watermark_ms) {
    ensure_consistent_for_mutation("advancing event time");
    if (event_time_watermark_ms_ && watermark_ms < *event_time_watermark_ms_) {
        throw std::invalid_argument("Event-time watermark cannot move backwards");
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    event_time_watermark_ms_ = watermark_ms;

    std::size_t expired = 0;
    for (auto const& node : kb_->network().all_nodes) {
        if (node && node->kind == NodeKind::Window) {
            expired += static_cast<WindowNode*>(node.get())->evaluate_expiration(*this);
        }
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(false);
    return expired;
}

int StatefulSession::fire_all_rules_impl(int max_rules) {
    ensure_consistent_for_mutation("firing rules");
    if (execution_active_) {
        throw std::logic_error("Cannot reenter rule execution on the same session");
    }
    struct ExecutionScope final {
        bool& active;
        explicit ExecutionScope(bool& flag) : active(flag) { active = true; }
        ~ExecutionScope() noexcept { active = false; }
        ExecutionScope(ExecutionScope const&) = delete;
        ExecutionScope& operator=(ExecutionScope const&) = delete;
    } execution_scope(execution_active_);

    int total_fired_count = 0;

    struct CycleCleanup final {
        Agenda& agenda;
        ~CycleCleanup() noexcept {
            agenda.clear_noloop();
            agenda.clear_lock_on_active();
            agenda.clear_activation_groups();
            while (agenda.has_focus_override()) {
                agenda.pop_focus();
            }
        }
    } cycle_cleanup{agenda_};

    halt_requested_ = false;
    {
        MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
        refresh_query_call_nodes_if_dirty();
        if (phreak_runtime_.enabled()) {
            phreak_runtime_.flush_auto_focus_paths(*this, agenda_);
            phreak_runtime_.flush_lock_on_active_paths(*this, agenda_);
        }
    }
    agenda_.seed_lock_on_active_for_focus();

    bool const timing_enabled = tracer_.is_enabled();
    while (true) {

        if (halt_requested_) {
            logi("Rule execution halted by rfl.halt() after {} rules fired.", total_fired_count);
            break;
        }

        if (max_rules >= 0 && total_fired_count >= max_rules) {
            logw("Reached max rule firing limit ({}). Stopping execution. "
                 "This may indicate an infinite loop in rules.", max_rules);
            break;
        }

        {
            MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
            refresh_query_call_nodes_if_dirty();
            if (phreak_runtime_.enabled()) {
                phreak_runtime_.flush_auto_focus_paths(*this, agenda_);
                while (agenda_.has_pending_rules_in_focus()) {
                    auto const top_sal = agenda_.peek_top_activation_salience();
                    auto next_rule_path = agenda_.pop_next_rule(top_sal);
                    if (!next_rule_path) break;
                    phreak_runtime_.evaluate_path(*this, *next_rule_path, agenda_);
                    phreak_runtime_.flush_auto_focus_paths(*this, agenda_);
                }
            }
        }

        std::chrono::steady_clock::time_point pop_t0;
        if (timing_enabled) pop_t0 = std::chrono::steady_clock::now();
        auto activation = agenda_.pop_next();
        if (timing_enabled) {
            auto pop_t1 = std::chrono::steady_clock::now();
            runtime_counters_.agenda_pop_time_us +=
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(pop_t1 - pop_t0).count());
        }

        if (!activation) {
            break;
        }
        runtime_counters_.agenda_pop_calls++;

        std::chrono::steady_clock::time_point act_t0;
        if (timing_enabled) act_t0 = std::chrono::steady_clock::now();
        fire_activation(*activation);
        if (timing_enabled) {
            auto act_t1 = std::chrono::steady_clock::now();
            runtime_counters_.fire_activation_time_us +=
                std::chrono::duration_cast<std::chrono::microseconds>(act_t1 - act_t0).count();
        }

        total_fired_count++;
        rules_fired_total_++;
    }

    // A budget or halt may leave delayed matches from this cycle unevaluated.
    // Apply the current restrictions before dropping them, without firing more RHS actions.
    if ((halt_requested_ || (max_rules >= 0 && total_fired_count >= max_rules)) &&
        agenda_.has_cycle_restrictions()) {
        MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
        refresh_query_call_nodes_if_dirty();
        phreak_runtime_.flush_restricted_paths(*this, agenda_);
    }
    return total_fired_count;
}

void StatefulSession::fire_activation(Activation& activation) {
    runtime_counters_.fire_activation_calls++;
    bool const tracing_enabled = tracer_.is_enabled();
    std::chrono::steady_clock::time_point total_t0;
    if (tracing_enabled) total_t0 = std::chrono::steady_clock::now();
    uint64_t rhs_us = 0;
    if (!listeners_.empty()) {
        for (auto& listener : listeners_) {
            listener->before_rule_fired(activation.rule->name);
        }
    }

    if (activation.rule->no_loop) {
        size_t noloop_key = compute_noloop_key_from_token(activation.rule, activation.token.wme);
        agenda_.block_noloop(noloop_key);
    }

    if (activation.rule->activation_group) {
        agenda_.cancel_activation_group(*activation.rule->activation_group, activation.hash_value);
    }

    auto execute_rule_rhs = [&]() {
        if (activation.rule->compiled_actions.empty()) {
            return;
        }

        current_activation_ = &activation;
        struct ActiveScope {
            Activation const*& current;
            ~ActiveScope() { current = nullptr; }
        } active_scope{current_activation_};
        std::chrono::steady_clock::time_point rhs_t0;
        if (tracing_enabled) rhs_t0 = std::chrono::steady_clock::now();
        if (!kb_->rhs_backend_plan_) {
            throw std::runtime_error("RHS backend plan unavailable for rule '" + activation.rule->name + "'");
        }
        auto const* rhs_program =
            kb_->rhs_backend_plan_->command_program_for_rule(activation.rule->rhs_plan_index);
        if (!rhs_program) {
            throw std::runtime_error("RHS command program unavailable for rule '" + activation.rule->name + "'");
        }
        rhs_executor_->execute(*rhs_program, activation.token, *activation.bindings,
                               activation.rule->name, activation.rule->rhs_plan_index);
        if (tracing_enabled) {
            auto rhs_t1 = std::chrono::steady_clock::now();
            rhs_us += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(rhs_t1 - rhs_t0).count());
        }
    };

    if (tracing_enabled) {
        std::vector<int64_t> involved_facts;
        if (activation.token.wme) {
            auto token_facts = activation.token.get_facts();
            for (auto const& fact : token_facts) {
                if (fact) involved_facts.push_back(fact->id);
            }
        }
        RuleExecutionTimer timer(tracer_, activation.rule->name, involved_facts);
        execute_rule_rhs();
    } else {
        execute_rule_rhs();
    }

    if (!listeners_.empty()) {
        for (auto& listener : listeners_) {
            listener->after_rule_fired(activation.rule->name);
        }
    }
    if (tracing_enabled) {
        auto total_t1 = std::chrono::steady_clock::now();
        uint64_t total_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(total_t1 - total_t0).count());
        runtime_counters_.rhs_execute_time_us += rhs_us;
        runtime_counters_.fire_bookkeeping_time_us += (total_us > rhs_us ? (total_us - rhs_us) : 0);
    }
}

void StatefulSession::retract_fact(Fact* fact) {
    if (!fact) return;
    ensure_consistent_for_mutation("retracting facts");
    auto* fact_to_retract = working_memory_.get(fact->id);
    if (fact_to_retract != fact) {
        throw std::invalid_argument("Cannot retract a fact that does not belong to this session");
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};

    facts_retracted_total_++;

    if (in_rhs_transaction_) {
        // During RHS transaction: defer all cleanup until commit
        // This preserves the activation's token/WME chain for subsequent actions
        transaction_retracted_facts_.push_back(fact_to_retract);
        return;
    }

    working_memory_.remove(fact->id);

    // Clean up agenda: remove activations that depend on the retracted fact
    // Uses fact_index directly to avoid vector allocation per activation
    agenda_.remove_activations_with_fact_id(fact_to_retract->id);

    // Agenda implementations handle stale queue entries lazily.

    tms_->on_fact_retracted(fact_to_retract);

    auto alpha_it = kb_->network().alpha_entry_points.find(fact_to_retract->type);
    if (alpha_it != kb_->network().alpha_entry_points.end()) {
        alpha_it->second->right_activate(*this, fact_to_retract, PropagationType::RETRACT);
    }
    mark_wm_mutated();
    flush_phreak_deletes_if_needed(true);
    cleanup_cached_wmes_for_fact(fact_to_retract->id);

    net_mem_.fact_slots.erase(fact_to_retract);
    release_retracted_fact(fact_to_retract);
}

void StatefulSession::update_fact(Fact* fact, std::function<void(Fact&)> modifier) {
    if (!fact) return;
    if (working_memory_.get(fact->id) != fact) {
        throw std::invalid_argument("Cannot update a fact that does not belong to this session");
    }
    ensure_consistent_for_mutation("updating facts");
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    modifier(*fact);
    if (fact->is_native_backed() && !fact->fields.empty()) {
        fact_store_.sync_fields_to_native(*fact);
    }
    auto const* slots = sync_fact_slots(*fact);
    auto alpha_it = kb_->network().alpha_entry_points.find(fact->type);
    if (alpha_it != kb_->network().alpha_entry_points.end()) {
        if (alpha_it->second->kind == NodeKind::EntryPoint) {
            static_cast<EntryPointNode*>(alpha_it->second.get())->right_activate_with_slots(
                *this, fact, slots, PropagationType::MODIFY);
        } else {
            alpha_it->second->right_activate(*this, fact, PropagationType::MODIFY);
        }
    }
    mark_wm_mutated(fact);
    flush_phreak_deletes_if_needed(false);
}

void StatefulSession::track_rhs_update_snapshot(Fact const& fact) {
    if (!in_rhs_transaction_ || fact.id <= 0) {
        return;
    }
    if (!transaction_updated_fact_ids_.insert(fact.id).second) {
        return;  // First snapshot wins for rollback.
    }
    TransactionUndoEntry entry;
    entry.fact_id = fact.id;
    entry.present_mask = fact.present_mask;
    if (fact.is_native_backed() && fact.native_payload_size > 0 &&
        fact.type_desc->has_trivial_lifecycle) {
        entry.native_bytes.resize(fact.native_payload_size);
        std::memcpy(entry.native_bytes.data(), fact.native_payload, fact.native_payload_size);
        entry.has_native_bytes = true;
    }
    if (!fact.fields.empty() || !entry.has_native_bytes) {
        entry.fields_snapshot = fact.fields;
        entry.has_fields_snapshot = true;
    }
    transaction_undo_log_.push_back(std::move(entry));
}

void StatefulSession::propagate_modify(Fact* fact,
                                       rulesforge::ModifiedFieldsHint const* changed_fields) {
    if (!fact || !working_memory_.contains(fact->id)) return;
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    runtime_counters_.propagate_modify_calls++;
    bool const timing_enabled = tracer_.is_enabled();
    std::chrono::steady_clock::time_point t0;
    if (timing_enabled) t0 = std::chrono::steady_clock::now();
    if (fact->is_native_backed() && !fact->fields.empty()) {
        fact_store_.sync_fields_to_native(*fact);
    }
    auto const* slots = sync_fact_slots(*fact);
    current_modified_fields_ = changed_fields;
    struct HintScope {
        rulesforge::ModifiedFieldsHint const*& current;
        ~HintScope() { current = nullptr; }
    } hint{current_modified_fields_};
    auto alpha_it = kb_->network().alpha_entry_points.find(fact->type);
    if (alpha_it != kb_->network().alpha_entry_points.end()) {
        if (alpha_it->second->kind == NodeKind::EntryPoint) {
            static_cast<EntryPointNode*>(alpha_it->second.get())->right_activate_with_slots(
                *this, fact, slots, PropagationType::MODIFY);
        } else {
            alpha_it->second->right_activate(*this, fact, PropagationType::MODIFY);
        }
    }
    current_modified_fields_ = nullptr;
    mark_wm_mutated(fact);
    flush_phreak_deletes_if_needed(false);
    if (timing_enabled) {
        auto t1 = std::chrono::steady_clock::now();
        runtime_counters_.propagate_modify_time_us +=
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    }
}

Fact* StatefulSession::logical_insert(Fact const& fact) {
    ensure_consistent_for_mutation("inserting logical facts");
    Fact* new_fact = fact_store_.clone_fact(fact);
    new_fact->id = working_memory_.reserve_next_id();
    working_memory_.assign_nested_ids(*new_fact);

    // Track for TMS
    if (current_activation_) {
        tms_->add_logical_dependency(current_activation_->hash_value, new_fact->id);
    }

    add_fact(new_fact);
    return new_fact;
}

void StatefulSession::logical_insert(Token& token, Fact* fact) {
    if (!token.wme) return;
    ensure_consistent_for_mutation("inserting logical facts");
    if (!working_memory_.contains(fact->id)) {
        add_rhs_fact(fact);
    }
    tms_->add_justification(token.wme, fact);
}

void StatefulSession::logical_retract(TokenWME const* wme) {
    tms_->remove_justifications_by_token(wme);
}

Fact* StatefulSession::get_fact_by_id(int64_t id) {
    return working_memory_.get(id);
}

QueryResult StatefulSession::execute_query(std::string const& query_name,
                                           std::vector<QueryValue> const& args) {
    ensure_consistent_for_mutation("executing queries");
    return query_engine_->execute(query_name, args, *this);
}

void StatefulSession::set_focus(std::string const& group_name) {
    ensure_consistent_for_mutation("setting focus");
    agenda_.set_focus(group_name);
}

std::string StatefulSession::get_focus() const {
    return agenda_.get_focus();
}

size_t StatefulSession::get_fact_count() const { return working_memory_.count(); }

int64_t StatefulSession::get_next_fact_id() {
    return working_memory_.next_id();
}

bool StatefulSession::has_type_declaration(std::string const& type_name) const {
    return schema_validator_ && schema_validator_->has_declaration(type_name);
}

std::string StatefulSession::canonicalize_fact_type_name(std::string const& type_name) const {
    if (!schema_validator_) {
        return type_name;
    }
    return schema_validator_->canonicalize_type_name(type_name);
}

Fact* StatefulSession::create_fact(std::string const& type) {
    std::string const canonical = canonicalize_fact_type_name(type);
    auto const* desc = kb_->type_catalog().find_by_name(canonical);
    Fact* fact = fact_store_.create_fact(desc);
    fact->type = canonical;
    return fact;
}

void StatefulSession::prepare_rhs_update(Fact const& fact, std::string_view field_name,
                                        ConstraintValue& value) const {
    schema_validator_->prepare_rhs_update(fact, field_name, value);
}

void StatefulSession::addListener(std::shared_ptr<IEngineListener> listener) {
    ensure_consistent_for_mutation("adding listeners");
    if (listener) listeners_.push_back(listener);
}

void StatefulSession::removeListener(std::shared_ptr<IEngineListener> const& listener) {
    ensure_consistent_for_mutation("removing listeners");
    std::erase(listeners_, listener);
}

size_t StatefulSession::allocate_activation_id() {
    if (last_activation_id_ == std::numeric_limits<size_t>::max())
        throw std::overflow_error("Session activation identity exhausted");
    return ++last_activation_id_;
}

void StatefulSession::add_activation(Activation const& activation) {
    // Check if this is a no-loop rule that has already fired with these facts (zero-allocation)
    if (activation.rule->no_loop) {
        size_t noloop_key = compute_noloop_key_from_token(activation.rule, activation.token.wme);
        if (agenda_.is_noloop_blocked(noloop_key)) {
            return;
        }
    }

    if (activation.rule->lock_on_active) {
        if (agenda_.is_lock_on_active_blocked(activation.rule)) {
            return;
        }
    }

    if (activation.rule->activation_group) {
        if (agenda_.is_activation_group_fired(*activation.rule->activation_group)) {
            return;
        }
    }

    // Only build involved_facts for tracer if enabled
    if (tracer_.is_enabled()) {
        std::vector<int64_t> involved_facts;
        if (activation.token.wme) {
            auto token_facts = activation.token.get_facts();
            for (auto const& fact : token_facts) {
                if (fact) involved_facts.push_back(fact->id);
            }
        }
        tracer_.trace_rule_matched(activation.rule->name, involved_facts);
    }
    agenda_.add(activation);
    runtime_counters_.agenda_add_calls++;
}

void StatefulSession::add_activations_batch(std::vector<Activation>& activations) {
    if (activations.empty()) return;

    std::vector<Activation> accepted;
    accepted.reserve(activations.size());
    for (auto& activation : activations) {
        // Skip no-loop/lock-on-active checks only if rule uses them
        if (activation.rule->no_loop) {
            size_t noloop_key = compute_noloop_key_from_token(activation.rule, activation.token.wme);
            if (agenda_.is_noloop_blocked(noloop_key)) continue;
        }
        if (activation.rule->lock_on_active) {
            if (agenda_.is_lock_on_active_blocked(activation.rule)) continue;
        }
        if (activation.rule->activation_group) {
            if (agenda_.is_activation_group_fired(*activation.rule->activation_group)) continue;
        }
        accepted.push_back(activation);
    }
    agenda_.add_batch(accepted);
    runtime_counters_.agenda_add_calls += accepted.size();
}

void StatefulSession::reset_runtime_counters() {
    runtime_counters_ = RuntimeCounters{};
}

StatefulSession::RuntimeCounters StatefulSession::runtime_counters() const {
    return runtime_counters_;
}

void StatefulSession::remove_activation(size_t activation_hash) {
    agenda_.remove(activation_hash);
}

std::map<int, std::shared_ptr<ReteNode>> StatefulSession::get_nodes() const {
    std::map<int, std::shared_ptr<ReteNode>> node_map;
    for (auto const& node : kb_->network().all_nodes) { node_map[node->id] = node; }
    return node_map;
}

void StatefulSession::set_script_invoker(rulesforge::ScriptInvoker *scripts) {
    rhs_executor_->set_script_invoker(scripts);
}

void StatefulSession::set_rhs_runner(rulesforge::RhsRunner& runner) {
    rhs_executor_->set_runner(runner);
}

void StatefulSession::begin_rhs_transaction() {
    in_rhs_transaction_ = true;
    transaction_inserted_facts_.clear();
    transaction_retracted_facts_.clear();
    transaction_undo_log_.clear();
    transaction_updated_fact_ids_.clear();
}

void StatefulSession::end_rhs_transaction(bool commit) {
    if (!in_rhs_transaction_) {
        return;  // No transaction in progress
    }

    auto inserted_ids = std::move(transaction_inserted_facts_);
    auto retracted_facts = std::move(transaction_retracted_facts_);
    auto undo_log = std::move(transaction_undo_log_);
    transaction_inserted_facts_.clear();
    transaction_retracted_facts_.clear();
    transaction_undo_log_.clear();
    transaction_updated_fact_ids_.clear();
    in_rhs_transaction_ = false;

    if (commit) {
        MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
        is_consistent_ = true;

        // Process deferred retractions now that the RHS has completed
        // This ensures the activation's token remains valid during RHS execution
        for (Fact* fact : retracted_facts) {
            if (!fact) continue;

            working_memory_.remove(fact->id);
            agenda_.remove_activations_with_fact_id(fact->id);
            tms_->on_fact_retracted(fact);

            auto alpha_it = kb_->network().alpha_entry_points.find(fact->type);
            if (alpha_it != kb_->network().alpha_entry_points.end()) {
                alpha_it->second->right_activate(*this, fact, PropagationType::RETRACT);
            }
            mark_wm_mutated();
            flush_phreak_deletes_if_needed(true);
            cleanup_cached_wmes_for_fact(fact->id);

            net_mem_.fact_slots.erase(fact);
            release_retracted_fact(fact);
        }

        return;
    }

    bool rollback_ok = true;
    logw("Rolling back RHS transaction: inserted={}, retracted={}, updated={}",
         inserted_ids.size(), retracted_facts.size(), undo_log.size());

    // Restore compact byte Undo Log entries in reverse order
    for (auto it = undo_log.rbegin(); it != undo_log.rend(); ++it) {
        Fact* fact = get_fact_by_id(it->fact_id);
        if (!fact) {
            continue;
        }
        try {
            validate_fact_for_insert(*fact);
        } catch (...) {
            rollback_ok = false;
            loge("Rollback: fact ID {} failed schema re-validation; rollback aborted for this fact.",
                 it->fact_id);
            continue;
        }
        if (it->has_native_bytes && fact->is_native_backed() &&
            it->native_bytes.size() == fact->native_payload_size) {
            std::memcpy(fact->native_payload, it->native_bytes.data(), it->native_bytes.size());
        }
        fact->present_mask = it->present_mask;
        if (it->has_fields_snapshot) {
            fact->fields = std::move(it->fields_snapshot);
        } else {
            fact->fields.clear();
        }
        try {
            propagate_modify(fact, nullptr);
        } catch (...) {
            rollback_ok = false;
            loge("Rollback: propagate_modify failed for fact ID {}.", it->fact_id);
        }
    }

    // Roll back inserted facts
    for (auto it = inserted_ids.rbegin(); it != inserted_ids.rend(); ++it) {
        Fact* inserted = get_fact_by_id(*it);
        if (!inserted) {
            continue;
        }
        try {
            retract_fact(inserted);
        } catch (...) {
            rollback_ok = false;
            loge("Rollback: failed to retract inserted fact ID {}.", *it);
        }
    }

    // Restore retracted facts (skip if still in working memory - deferred retraction)
    for (auto it = retracted_facts.rbegin(); it != retracted_facts.rend(); ++it) {
        Fact* retracted = *it;
        if (!retracted) {
            continue;
        }
        if (working_memory_.contains(retracted->id)) {
            continue;
        }
        try {
            add_fact(retracted);
        } catch (...) {
            rollback_ok = false;
            loge("Rollback: failed to re-insert retracted fact ID {}.", retracted->id);
        }
    }

    is_consistent_ = rollback_ok;
    if (!rollback_ok) {
        halt_requested_ = true;
        loge("RHS transaction rollback failed; session marked inconsistent.");
        working_memory_.clear();
    }
}

std::string StatefulSession::get_memory_stats() const {
    size_t const used = memory_used_bytes();
    size_t const peak = memory_peak_bytes();
    size_t const max_bytes = memory_max_bytes();
    double const pct = max_bytes > 0 ? (static_cast<double>(used) * 100.0 / static_cast<double>(max_bytes)) : 0.0;
    std::ostringstream oss;
    oss << "SessionMemory: " << used << " / " << max_bytes << " bytes (" << pct
        << "%, peak: " << peak << " bytes, facts: " << fact_store_.memory_usage()
        << " bytes, tokens: " << token_pool_.allocated_count() << ")";
    return oss.str();
}

SessionMetrics StatefulSession::get_metrics() const {
    SessionMetrics metrics;

    // Counters
    metrics.rules_fired_total = rules_fired_total_;
    metrics.facts_inserted_total = facts_inserted_total_;
    metrics.facts_retracted_total = facts_retracted_total_;

    // Gauges
    metrics.facts_count = static_cast<int64_t>(working_memory_.count());
    metrics.memory_used_bytes = memory_used_bytes();
    metrics.memory_max_bytes = memory_max_bytes();
    metrics.memory_usage_percent = metrics.memory_max_bytes > 0
        ? (static_cast<double>(metrics.memory_used_bytes) * 100.0 / static_cast<double>(metrics.memory_max_bytes))
        : 0.0;
    metrics.activations_count = agenda_.size();

    // Per-rule metrics from tracer
    auto rule_stats = tracer_.get_rule_statistics();
    for (auto const& stat : rule_stats) {
        metrics.rule_fire_counts[stat.rule_name] = stat.fire_count;
        metrics.rule_execution_time_us[stat.rule_name] = stat.total_execution_time_us;
    }

    // Timing
    metrics.last_fire_time = std::chrono::steady_clock::now();

    return metrics;
}

void StatefulSession::reset() {
    if (execution_active_) {
        throw std::logic_error("Cannot reset a session during rule execution");
    }
    MutationFailureScope failure{is_consistent_, in_rhs_transaction_};
    halt_requested_ = false;
    in_rhs_transaction_ = false;
    is_consistent_ = true;
    current_activation_ = nullptr;
    current_modified_fields_ = nullptr;
    event_time_watermark_ms_.reset();
    event_time_mode_ = false;
    fact_event_times_ms_.clear();

    transaction_inserted_facts_.clear();
    transaction_retracted_facts_.clear();
    transaction_undo_log_.clear();
    transaction_updated_fact_ids_.clear();

    rules_fired_total_ = 0;
    facts_inserted_total_ = 0;
    facts_retracted_total_ = 0;
    reset_runtime_counters();

    agenda_ = Agenda{};
    wme_cache_.clear();
    fact_to_wme_hashes_.clear();
    wm_epoch_ = 0;
    query_call_epoch_ = 0;
    refreshing_query_calls_ = false;
    pending_modified_for_query_calls_.clear();
    phreak_current_eval_seg_ = rulesforge::kInvalidSegmentId;
    working_memory_.clear();
    retained_dense_.clear();
    retained_overflow_.clear();
    if (tms_) {
        tms_->clear();
    }
    tracer_.clear_trace();

    net_mem_ = NetworkMemory{};
    query_workspaces_.clear();
    allocate_network_memory(kb_->network().mem_slot_counts);

    // Facts and tokens are session-owned; reset both after clearing WM/agenda/network references.
    fact_store_.reset();
    token_pool_.reset();
    dummy_wme_ = token_pool_.get_root();

    prime_network_state();
}

void StatefulSession::retain_shared_fact(std::shared_ptr<Fact> const& fact) {
    if (!fact || fact->id <= 0) return;
    static constexpr std::size_t kDenseLimit = 1u << 20;
    if (static_cast<uint64_t>(fact->id) < kDenseLimit) {
        auto const idx = static_cast<std::size_t>(fact->id);
        if (idx >= retained_dense_.size()) {
            std::size_t next = retained_dense_.empty() ? 64 : retained_dense_.size();
            while (next <= idx) next *= 2;
            if (next > kDenseLimit) next = kDenseLimit;
            retained_dense_.resize(next);
        }
        retained_dense_[idx] = fact;
        return;
    }
    retained_overflow_[fact->id] = fact;
}

void StatefulSession::release_retracted_fact(Fact* fact) {
    // Either call may end the fact's lifetime.
    if (fact->is_store_owned()) {
        fact_store_.release_fact(fact);
    } else {
        release_retained_fact(fact->id);
    }
}

void StatefulSession::release_retained_fact(int64_t fact_id) {
    if (fact_id <= 0) return;
    if (static_cast<uint64_t>(fact_id) < retained_dense_.size()) {
        retained_dense_[static_cast<std::size_t>(fact_id)].reset();
        return;
    }
    retained_overflow_.erase(fact_id);
}
