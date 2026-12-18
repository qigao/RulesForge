#ifndef KNOWLEDGE_BASE_HPP
#define KNOWLEDGE_BASE_HPP

#include "model/rfl_parser_state.hpp"
#include "model/type_catalog.hpp"
#include "model/value_types.hpp"
#include "execution/rhs_backend_plan.hpp"
#include "execution/runtime_predicate.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Forward declarations
class StatefulSession;
class ReteNode;
class QueryTerminalNode;
class QueryInputNode;
class AccumulatorRegistry;
struct IAccumulator;
struct ParsedRule;
struct ParsedQuery;
struct ParsedPattern;
struct ConstraintNode;
struct CompiledNetwork;
struct Fact;

// Native function callback type (shared with JSScriptingManager)
using NativeFunctionCallback = int (*)(void *ctx, int argc, const char **argv, char **out_result);

struct NativeFunction {
  NativeFunctionCallback callback;
  void *user_data;
};

class KnowledgeBase : public std::enable_shared_from_this<KnowledgeBase> {
public:
  struct private_key {
    explicit private_key() = default;
  };

  explicit KnowledgeBase(private_key);

  ~KnowledgeBase();

  KnowledgeBase(KnowledgeBase const &) = delete;
  KnowledgeBase &operator=(KnowledgeBase const &) = delete;

  // --- FACTORIES ---
  static std::shared_ptr<KnowledgeBase> create(parser_state &&state);
  static std::shared_ptr<KnowledgeBase> create_empty();

  std::unique_ptr<StatefulSession> create_session();
  ParsedRule const *find_rule_by_name(std::string const &name) const;

  // --- API ---

  // --- Accessors for immutable data ---
  AccumulatorRegistry const &get_accumulator_registry() const;
  rulesforge::TypeCatalog const &type_catalog() const noexcept { return type_catalog_; }
  rulesforge::TypeCatalog &type_catalog() noexcept { return type_catalog_; }

  // Register a host-provided native CMeta struct descriptor (returns 1-based TypeId).
  uint32_t register_cmeta_type(cmeta_data_desc const *desc);
  // Register a host-provided native CMeta function invokable from LHS/RHS.
  void register_cmeta_function(cmeta_function_desc const *fn_desc,
                               rulesforge::CmetaFunctionInvokeFn invoke,
                               void *user_data);

  /**
   * @brief Register a custom accumulate function.
   *
   * Custom accumulators can be used in RFL rules like built-in functions:
   * ```rfl
   * $result : Number() from accumulate(
   *     Order($amount : amount),
   *     myCustomFunc($amount)
   * )
   * ```
   *
   * @param name The function name to use in RFL (e.g., "myCustomFunc")
   * @param prototype A prototype instance that will be cloned for each accumulate node
   *
   * Example:
   * ```cpp
   * class MyAccumulator : public IAccumulator {
   *     void accumulate(ConstraintValue const& value) override { ... }
   *     void reverse(ConstraintValue const& value) override { ... }
   *     ConstraintValue get_result() const override { return result_; }
   *     void clear() override { result_ = 0; }
   *     std::unique_ptr<IAccumulator> clone() const override {
   *         return std::make_unique<MyAccumulator>(*this);
   *     }
   * };
   *
   * kb->register_accumulator("myFunc", std::make_unique<MyAccumulator>());
   * ```
   */
  void register_accumulator(std::string const &name, std::unique_ptr<IAccumulator> prototype);

  // --- Native Predicate Registration ---
  std::size_t register_native_predicate(std::string const &name, NativeFunctionCallback callback,
                                        void *user_data);
  std::optional<std::size_t> native_predicate_id(std::string const &name) const;

  std::vector<ParsedRule> const &get_rules() const { return parser_state_.parsed_rules; }

  parser_state const &get_parser_state() const { return parser_state_; }
  DataBind *find_data_bind_codec(std::string const &type_name) const;
  std::string const *find_data_bind_schema_path(std::string const &type_name) const;
  bool has_data_bind_type(std::string const &type_name) const;
  rulesforge::RhsBackendPlanSummary rhs_backend_summary() const;
  std::string rhs_backend_summary_text() const;
  std::string rhs_backend_debug_dump() const;
  std::vector<rulesforge::RhsBackendCoverage> const &rhs_backend_coverages() const;
  std::optional<bool> runtime_predicate(rulesforge::RuntimePredicateRef const &predicate,
                                        std::vector<ConstraintValue> const &args) const;

  std::unique_ptr<ConstraintNode>
  partition_and_get_alpha_root(ParsedPattern const &pattern,
                               std::vector<ParsedConstraint> &out_join_constraints) const;

  std::string network_dot() const;
  CompiledNetwork const &network() const;

private:
  friend class BetaNetworkBuilder;
  friend class StatefulSession;

  void build(parser_state &&state);
  void compile_network();
  std::optional<bool> run_native_predicate(std::size_t predicate_id,
                                           std::vector<ConstraintValue> const &args) const;

  parser_state parser_state_;
  std::unordered_map<std::string, std::size_t> data_bind_type_schema_index_;
  std::unordered_map<std::string, size_t> rule_name_index_; // name -> index in parser_state_.parsed_rules
  std::shared_ptr<AccumulatorRegistry> accumulator_registry_;
  std::map<std::string, std::chrono::milliseconds> type_expiration_policies_;
  rulesforge::TypeCatalog type_catalog_;
  std::map<std::string, std::size_t> native_predicate_name_to_id_;
  std::vector<NativeFunction> native_predicates_;
  std::unique_ptr<CompiledNetwork> compiled_network_;
  std::unique_ptr<rulesforge::RhsBackendPlan> rhs_backend_plan_;
};

#endif // KNOWLEDGE_BASE_HPP
