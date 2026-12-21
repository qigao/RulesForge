#ifndef STATEFUL_SESSION_HPP
#define STATEFUL_SESSION_HPP
#include <cstdint>
#include <list>

#include "model/parsed_rule.hpp"
#include "model/token.hpp"
#include "runtime/agenda.hpp"
#include "runtime/i_engine_listener.hpp"
#include "runtime/i_network_callback.hpp"
#include "runtime/knowledge_base.hpp"
#include "diagnostics/metrics_exporter.hpp"

#include "model/value_types.hpp"
#include "runtime/query_result.hpp"
#include "diagnostics/rule_execution_tracer.hpp"
#include "runtime/schema_validator.hpp"
#include "runtime/working_memory.hpp"
#include "rete/network_memory.hpp"
#include "rete/phreak_memory.hpp"

#include "memory/native_fact_store.hpp"
#include "memory/token_pool.hpp"

// Forward declarations
class TruthMaintenanceSystem;
class ReteNode;
class QueryTerminalNode;
class QueryInputNode;
class BetaNetworkBuilder;
class QueryEngine;

namespace rulesforge {
class RhsExecutor;
class RhsRunner;
class ScriptInvoker;
} // namespace rulesforge

class StatefulSession : public INetworkCallback {
public:
  friend class BetaNetworkBuilder;
  friend class KnowledgeBase;
  friend class TerminalNode;
  friend class QueryEngine;
  friend class QueryCallNode;
  friend class AccumulateNode;

  struct private_key {
    explicit private_key() = default;
  };

  struct RuntimeCounters {
    uint64_t agenda_add_calls = 0;
    uint64_t agenda_pop_calls = 0;
    uint64_t fire_activation_calls = 0;
    uint64_t propagate_modify_calls = 0;
    uint64_t agenda_pop_time_us = 0;
    uint64_t fire_activation_time_us = 0;
    uint64_t propagate_modify_time_us = 0;
    uint64_t rhs_execute_time_us = 0;
    uint64_t fire_bookkeeping_time_us = 0;
  };

  StatefulSession(StatefulSession &&) = delete;
  StatefulSession &operator=(StatefulSession &&) = delete;
  explicit StatefulSession(private_key, std::shared_ptr<KnowledgeBase const> kb);
  // Not copyable or assignable
  StatefulSession(StatefulSession const &) = delete;
  StatefulSession &operator=(StatefulSession const &) = delete;

  ~StatefulSession();
  void set_script_invoker(rulesforge::ScriptInvoker *scripts);
  // The selected runner must outlive the session and execute on its owner thread.
  void set_rhs_runner(rulesforge::RhsRunner& runner);
  bool is_executing() const { return execution_active_; }

  QueryResult execute_query(std::string const &query_name, std::vector<QueryValue> const& args = {});

  // --- User-facing Runtime API ---
  void add_fact(Fact *fact);
  void add_fact(std::shared_ptr<Fact> const &fact);
  void add_facts(std::vector<Fact *> const &facts);
  void add_facts(std::vector<std::shared_ptr<Fact>> const &facts);

  // Native CMeta fact APIs (zero-serialization, pool-allocated native payloads)
  Fact *insert_cmeta(uint32_t type_id, void const *native_data, size_t size);
  std::vector<Fact *> insert_cmeta_batch(uint32_t type_id, void const *native_array,
                                         size_t element_size, size_t count);
  void update_cmeta(Fact *fact, void const *native_data, size_t size);
  Fact *insert_cmeta_into(std::string const &stream_name, uint32_t type_id,
                          void const *native_data, size_t size,
                          std::optional<std::int64_t> event_time_ms = std::nullopt);
  void set_max_memory_bytes(size_t max_bytes) { fact_store_.set_max_memory_bytes(max_bytes); }

  /**
   * @brief Insert a fact into a named entry point stream.
   */
  void insert_into(std::string const &stream_name, Fact *fact);
  void insert_into(std::string const &stream_name, std::shared_ptr<Fact> const &fact);
  void insert_event_into(std::string const &stream_name, std::shared_ptr<Fact> const &fact,
                         std::int64_t event_time_ms);
  void retract_from(std::string const &stream_name, Fact *fact);
  void validate_entry_point_route(std::string const &stream_name,
                                  std::string const &fact_type) const;
  /**
   * Execute pending rules and propagate RHS failures after transaction rollback.
   * Sessions remain caller-serialized; reentry on this session throws
   * std::logic_error before execution state is modified.
   */
  int fire_all_rules(int max_rules = -1);
  std::size_t advance_event_time(std::int64_t watermark_ms);
  void enable_event_time_mode() { event_time_mode_ = true; }
  bool is_event_time_mode() const { return event_time_mode_; }
  std::optional<std::int64_t> event_time_watermark() const { return event_time_watermark_ms_; }
  std::optional<std::int64_t> fact_event_time(Fact const *fact) const;
  std::size_t pending_activation_count();
  std::int64_t next_fact_id() const { return working_memory_.next_id(); }
  std::vector<Fact *> facts_snapshot() const { return working_memory_.snapshot(); }
  template <class Fn>
  void for_each_fact_since(std::int64_t first_id, Fn &&fn) const {
    working_memory_.for_each_since(first_id, std::forward<Fn>(fn));
  }

  void retract_fact(Fact *fact) override;
  void retract_fact(std::shared_ptr<Fact> const &fact) { retract_fact(fact.get()); }
  void retract_facts(std::vector<Fact *> const &facts);
  void retract_facts(std::vector<std::shared_ptr<Fact>> const &facts) {
    for (auto const &f : facts)
      retract_fact(f.get());
  }
  void update_fact(Fact *fact, std::function<void(Fact &)> modifier) override;
  void propagate_modify(Fact *fact,
                        rulesforge::ModifiedFieldsHint const *changed_fields = nullptr) override;
  void track_rhs_update_snapshot(Fact const &fact) override;

  // ... (halt, is_consistent methods remain same) ...
  void halt() override { halt_requested_ = true; }
  bool is_halt_requested() const { return halt_requested_; }
  bool is_consistent() const { return is_consistent_; }
  void begin_rhs_transaction() override;
  void end_rhs_transaction(bool commit) override;

  void set_focus(std::string const &group_name) override;
  std::string get_focus() const;
  size_t get_fact_count() const;
  int64_t get_next_fact_id();

  bool has_type_declaration(std::string const &type_name) const;
  std::string canonicalize_fact_type_name(std::string const &type_name) const;

  // Rule execution tracing
  RuleExecutionTracer &get_tracer() { return tracer_; }
  void enable_tracing(bool enabled = true) {
    ensure_consistent_for_mutation("setting tracing mode");
    tracer_.enable_tracing(enabled);
  }
  std::string get_execution_trace(bool include_network = false) const {
    return tracer_.format_trace(include_network);
  }
  std::string get_rule_performance_summary() const { return tracer_.format_rule_summary(); }
  // Memory statistics backed by NativeFactStore + TokenPool
  size_t memory_used_bytes() const {
    return fact_store_.memory_usage() + token_pool_.allocated_count() * sizeof(TokenWME);
  }
  size_t memory_peak_bytes() const {
    return fact_store_.peak_memory_usage() + token_pool_.peak_usage() * sizeof(TokenWME);
  }
  size_t memory_max_bytes() const { return fact_store_.max_size(); }
  std::string get_memory_stats() const;
  rulesforge::NativeFactStore &fact_store() noexcept { return fact_store_; }
  rulesforge::NativeFactStore const &fact_store() const noexcept { return fact_store_; }

  SessionMetrics get_metrics() const;
  std::string export_metrics(IMetricsExporter const &exporter) const {
    return exporter.export_metrics(get_metrics());
  }

  std::shared_ptr<KnowledgeBase const> get_knowledge_base() const { return kb_; }

  void addListener(std::shared_ptr<IEngineListener> listener);
  void removeListener(std::shared_ptr<IEngineListener> const &listener);

  std::vector<std::shared_ptr<IEngineListener>> &get_listeners() { return listeners_; }

  /**
   * @brief Reset session state, clearing working memory, agenda, TMS,
   * network memory, fact arena, and token pool, then re-priming the network.
   * Calling reset during rule execution throws std::logic_error.
   */
  void reset();

  // --- Internal & INetworkCallback API ---
  void _internal_add_fact(Fact *fact);
  void _internal_add_facts_batch(std::vector<Fact *> const &facts);
  void _internal_remove_fact(int64_t fact_id);
  Fact *get_fact_by_id(int64_t id) override;
  void logical_insert(Token &token, Fact *fact) override;
  Fact *logical_insert(Fact const &fact) override;

  Fact *create_fact(std::string const &type) override;

  inline TokenWME const *get_or_create_wme(TokenWME const *parent_wme, Fact const *fact) {
    if (!parent_wme) {
      parent_wme = token_pool_.get_root();
    }

    if (query_scratch_) return allocate_query_wme(parent_wme, fact);

    size_t parent_hash = parent_wme ? parent_wme->hash : 0;
    size_t fact_hash = std::hash<const void *>{}(fact);
    size_t hash = parent_hash ^ (fact_hash + 0x9e3779b9 + (parent_hash << 6) + (parent_hash >> 2));

    auto it = wme_cache_.find(hash);
    if (it != wme_cache_.end()) {
      for (auto const *cached_wme : it->second) {
        if (cached_wme != nullptr && cached_wme->parent == parent_wme && cached_wme->fact == fact) {
          return cached_wme;
        }
      }
    }

    TokenWME *new_wme = token_pool_.create_token(parent_wme, fact);

    wme_cache_[hash].push_back(new_wme);
    index_cached_wme_facts(new_wme, hash);
    return new_wme;
  }

  // Fast path: skip cache lookup when we know the WME is new (batch ASSERT)
  inline TokenWME const *create_wme_uncached(TokenWME const *parent_wme, Fact const *fact) {
    if (!parent_wme) {
      parent_wme = token_pool_.get_root();
    }
    if (query_scratch_) return allocate_query_wme(parent_wme, fact);
    return token_pool_.create_token(parent_wme, fact);
  }

  inline TokenWME const *get_dummy_wme() { return token_pool_.get_root(); }

  inline void invalidate_wme_cache(size_t hash) {
    auto it = wme_cache_.find(hash);
    if (it != wme_cache_.end()) {
      wme_cache_.erase(it);
    }
  }

  // --- PHREAK Lazy Segment Staging & Execution Hooks ---
  inline bool maybe_stage_right(ReteNode const &node, Fact *fact, PropagationType p_type) {
    if (phreak_current_eval_seg_ != rulesforge::kInvalidSegmentId || !phreak_runtime_.enabled()) {
      return false;
    }
    return phreak_runtime_.stage_right_activate(node, fact, p_type, agenda_);
  }

  inline bool maybe_stage_right_batch(ReteNode const &node, std::vector<Fact *> const &facts,
                                      PropagationType p_type) {
    if (phreak_current_eval_seg_ != rulesforge::kInvalidSegmentId || !phreak_runtime_.enabled()) {
      return false;
    }
    return phreak_runtime_.stage_right_activate_batch(node, facts, p_type, agenda_);
  }

  inline bool maybe_stage_left_for_segment(ReteNode const &node, Token const &token) {
    if (phreak_current_eval_seg_ == rulesforge::kInvalidSegmentId) {
      return false;
    }
    return stage_left_for_segment_slow(node, token);
  }

  inline bool maybe_stage_left_batch_for_segment(ReteNode const &node,
                                                 std::vector<Token> const &tokens) {
    if (phreak_current_eval_seg_ == rulesforge::kInvalidSegmentId) {
      return false;
    }
    return stage_left_batch_for_segment_slow(node, tokens);
  }

  bool stage_left_for_segment_slow(ReteNode const &node, Token const &token);
  bool stage_left_batch_for_segment_slow(ReteNode const &node, std::vector<Token> const &tokens);

  inline uint32_t set_phreak_eval_segment(uint32_t seg_id) noexcept {
    uint32_t prev = phreak_current_eval_seg_;
    phreak_current_eval_seg_ = seg_id;
    return prev;
  }

  void evaluate_phreak_path(uint32_t path_id);
  rulesforge::PhreakRuntime const &phreak_runtime() const noexcept { return phreak_runtime_; }

  void refresh_query_call_nodes_if_dirty();

  void add_activation(Activation const &activation);
  size_t allocate_activation_id();
  void add_activations_batch(std::vector<Activation> &activations); // PHREAK: batch agenda insert
  void remove_activation(size_t activation_hash);
  void logical_retract(TokenWME const *wme);

  NetworkMemory &net_mem() { return net_mem_; }
  NetworkMemory const &net_mem() const { return net_mem_; }
  rulesforge::FactSlot const *sync_fact_slots(Fact const &fact);
  rulesforge::FactSlot const *sync_fact_slots(Fact const &fact,
                                              rulesforge::FactTypeLayout const *layout,
                                              bool &has_fact_list);
  rulesforge::FactSlot const *fact_slots_for(Fact const *fact) const noexcept {
    return net_mem_.fact_slots.find(fact);
  }
  void allocate_network_memory(MemSlotCounts const &counts);
  void reset_runtime_counters();
  RuntimeCounters runtime_counters() const;
  rulesforge::ModifiedFieldsHint const *current_modified_fields() const {
    return current_modified_fields_;
  }

private:
  void add_rhs_fact(Fact *fact) override;
  enum class FactOrigin { Host, Rule, Aggregate };
  void add_fact_impl(Fact *fact, FactOrigin origin);
  void prepare_rhs_update(Fact const &fact, std::string_view field_name,
                          ConstraintValue &value) const override;
  void retain_shared_fact(std::shared_ptr<Fact> const &fact);
  void release_retained_fact(int64_t fact_id);
  void release_retracted_fact(Fact *fact);
  void ensure_consistent_for_mutation(char const *operation) const;
  void validate_fact_for_insert(Fact const &fact) const;
  void prime_network_state();
  void mark_wm_mutated(Fact const *modified = nullptr);
  void index_cached_wme_facts(TokenWME const *wme, size_t hash);
  void cleanup_cached_wmes_for_fact(int64_t fact_id);
  void flush_phreak_deletes_if_needed(bool force = false);
  int fire_all_rules_impl(int max_rules);
  void fire_activation(Activation &activation);
  std::shared_ptr<ReteNode> require_entry_point_route(std::string const &stream_name,
                                                      std::string const &fact_type) const;

  // Cache using raw pointers
  using TokenWMECache = std::unordered_map<size_t, std::vector<TokenWME const *>>;

  std::shared_ptr<KnowledgeBase const> kb_;

  struct QueryScratch {
    std::vector<TokenWME*> tokens;
    std::vector<std::unique_ptr<Fact>> facts;
  };
  TokenWME* allocate_query_wme(TokenWME const* parent, Fact const* fact);
  Fact* make_query_fact(std::string const& type);
  void sync_temporary_slots(Fact const& fact);

  NetworkMemory net_mem_;
  std::list<QueryScratch> query_workspaces_;
  QueryScratch* query_scratch_ = nullptr;

  std::unique_ptr<rulesforge::RhsExecutor> rhs_executor_;
  std::unique_ptr<QueryEngine> query_engine_;
  std::unique_ptr<TruthMaintenanceSystem> tms_;
  RuleExecutionTracer tracer_;
  rulesforge::TokenPool token_pool_;
  rulesforge::NativeFactStore fact_store_;

  TokenWME const *dummy_wme_ = nullptr;
  TokenWMECache wme_cache_;
  rulesforge::FlatHashMap<int64_t, std::vector<size_t>> fact_to_wme_hashes_;
  rulesforge::PhreakRuntime phreak_runtime_;
  uint32_t phreak_current_eval_seg_ = rulesforge::kInvalidSegmentId;
  uint64_t wm_epoch_ = 0;
  uint64_t query_call_epoch_ = 0;
  bool refreshing_query_calls_ = false;
  std::vector<Fact const *> pending_modified_for_query_calls_;
  WorkingMemory working_memory_;
  std::vector<std::shared_ptr<Fact>> retained_dense_;
  std::unordered_map<int64_t, std::shared_ptr<Fact>> retained_overflow_;
  Activation const *current_activation_ = nullptr;
  Agenda agenda_;
  size_t last_activation_id_ = 0;
  std::vector<std::shared_ptr<IEngineListener>> listeners_;
  bool halt_requested_ = false;
  bool execution_active_ = false;

  bool in_rhs_transaction_ = false;
  bool is_consistent_ = true;
  struct TransactionUndoEntry {
    int64_t fact_id = 0;
    uint64_t present_mask = ~uint64_t{0};
    std::vector<uint8_t> native_bytes;
    bool has_native_bytes = false;
    bool has_fields_snapshot = false;
    rulesforge::InternedKeyMap<ConstraintValue> fields_snapshot;
  };
  std::vector<int64_t> transaction_inserted_facts_;
  std::vector<Fact *> transaction_retracted_facts_;
  std::vector<TransactionUndoEntry> transaction_undo_log_;
  std::unordered_set<int64_t> transaction_updated_fact_ids_;

  std::unique_ptr<SchemaValidator> schema_validator_;

  mutable int64_t rules_fired_total_ = 0;
  mutable int64_t facts_inserted_total_ = 0;
  mutable int64_t facts_retracted_total_ = 0;
  RuntimeCounters runtime_counters_{};
  rulesforge::ModifiedFieldsHint const *current_modified_fields_ = nullptr;
  std::optional<std::int64_t> event_time_watermark_ms_;
  bool event_time_mode_ = false;
  std::unordered_map<Fact const *, std::int64_t> fact_event_times_ms_;
  std::map<int, std::shared_ptr<ReteNode>> get_nodes() const;
  friend class ReteSerializer;
};

#endif // STATEFUL_SESSION_HPP
