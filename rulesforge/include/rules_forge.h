#ifndef __RULES_FORGE_H__
#define __RULES_FORGE_H__

#include <stdint.h>          /* int64_t */
#include <stddef.h>          /* size_t  */
#include <data_bind.h>
#include <core/platform.h>
#ifndef RULES_FORGE_API
#  if defined(_WIN32) && defined(RULES_FORGE_BUILD)
#    define RULES_FORGE_API __declspec(dllexport)
#  elif !defined(_WIN32) && defined(__GNUC__) && __GNUC__ >= 4
#    define RULES_FORGE_API __attribute__((visibility("default")))
#  else
#    define RULES_FORGE_API
#  endif
#endif

#ifndef RULES_FORGE_C_API
#  ifdef __cplusplus
#    define RULES_FORGE_C_API extern "C" RULES_FORGE_API
#  else
#    define RULES_FORGE_C_API RULES_FORGE_API
#  endif
#endif
// --- Version Information ---
#define RULEFORGE_VERSION_MAJOR 0
#define RULEFORGE_VERSION_MINOR 1
#define RULEFORGE_VERSION_PATCH 2
#define RULEFORGE_VERSION_STRING "0.1.2"

// --- Thread Safety ---
// RulesForge thread safety guarantees:
//   - KnowledgeBase: safe to share across threads only after rule loading and
//     native-predicate registration are complete and no further mutations happen.
//   - StatefulSession: NOT thread-safe. Each session must be used from a single
//     thread at a time. Create separate sessions for concurrent rule execution.
//   - ContinuousSession: NOT thread-safe. Its DataBind streams and session must
//     be used from the same thread.

#ifdef __cplusplus
extern "C" {
#endif

// --- Status Codes ---
// Standard status codes returned by RulesForge C API functions.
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
// These are opaque handles to internal C++ objects.
// Users of the C API must never dereference them directly.
// Fact handles borrow facts owned by their session.
typedef struct ruleforge_fact_handle_s *ruleforge_fact_t;
typedef struct ruleforge_knowledge_base_handle_s *ruleforge_knowledge_base_t;
typedef struct ruleforge_program_handle_s *ruleforge_program_t;
typedef struct ruleforge_stateful_session_handle_s *ruleforge_stateful_session_t;
typedef struct ruleforge_query_result_handle_s *ruleforge_query_result_t;
typedef const struct ruleforge_query_value_handle_s *ruleforge_query_value_t;

// Each argument supplies one live fact from the session or one borrowed value.
// A projected value can be passed to another query while its result is alive.
typedef struct {
  ruleforge_fact_t fact;
  const DataBindValue *value;
  ruleforge_query_value_t projected;
} ruleforge_query_argument_t;

typedef struct {
  ruleforge_fact_t fact;
  ruleforge_query_value_t value;
} ruleforge_query_cell_t;

// Scalar payloads use the matching DataBind value kind. Integer-backed enums
// also carry their canonical type and optional member name. Collection sizes
// count elements or map entries, and their children are read by index.
typedef struct {
  DataBindValueKind kind;
  const char *enum_type;
  const char *enum_member;
  union {
    int64_t signed_integer;
    uint64_t unsigned_integer;
    double real;
    int boolean;
    DataBindStringView text;
    DataBindBytesView bytes;
    DataBindDateTime datetime;
    DataBindDate date;
    DataBindTime time;
    DataBindDecimal decimal;
    DataBindMoney money;
    size_t count;
  } as;
} ruleforge_query_value_view_t;
typedef struct ruleforge_data_bind_object_handle_s *ruleforge_data_bind_object_t;
typedef struct ruleforge_data_bind_stream_handle_s *ruleforge_data_bind_stream_t;
typedef struct ruleforge_continuous_session_handle_s *ruleforge_continuous_session_t;
typedef struct ruleforge_continuous_result_handle_s *ruleforge_continuous_result_t;
typedef struct ruleforge_continuous_data_bind_stream_handle_s
    *ruleforge_continuous_data_bind_stream_t;

// Byte sink used by DataBindObject writers. Each callback supplies an arbitrary
// byte chunk; callback count and chunk boundaries have no business semantics.
// Return zero to continue, or non-zero to abort the write.
typedef int (*ruleforge_write_fn)(const void *data, size_t len, void *user);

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
  RULES_FORGE_VALIDATION_NONE = 0,
  RULES_FORGE_VALIDATION_WARN = 1,
  RULES_FORGE_VALIDATION_STRICT = 2,
} ruleforge_validation_mode_t;

typedef enum {
  RULES_FORGE_FORMAT_JSON = 0,
  RULES_FORGE_FORMAT_YAML = 1,
  RULES_FORGE_FORMAT_XML = 2,
  RULES_FORGE_FORMAT_CSV = 3,
  RULES_FORGE_FORMAT_BINARY = 4,
} ruleforge_data_format_t;

// --- Global Initialization and Cleanup ---
// Call these once at the start and end of your application.
RULES_FORGE_C_API ruleforge_status_t ruleforge_init(void);
RULES_FORGE_C_API ruleforge_status_t ruleforge_cleanup(void);

// Returns the library version string (e.g., "0.9.0").
RULES_FORGE_C_API const char *ruleforge_get_version(void);

// Returns a pointer to a thread-local error string.
// The returned pointer remains valid until the next RulesForge API call on the
// same thread.
RULES_FORGE_C_API const char *ruleforge_get_last_error_message(void);

// --- Schema-bound DataBind Objects ---
// Parses a single schema-bound object in the selected format (JSON, YAML, XML,
// CSV, or BINARY). For CSV, `row` is the zero-based data-row index (header row
// required); for non-CSV formats `row` must be 0. Text inputs are length-delimited
// UTF-8 and need not be NUL-terminated.
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_object_parse(
    const char *schema_path, const char *fact_type, ruleforge_data_format_t format,
    const void *data, size_t len, size_t row,
    ruleforge_data_bind_object_t *out_object);
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_object_clone(
    ruleforge_data_bind_object_t object,
    ruleforge_data_bind_object_t *out_object);

// Returns a borrowed type-name view valid until object is destroyed.
RULES_FORGE_C_API const char *ruleforge_data_bind_object_get_type_name(
    ruleforge_data_bind_object_t object);

// Serializes an object into a caller-owned buffer freed with
// ruleforge_data_bind_buffer_free(). Text outputs are NUL-terminated; out_len is
// required for BINARY and optional for text formats.
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_object_serialize(
    ruleforge_data_bind_object_t object, ruleforge_data_format_t format,
    void **out_data, size_t *out_len);
// Streams a text serialization (JSON, YAML, XML, CSV) to the write sink.
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_object_write(
    ruleforge_data_bind_object_t object, ruleforge_data_format_t format,
    ruleforge_write_fn write, void *user);
RULES_FORGE_C_API void ruleforge_data_bind_buffer_free(void *data);
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_object_destroy(
    ruleforge_data_bind_object_t object);

// --- Script Program Management ---
// bundle_path is a trusted UTF-8 JSON deployment path, borrowed until return.
// create validates and publishes one complete rules/schema/script generation.
// Output handles are NULL on failure; successful outputs are caller-owned.
// Program control operations (reload/close/destroy) must be caller-serialized.
// create_session may overlap reload; it observes one complete generation.
// destroy must exclude all concurrent Program API calls, including creation.
// Program sessions and all their derived handles/streams must stay on their
// creating thread. Session APIs reject same-session execution reentry.
// Existing sessions retain their generation through reload and close.
// close permanently withdraws admission; destroy requires close and zero live
// sessions. Failed destroy preserves ownership; release sessions and try again.
// Status: INVALID_ARGUMENT for bad handles/state, COMPILATION_FAILED for bundle/
// script errors, RESOURCE_LIMIT for capacity/quotas, MEMORY_ALLOCATION for OOM,
// SESSION_CREATION_FAILED for runtime session creation, GENERIC for other native
// failures. Diagnostics use ruleforge_get_last_error_message().
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create(
    const char *bundle_path, ruleforge_program_t *out_program);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_reload(
    ruleforge_program_t program, const char *bundle_path);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create_session(
    ruleforge_program_t program, ruleforge_stateful_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_close(ruleforge_program_t program);
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_destroy(ruleforge_program_t program);

// --- Knowledge Base (Rules) Management ---
// Creates a new, empty Knowledge Base.
// Returns RULES_FORGE_OK on success, and sets 'out_kb' to the handle.
// On failure, 'out_kb' will be NULL.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_create(ruleforge_knowledge_base_t *out_kb);

// Loads RFL rules into the Knowledge Base from an in-memory source string.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_load_drl(ruleforge_knowledge_base_t kb,
                                                   const char *drl_source);

// Loads one or more RFL files and merges them into the Knowledge Base,
// resolving import statements against base_dirs (NULL = no extra search dirs).
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_load_drl_files(ruleforge_knowledge_base_t kb,
                                                         const char **file_paths,
                                                         int file_count,
                                                         const char **base_dirs,
                                                         int base_dir_count);

// Loads rules from a decision table CSV into the Knowledge Base.
// csv_source: The CSV content as a string.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_load_decision_table_csv(ruleforge_knowledge_base_t kb,
                                                                  const char *csv_source);

// Destroys a Knowledge Base and frees its associated resources.
// The handle becomes invalid after this call.
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_destroy(ruleforge_knowledge_base_t kb);
RULES_FORGE_C_API ruleforge_status_t ruleforge_kb_has_schema_type(
    ruleforge_knowledge_base_t kb, const char *type_name, int *out_exists);

// --- Stateful Session Management ---
// Creates a new Stateful Session from a Knowledge Base.
// Returns RULES_FORGE_OK on success, and sets 'out_session' to the handle.
// On failure, 'out_session' will be NULL.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_create(ruleforge_knowledge_base_t kb,
                                                      ruleforge_stateful_session_t *out_session);

// --- Continuous Session Management ---
// Continuous sessions are single-threaded and own all event/runtime state.
// Initialize config with this function before overriding bounded values.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_continuous_config_init(ruleforge_continuous_config_t *config);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_session_create(
    ruleforge_knowledge_base_t kb, const ruleforge_continuous_config_t *config,
    ruleforge_continuous_session_t *out_session);
// Pins the current Program generation, including its schema and script bindings.
// Uses the same config, output ownership, watermark and acknowledgement contracts.
// Use and destroy the session and its DataBind streams on the creating thread.
// Bundles with native modules are rejected because recovery can replay CALL.
// The config and its strings are copied. On failure *out_session is NULL.
RULES_FORGE_C_API ruleforge_status_t ruleforge_program_create_continuous_session(
    ruleforge_program_t program, const ruleforge_continuous_config_t *config,
    ruleforge_continuous_session_t *out_session);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_session_destroy(
    ruleforge_continuous_session_t session);

// Checks that a named entry point accepts a schema-imported fact type.
// Use on the session owner thread. Both names must be nonempty NUL-terminated
// strings and are borrowed for the call. Returns RULES_FORGE_OK for a known
// route or RULES_FORGE_ERROR_INVALID_ARGUMENT for an invalid session or route.
// This check leaves events, the watermark, and outstanding batches untouched.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_validate_route(
    ruleforge_continuous_session_t session, const char *entry_point, const char *fact_type);

// Commits an existing DataBindObject as one event. The session copies the
// object's value; ownership remains with the caller. event_id and entry_point
// must be non-NULL and out_result receives NULL on failure. The object's schema
// type must already be imported by the knowledge base.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push_data_bind_object(
    ruleforge_continuous_session_t session,
    ruleforge_data_bind_object_t object, const char *event_id,
    const char *entry_point, int64_t event_time_ms,
    ruleforge_continuous_result_t *out_result);

// Parses one schema-bound event payload (JSON or YAML) and commits one step.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push(
    ruleforge_continuous_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const void *data, size_t len,
    const char *event_id, const char *entry_point, int64_t event_time_ms,
    ruleforge_continuous_result_t *out_result);

// Selects all matching records (JSON, YAML, CSV, or XML) via path, reads
// per-event metadata from bound fields, and commits one atomic batch step.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_push_batch(
    ruleforge_continuous_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const void *data, size_t len,
    const char *path, const char *event_id_field,
    const char *event_time_field, const char *entry_point,
    ruleforge_continuous_result_t *out_result);

RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_advance_watermark(
    ruleforge_continuous_session_t session, int64_t watermark_ms,
    ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_drain(
    ruleforge_continuous_session_t session,
    ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_acknowledge(
    ruleforge_continuous_session_t session, uint64_t batch_id);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_get_metrics(
    ruleforge_continuous_session_t session,
    ruleforge_continuous_metrics_t *out_metrics);

// Incremental single-event (JSON/YAML) and path-selected batch (JSON/YAML/CSV/XML)
// continuous DataBind stream adapters.
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_stream_create(
    ruleforge_continuous_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const char *event_id,
    const char *entry_point, int64_t event_time_ms,
    ruleforge_continuous_data_bind_stream_t *out_stream);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_batch_stream_create(
    ruleforge_continuous_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const char *path,
    const char *event_id_field, const char *event_time_field,
    const char *entry_point,
    ruleforge_continuous_data_bind_stream_t *out_stream);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_feed(
    ruleforge_continuous_data_bind_stream_t stream, const void *data, size_t len);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_feed_file(
    ruleforge_continuous_data_bind_stream_t stream, const char *file_path);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_finish(
    ruleforge_continuous_data_bind_stream_t stream,
    ruleforge_continuous_result_t *out_result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_data_bind_stream_destroy(
    ruleforge_continuous_data_bind_stream_t stream);

// Result handles own immutable output fact snapshots. Borrowed fact handles
// returned by get_output become invalid when the result is destroyed.
RULES_FORGE_C_API ruleforge_continuous_step_status_t
ruleforge_continuous_result_get_status(ruleforge_continuous_result_t result);
RULES_FORGE_C_API uint64_t
ruleforge_continuous_result_get_batch_id(ruleforge_continuous_result_t result);
RULES_FORGE_C_API int
ruleforge_continuous_result_get_rules_fired(ruleforge_continuous_result_t result);
RULES_FORGE_C_API size_t
ruleforge_continuous_result_get_events_expired(ruleforge_continuous_result_t result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_result_get_watermark(
    ruleforge_continuous_result_t result, int64_t *out_watermark_ms,
    int *out_has_watermark);
RULES_FORGE_C_API int
ruleforge_continuous_result_get_output_count(ruleforge_continuous_result_t result);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_result_get_output(
    ruleforge_continuous_result_t result, int index, ruleforge_fact_t *out_fact);
RULES_FORGE_C_API ruleforge_status_t ruleforge_continuous_result_destroy(
    ruleforge_continuous_result_t result);

// Adds an existing DataBindObject as one fact. The session copies the object's
// value; ownership remains with the caller and the object may be reused. out_fact
// is optional. The object's schema type must already be imported by the session's
// knowledge base; insertion and consistency errors use the existing session
// status codes and ruleforge_get_last_error_message().
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_add_data_bind_object(
    ruleforge_stateful_session_t session, ruleforge_data_bind_object_t object,
    ruleforge_fact_t *out_fact);

// Adds an existing schema-bound DataBindValue as one fact. value must be an
// object whose fact_type schema was imported by the session's knowledge base.
// The session copies the value; ownership remains with the caller, which may
// free it immediately after this call. out_fact is optional and session-owned.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_add_data_bind_value(
    ruleforge_stateful_session_t session, const char *fact_type,
    const DataBindValue *value, ruleforge_fact_t *out_fact);

// Parses and inserts one or more schema-bound facts in the selected format
// (JSON, YAML, XML, CSV, or BINARY).
// - path: optional JSONPath / YPATH / CSVPath / XPath (NULL or empty = root).
// - select_all: 0 for single/first object; non-zero for all matching objects/rows
//   (required for CSV and XML).
// - out_facts: optional caller-freed array (release with ruleforge_fact_array_free()).
// - out_loaded_count: optional count of inserted facts.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_add_facts(
    ruleforge_stateful_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const void *data, size_t len,
    const char *path, int select_all,
    ruleforge_fact_t **out_facts, int *out_loaded_count);

// Creates an incremental schema-bound input stream (JSON, YAML, CSV, or XML).
// - path: optional JSONPath / YPATH / CSVPath / XPath (NULL or empty = root).
// - select_all: 0 for root/first match; non-zero for all matches/rows.
// A stream and its session must be used from the same thread. Destroying a
// session with an active stream is rejected.
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_create(
    ruleforge_stateful_session_t session, const char *fact_type,
    ruleforge_data_format_t format, const char *path, int select_all,
    ruleforge_data_bind_stream_t *out_stream);

// Feeds memory or a file into an incremental stream. A failed feed makes the
// stream unusable for further feed/finish calls; destroy it to release resources.
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_feed(
    ruleforge_data_bind_stream_t stream, const void *data, size_t len);
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_feed_file(
    ruleforge_data_bind_stream_t stream, const char *file_path);

// Finishes parsing and inserts all results. out_facts may be NULL; otherwise
// release the returned array with ruleforge_fact_array_free().
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_finish(
    ruleforge_data_bind_stream_t stream, ruleforge_fact_t **out_facts,
    int *out_loaded_count);
RULES_FORGE_C_API ruleforge_status_t ruleforge_data_bind_stream_destroy(
    ruleforge_data_bind_stream_t stream);

// Frees an array returned by schema-bound multi-fact input APIs.
RULES_FORGE_C_API void ruleforge_fact_array_free(ruleforge_fact_t *facts);

// Fires all rules in the Stateful Session.
// max_rules: Maximum number of rules to fire (-1 for unlimited).
//            Use this to prevent infinite loops in rules.
// out_fired_count: If not NULL, set to the number of rules fired.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_fire_all_rules(ruleforge_stateful_session_t session,
                                                              int max_rules, int *out_fired_count);

// Resets the Stateful Session, clearing all facts and rules execution state.
// This is necessary if the session becomes inconsistent after an error.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_reset(ruleforge_stateful_session_t session);

// Gets the number of facts currently in the session's working memory.
// Returns the fact count, or -1 on error.
RULES_FORGE_C_API int ruleforge_session_get_fact_count(ruleforge_stateful_session_t session);

// Executes a query on the Stateful Session.
// query_name: The name of the query to execute. Arguments follow parameter order.
// Pass NULL and a zero count for a parameterless query.
// out_query_result: On success, set to a handle for the query results. Must be destroyed with
// ruleforge_query_result_destroy(). Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_query(ruleforge_stateful_session_t session,
    const char *query_name, const ruleforge_query_argument_t *arguments,
    size_t argument_count, ruleforge_query_result_t *out_query_result);

// Destroys a Stateful Session and frees its associated resources.
// The handle becomes invalid after this call.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_destroy(ruleforge_stateful_session_t session);

// Sets schema validation mode for fact insertion in this session.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_set_validation_mode(ruleforge_stateful_session_t session,
                                      ruleforge_validation_mode_t mode);

// --- Session Observability ---
// Enables or disables execution tracing for the session.
// When enabled, rule firings, fact operations, and timing data are recorded.
// enabled: 1 to enable, 0 to disable.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_enable_tracing(ruleforge_stateful_session_t session,
                                                              int enabled);

// Gets the execution trace as a formatted string.
// include_network: If non-zero, includes RETE network propagation events.
// buffer: Pre-allocated buffer to copy the trace into.
// buffer_size: The size of the buffer.
// out_actual_length: On success, set to the actual length of the trace (excluding null terminator).
// Returns RULES_FORGE_OK on success. If buffer is too small, returns RULES_FORGE_ERROR_INVALID_ARGUMENT.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_execution_trace(ruleforge_stateful_session_t session, int include_network,
                                      char *buffer, size_t buffer_size, size_t *out_actual_length);

// Gets a summary of rule performance (fire counts, timing).
// buffer: Pre-allocated buffer to copy the summary into.
// buffer_size: The size of the buffer.
// out_actual_length: On success, set to the actual length of the summary.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_rule_performance_summary(ruleforge_stateful_session_t session, char *buffer,
                                               size_t buffer_size, size_t *out_actual_length);

// Clears all recorded trace events.
RULES_FORGE_C_API ruleforge_status_t ruleforge_session_clear_trace(ruleforge_stateful_session_t session);

// --- Session Memory Statistics ---
// Gets the current memory used by the session's arena allocator (in bytes).
// Returns the memory used, or -1 on error.
RULES_FORGE_C_API int64_t ruleforge_session_get_memory_used(ruleforge_stateful_session_t session);

// Gets the peak memory usage of the session's arena allocator (in bytes).
// Returns the peak memory, or -1 on error.
RULES_FORGE_C_API int64_t ruleforge_session_get_memory_peak(ruleforge_stateful_session_t session);

// Gets formatted memory statistics string.
// buffer: Pre-allocated buffer to copy the stats into.
// buffer_size: The size of the buffer.
// out_actual_length: On success, set to the actual length of the stats string.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_session_get_memory_stats(ruleforge_stateful_session_t session, char *buffer,
                                   size_t buffer_size, size_t *out_actual_length);

// --- Query Result Access ---
// Column names are in declaration order and valid until the result is destroyed.
// A NULL name or -1 column count indicates an invalid argument.
RULES_FORGE_C_API int ruleforge_query_result_get_column_count(ruleforge_query_result_t query_result);
RULES_FORGE_C_API const char *ruleforge_query_result_get_column_name(
    ruleforge_query_result_t query_result, size_t column);

// Cells borrow the session's fact or the result's value. A returned fact
// retains its working-memory identity and follows the session's fact lifetime.
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_result_get_cell(
    ruleforge_query_result_t query_result, size_t row, size_t column,
    ruleforge_query_cell_t *out_cell);

// Each view borrows text and bytes from its result. A mismatched collection
// access or out-of-range index returns RULES_FORGE_ERROR_INVALID_ARGUMENT.
// out_key is used by maps and is set to NULL for list and set elements.
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_value_read(
    ruleforge_query_value_t value, ruleforge_query_value_view_t *out_view);
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_value_get_element(
    ruleforge_query_value_t value, size_t index, ruleforge_query_value_t *out_key,
    ruleforge_query_cell_t *out_cell);

// Gets the number of results (rows) in a query result.
// Returns the number of results, or -1 on error.
RULES_FORGE_C_API int ruleforge_query_result_get_size(ruleforge_query_result_t query_result);

// Gets a fact from a specific result row and binding name.
// query_result: The query result handle.
// row_index: The 0-based index of the result row.
// binding_name: The name of the binding (e.g., "$customer", "$order").
// out_fact: On success, set to a borrowed fact handle. It remains valid while
//           the fact stays in the originating live session.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t
ruleforge_query_result_get_fact_at_index(ruleforge_query_result_t query_result, int row_index,
                                         const char *binding_name, ruleforge_fact_t *out_fact);

// Destroys a Query Result and frees its associated resources.
// The handle becomes invalid after this call.
RULES_FORGE_C_API ruleforge_status_t ruleforge_query_result_destroy(ruleforge_query_result_t query_result);

// --- Fact Field Access ---
// Gets a string field, or the canonical text of datetime/date/time/decimal/bigint/money.
// fact: The fact handle.
// field_name: The name of the field.
// buffer: A pre-allocated buffer to copy the string into.
// buffer_size: The size of the buffer.
// out_actual_length: On success, set to the actual length of the string (excluding null
// terminator). Returns RULES_FORGE_OK on success. If buffer is too small, returns
// RULES_FORGE_ERROR_INVALID_ARGUMENT and sets out_actual_length to the required size.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_string(ruleforge_fact_t fact,
                                                                const char *field_name,
                                                                char *buffer, size_t buffer_size,
                                                                size_t *out_actual_length);

// Gets a fact field as a double.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_double(ruleforge_fact_t fact,
                                                                const char *field_name,
                                                                double *out_value);

// Gets a fact field as an integer (64-bit).
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_int(ruleforge_fact_t fact,
                                                             const char *field_name,
                                                             int64_t *out_value);

// Gets an exact unsigned 64-bit field. Signed integers are not coerced.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_uint64(
    ruleforge_fact_t fact, const char *field_name, uint64_t *out_value);

// Gets an exact bytes field. out_actual_length is always set when the field exists.
// A NULL buffer is valid only when buffer_size is zero and can be used to query the size.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_bytes(
    ruleforge_fact_t fact, const char *field_name, uint8_t *buffer,
    size_t buffer_size, size_t *out_actual_length);

// Gets a fact field as a boolean.
// Returns RULES_FORGE_OK on success.
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_bool(
    ruleforge_fact_t fact, const char *field_name, int *out_value);

// Gets an enum field's symbolic name (when name_buffer and out_actual_length are
// non-NULL) and/or numeric value (when out_value is non-NULL).
RULES_FORGE_C_API ruleforge_status_t ruleforge_fact_get_field_as_enum(
    ruleforge_fact_t fact, const char *field_name, char *name_buffer,
    size_t buffer_size, size_t *out_actual_length, int64_t *out_value);

#ifdef __cplusplus
}
#endif

#endif // __RULES_FORGE_H__
