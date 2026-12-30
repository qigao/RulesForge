#ifndef __RULES_FORGE_H__
#define __RULES_FORGE_H__

#include <cmeta/data.h>
#include <cmeta/function.h>
#include <core/platform.h>
#include <data_bind.h>
#include <stddef.h> /* size_t  */
#include <stdint.h> /* int64_t */

#ifndef RULES_FORGE_API
  #if defined(_WIN32) && defined(RULES_FORGE_BUILD)
    #define RULES_FORGE_API __declspec(dllexport)
  #elif !defined(_WIN32) && defined(__GNUC__) && __GNUC__ >= 4
    #define RULES_FORGE_API __attribute__((visibility("default")))
  #else
    #define RULES_FORGE_API
  #endif
#endif

#ifndef RULES_FORGE_C_API
  #ifdef __cplusplus
    #define RULES_FORGE_C_API extern "C" RULES_FORGE_API
  #else
    #define RULES_FORGE_C_API RULES_FORGE_API
  #endif
#endif

// --- Version Information ---
#define RULESFORGE_VERSION_MAJOR 0
#define RULESFORGE_VERSION_MINOR 2
#define RULESFORGE_VERSION_PATCH 0
#define RULESFORGE_VERSION_STRING "0.2.0"

// --- Thread Safety ---
// RulesForge thread safety guarantees:
//   - KnowledgeBase: safe to share across threads only after rule loading and
//     CMeta type/function registration are complete and no further mutations happen.
//   - StatefulSession: NOT thread-safe. Each session must be used from a single
//     thread at a time. Create separate sessions for concurrent rule execution.
//   - ContinuousSession: NOT thread-safe. Its DataBind streams and session must
//     be used from the same thread.

#ifdef __cplusplus
extern "C" {
#endif

// --- Status Codes ---
typedef enum {
  RULES_FORGE_OK = 0,
  RULES_FORGE_ERROR_GENERIC = 1,
  RULES_FORGE_ERROR_INVALID_ARGUMENT = 2,
  RULES_FORGE_ERROR_COMPILATION_FAILED = 3,
  RULES_FORGE_ERROR_SESSION_CREATION_FAILED = 4,
  RULES_FORGE_ERROR_FACT_INSERTION_FAILED = 5,
  RULES_FORGE_ERROR_QUERY_FAILED = 6,
  RULES_FORGE_ERROR_MEMORY_ALLOCATION = 7,
  RULES_FORGE_ERROR_SESSION_INCONSISTENT = 8,
  RULES_FORGE_STATUS_END_OF_STREAM = 9,
  RULES_FORGE_ERROR_RESOURCE_LIMIT = 10,
} ruleforge_status_t;

// --- Opaque Types (Handles) ---
// Fact handles borrow facts owned by their session or ContinuousResult.
typedef struct ruleforge_fact_handle_s *ruleforge_fact_t;
typedef struct ruleforge_knowledge_base_handle_s *ruleforge_knowledge_base_t;
typedef struct ruleforge_program_handle_s *ruleforge_program_t;
typedef struct ruleforge_stateful_session_handle_s *ruleforge_stateful_session_t;
typedef struct ruleforge_query_result_handle_s *ruleforge_query_result_t;
typedef const struct ruleforge_query_value_handle_s *ruleforge_query_value_t;
typedef struct ruleforge_data_bind_stream_handle_s *ruleforge_data_bind_stream_t;
typedef struct ruleforge_continuous_session_handle_s *ruleforge_continuous_session_t;
typedef struct ruleforge_continuous_result_handle_s *ruleforge_continuous_result_t;
typedef struct ruleforge_continuous_data_bind_stream_handle_s
    *ruleforge_continuous_data_bind_stream_t;

// Host invoker for a CMeta-described native function.
// Arguments match fn->params[0..arg_count-1]; out_result points to storage for fn->return_type.
// Return 0 on success, non-zero on error.
typedef int (*ruleforge_cmeta_function_invoke_fn)(void *user_data, void *out_result,
                                                  const void *const *args, size_t arg_count);

// Each argument supplies one live fact from the session, one borrowed DataBindValue,
// or one projected query value while its originating result is alive.
typedef struct {
  ruleforge_fact_t fact;
  const DataBindValue *value;
  ruleforge_query_value_t projected;
} ruleforge_query_argument_t;

typedef struct {
  ruleforge_fact_t fact;
  ruleforge_query_value_t value;
} ruleforge_query_cell_t;

#define RULEFORGE_CONTINUOUS_CONFIG_ABI_V1 1u

typedef struct {
  uint32_t abi_version;
  size_t struct_size;
  size_t max_active_events;
  size_t max_dedup_entries;
  size_t max_pending_result_batches;
  size_t max_pending_results;
  size_t max_input_batch_size;
  size_t max_replay_steps;
  int max_rules_per_step;
  int64_t allowed_lateness_ms;
  int64_t event_retention_ms;
  int64_t dedup_retention_ms;
  int64_t max_event_time_lead_ms;
  const char *const *output_fact_types;
  size_t output_fact_type_count;
} ruleforge_continuous_config_t;

typedef enum {
  RULES_FORGE_CONTINUOUS_COMMITTED = 0,
  RULES_FORGE_CONTINUOUS_DRAIN_REQUIRED = 1,
} ruleforge_continuous_step_status_t;

typedef struct {
  uint64_t accepted_events;
  uint64_t expired_events;
  uint64_t rejected_duplicates;
  uint64_t rejected_late_events;
  uint64_t rejected_resource_limits;
  uint64_t replay_recoveries;
  size_t active_events;
  size_t dedup_entries;
  size_t pending_result_batches;
  size_t pending_results;
} ruleforge_continuous_metrics_t;

typedef enum {
  RULES_FORGE_FORMAT_JSON = 0,
  RULES_FORGE_FORMAT_YAML = 1,
  RULES_FORGE_FORMAT_XML = 2,
  RULES_FORGE_FORMAT_CSV = 3,
  RULES_FORGE_FORMAT_BINARY = 4,
} ruleforge_data_format_t;

// --- Global Initialization and Cleanup ---
RULES_FORGE_C_API ruleforge_status_t ruleforge_init(void);
RULES_FORGE_C_API ruleforge_status_t ruleforge_cleanup(void);
RULES_FORGE_C_API const char *ruleforge_get_version(void);
RULES_FORGE_C_API const char *ruleforge_get_last_error_message(void);

// --- Script Program Management ---
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create(const char *bundle_path,
                                                              ruleforge_program_t *out_program);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_reload(ruleforge_program_t program,
                                                              const char *bundle_path);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create_session(
    ruleforge_program_t program, ruleforge_stateful_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_close(ruleforge_program_t program);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_destroy(ruleforge_program_t program);

// --- Knowledge Base (Types, Functions, and Rules) ---
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_create(ruleforge_knowledge_base_t *out_kb);

// The immutable descriptor must outlive the KnowledgeBase, sessions and any results using it.
// Returns a dense 1-based type_id in *out_type_id (optional).
// Registered types are visible to subsequent ruleforge_kb_load_rfl* compilations.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_register_cmeta_type(ruleforge_knowledge_base_t kb,
                                                                      const cmeta_data_desc *desc,
                                                                      uint32_t *out_type_id);

// Looks up the 1-based type_id of any registered CMeta, .schema, or RFL-declared type.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_find_type_id(ruleforge_knowledge_base_t kb,
                                                               const char *type_name,
                                                               uint32_t *out_type_id);

// Returns the immutable cmeta_data_desc for a registered or synthesized type_id.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_get_type_desc(ruleforge_knowledge_base_t kb,
                                                                uint32_t type_id,
                                                                const cmeta_data_desc **out_desc);

// Registers a CMeta-described native host function directly callable from LHS/RHS.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_kb_register_cmeta_function(ruleforge_knowledge_base_t kb, const cmeta_function_desc *fn,
                                     ruleforge_cmeta_function_invoke_fn invoke, void *user_data);

// Loads RFL rules into the Knowledge Base from an in-memory UTF-8 source string.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_load_rfl(ruleforge_knowledge_base_t kb,
                                                           const char *rfl_source);

// Loads one or more RFL files and merges them into the Knowledge Base.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_load_rfl_files(ruleforge_knowledge_base_t kb,
                                                                 const char **file_paths,
                                                                 int file_count,
                                                                 const char **base_dirs,
                                                                 int base_dir_count);

// Loads rules from a decision table CSV string into the Knowledge Base.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_kb_load_decision_table_csv(ruleforge_knowledge_base_t kb, const char *csv_source);

RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_destroy(ruleforge_knowledge_base_t kb);
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_has_schema_type(ruleforge_knowledge_base_t kb,
                                                                  const char *type_name,
                                                                  int *out_exists);

// --- Stateful Session Management ---
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_create(ruleforge_knowledge_base_t kb, ruleforge_stateful_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_destroy(ruleforge_stateful_session_t session);

// Sets the hard memory quota (bytes) for the session's NativeFactStore.
// Allocations exceeding this limit fail fast with RULES_FORGE_ERROR_RESOURCE_LIMIT.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_set_max_memory_bytes(ruleforge_stateful_session_t session, size_t max_bytes);

// --- Native CMeta Fact Operations (Zero-Serialization) ---
// Input memory, including synthesized string/bytes buffers, is borrowed only for the call.
// Successful inserts return session-owned facts when an output pointer is provided.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_insert_cmeta(ruleforge_stateful_session_t session, uint32_t type_id,
                               const void *native_data, size_t size, ruleforge_fact_t *out_fact);

// Batch-inserts `count` contiguous native structs of size `element_size`.
// If out_facts is non-NULL, it must point to caller-allocated space for `count` handles.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_insert_cmeta_batch(
    ruleforge_stateful_session_t session, uint32_t type_id, const void *native_array,
    size_t element_size, size_t count, ruleforge_fact_t *out_facts);

// Updates a live native-backed fact in place and propagates MODIFY through the network.
// A foreign fact or incorrect payload size returns RULES_FORGE_ERROR_INVALID_ARGUMENT
// without modifying either session.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_update_cmeta(ruleforge_stateful_session_t session, ruleforge_fact_t fact,
                               const void *native_data, size_t size);

// Retracts a live fact from working memory and reclaims its NativeFactStore slot.
// The fact must belong to this session. Success invalidates all borrowed views of it.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_retract(ruleforge_stateful_session_t session,
                                                               ruleforge_fact_t fact);

// --- Encoded & DataBind Fact Ingestion ---
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_add_data_bind_value(ruleforge_stateful_session_t session, const char *fact_type,
                                      const DataBindValue *value, ruleforge_fact_t *out_fact);

// Parses and inserts one or more schema-bound facts (JSON, YAML, XML, CSV, or BINARY).
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_insert_encoded(
    ruleforge_stateful_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const void *data, size_t len, const char *path, int select_all, ruleforge_fact_t **out_facts,
    int *out_loaded_count);

RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_create(
    ruleforge_stateful_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const char *path, int select_all, ruleforge_data_bind_stream_t *out_stream);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_data_bind_stream_feed(ruleforge_data_bind_stream_t stream, const void *data, size_t len);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_data_bind_stream_feed_file(ruleforge_data_bind_stream_t stream, const char *file_path);
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_finish(
    ruleforge_data_bind_stream_t stream, ruleforge_fact_t **out_facts, int *out_loaded_count);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_data_bind_stream_destroy(ruleforge_data_bind_stream_t stream);
RULES_FORGE_C_API void ruleforge_fact_array_free(ruleforge_fact_t *facts);

// --- Execution & Query ---
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_fire_all_rules(
    ruleforge_stateful_session_t session, int max_rules, int *out_fired_count);
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_reset(ruleforge_stateful_session_t session);
RULES_FORGE_C_API int ruleforge_session_get_fact_count(ruleforge_stateful_session_t session);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_query(ruleforge_stateful_session_t session, const char *query_name,
                        const ruleforge_query_argument_t *arguments, size_t argument_count,
                        ruleforge_query_result_t *out_query_result);

// --- Zero-Copy CMeta Fact Inspection ---
// Exposes the fact's canonical cmeta_data_desc and read-only native payload bytes.
// Lifetime is bound to the fact in its originating Session or ContinuousResult.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_cmeta(ruleforge_fact_t fact,
                                                              const cmeta_data_desc **out_desc,
                                                              const void **out_data,
                                                              size_t *out_size);

// Unified reflection reader for a single named field on a fact.
// For native-inline fields, *out_data points directly into the fact's payload (zero-copy).
// For non-inline/extended fields, *out_data borrows thread-local materialization storage
// valid until the next reflection call on the same thread.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_cmeta(
    ruleforge_fact_t fact, const char *field_name, const cmeta_data_desc **out_desc,
    const void **out_data, size_t *out_size);

// Returns a borrowed NUL-terminated canonical type name valid while the fact lives.
RULES_FORGE_C_API const char *ruleforge_fact_get_type_name(ruleforge_fact_t fact);

// --- Query Result Access ---
RULES_FORGE_C_API int
ruleforge_query_result_get_column_count(ruleforge_query_result_t query_result);
RULES_FORGE_C_API const char *
ruleforge_query_result_get_column_name(ruleforge_query_result_t query_result, size_t column);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_query_result_get_cell(ruleforge_query_result_t query_result, size_t row, size_t column,
                                ruleforge_query_cell_t *out_cell);

// Exposes a projected query value as a CMeta descriptor + read-only native value pointer.
// For strings/bytes use cmeta_data_buffer_read(); for collections use
// ruleforge_query_value_get_count() and ruleforge_query_value_get_element().
RULES_FORGE_C_API ruleforge_status_t
ruleforge_query_value_get_cmeta(ruleforge_query_value_t value, const cmeta_data_desc **out_desc,
                                const void **out_data, size_t *out_size);
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_value_get_count(ruleforge_query_value_t value,
                                                                     size_t *out_count);
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_value_get_element(
    ruleforge_query_value_t value, size_t index, ruleforge_query_value_t *out_key,
    ruleforge_query_cell_t *out_cell);

RULES_FORGE_C_API int ruleforge_query_result_get_size(ruleforge_query_result_t query_result);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_query_result_get_fact_at_index(ruleforge_query_result_t query_result, int row_index,
                                         const char *binding_name, ruleforge_fact_t *out_fact);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_query_result_destroy(ruleforge_query_result_t query_result);

// --- Continuous Session Management ---
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_config_init(ruleforge_continuous_config_t *config);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_session_create(
    ruleforge_knowledge_base_t kb, const ruleforge_continuous_config_t *config,
    ruleforge_continuous_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create_continuous_session(
    ruleforge_program_t program, const ruleforge_continuous_config_t *config,
    ruleforge_continuous_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_session_destroy(ruleforge_continuous_session_t session);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_validate_route(
    ruleforge_continuous_session_t session, const char *entry_point, const char *fact_type);

// Pushes a native CMeta event with zero serialization.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push_cmeta(
    ruleforge_continuous_session_t session, uint32_t type_id, const void *native_data, size_t size,
    const char *event_id, const char *entry_point, int64_t event_time_ms,
    ruleforge_continuous_result_t *out_result);

// Parses one schema-bound encoded event payload (JSON, YAML, XML, or BINARY) and commits one step.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push_encoded(
    ruleforge_continuous_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const void *data, size_t len, const char *event_id, const char *entry_point,
    int64_t event_time_ms, ruleforge_continuous_result_t *out_result);

// Selects all matching records (JSON, YAML, CSV, or XML) via path and commits one atomic batch
// step.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push_encoded_batch(
    ruleforge_continuous_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const void *data, size_t len, const char *path, const char *event_id_field,
    const char *event_time_field, const char *entry_point,
    ruleforge_continuous_result_t *out_result);

RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_advance_watermark(ruleforge_continuous_session_t session, int64_t watermark_ms,
                                       ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_drain(
    ruleforge_continuous_session_t session, ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_acknowledge(ruleforge_continuous_session_t session, uint64_t batch_id);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_get_metrics(
    ruleforge_continuous_session_t session, ruleforge_continuous_metrics_t *out_metrics);

RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_stream_create(
    ruleforge_continuous_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const char *event_id, const char *entry_point, int64_t event_time_ms,
    ruleforge_continuous_data_bind_stream_t *out_stream);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_batch_stream_create(
    ruleforge_continuous_session_t session, const char *fact_type, ruleforge_data_format_t format,
    const char *path, const char *event_id_field, const char *event_time_field,
    const char *entry_point, ruleforge_continuous_data_bind_stream_t *out_stream);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_feed(
    ruleforge_continuous_data_bind_stream_t stream, const void *data, size_t len);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_feed_file(
    ruleforge_continuous_data_bind_stream_t stream, const char *file_path);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_finish(
    ruleforge_continuous_data_bind_stream_t stream, ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_data_bind_stream_destroy(ruleforge_continuous_data_bind_stream_t stream);

RULES_FORGE_C_API ruleforge_continuous_step_status_t
ruleforge_continuous_result_get_status(ruleforge_continuous_result_t result);
RULES_FORGE_C_API uint64_t
ruleforge_continuous_result_get_batch_id(ruleforge_continuous_result_t result);
RULES_FORGE_C_API int
ruleforge_continuous_result_get_rules_fired(ruleforge_continuous_result_t result);
RULES_FORGE_C_API size_t
ruleforge_continuous_result_get_events_expired(ruleforge_continuous_result_t result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_result_get_watermark(
    ruleforge_continuous_result_t result, int64_t *out_watermark_ms, int *out_has_watermark);
RULES_FORGE_C_API int
ruleforge_continuous_result_get_output_count(ruleforge_continuous_result_t result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_result_get_output(
    ruleforge_continuous_result_t result, int index, ruleforge_fact_t *out_fact);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_result_destroy(ruleforge_continuous_result_t result);

// --- Session Observability & Memory Statistics ---
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_enable_tracing(ruleforge_stateful_session_t session, int enabled);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_execution_trace(ruleforge_stateful_session_t session, int include_network,
                                      char *buffer, size_t buffer_size, size_t *out_actual_length);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_rule_performance_summary(ruleforge_stateful_session_t session, char *buffer,
                                               size_t buffer_size, size_t *out_actual_length);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_clear_trace(ruleforge_stateful_session_t session);
RULES_FORGE_C_API int64_t ruleforge_session_get_memory_used(ruleforge_stateful_session_t session);
RULES_FORGE_C_API int64_t ruleforge_session_get_memory_peak(ruleforge_stateful_session_t session);
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_memory_stats(ruleforge_stateful_session_t session, char *buffer,
                                   size_t buffer_size, size_t *out_actual_length);

#ifdef __cplusplus
}
#endif

#endif // __RULES_FORGE_H__
