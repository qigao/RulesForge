#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct cmeta_plugin_registry cmeta_plugin_registry;
typedef struct cmeta_plugin_ref cmeta_plugin_ref;

typedef enum rf_script_status {
  RF_SCRIPT_OK = 0,
  RF_SCRIPT_INVALID_ARGUMENT = 1,
  RF_SCRIPT_OUT_OF_MEMORY = 2,
  RF_SCRIPT_WRONG_THREAD = 3,
  RF_SCRIPT_INVALID_STATE = 4,
  RF_SCRIPT_COMPILE_ERROR = 6,
  RF_SCRIPT_VALIDATION_ERROR = 7,
  RF_SCRIPT_LIMIT_EXCEEDED = 8,
  RF_SCRIPT_RUNTIME_ERROR = 14,
  RF_SCRIPT_REENTRANT_CALL = 16,
  RF_SCRIPT_UNSUPPORTED = 18,
} rf_script_status;

typedef struct rf_script_text {
  const char *data;
  size_t size;
} rf_script_text;

typedef enum rf_script_value_kind {
  RF_SCRIPT_VALUE_NULL,
  RF_SCRIPT_VALUE_BOOL,
  RF_SCRIPT_VALUE_INT64,
  RF_SCRIPT_VALUE_NUMBER,
  RF_SCRIPT_VALUE_STRING,
  RF_SCRIPT_VALUE_ARRAY,
  RF_SCRIPT_VALUE_RECORD,
} rf_script_value_kind;

typedef struct rf_script_value_view rf_script_value_view;
typedef struct rf_script_record_entry_view rf_script_record_entry_view;
struct rf_script_value_view {
  rf_script_value_kind kind;
  union {
    uint8_t boolean;
    int64_t integer;
    double number;
    rf_script_text string;
    struct { const rf_script_value_view *items; size_t count; } array;
    struct { const rf_script_record_entry_view *entries; size_t count; } record;
  } as;
};

struct rf_script_record_entry_view {
  rf_script_text key;
  rf_script_value_view value;
};

/* Internal native protocol. All pointers are borrowed for the synchronous call,
 * except session, whose provider owns storage until a successful close. */
typedef struct rf_script_module_source {
  rf_script_text name;
  rf_script_text source;
} rf_script_module_source;

typedef struct rf_script_export {
  size_t module_index;
  rf_script_text name;
  size_t arity;
} rf_script_export;

typedef struct rf_script_limits {
  size_t source_bytes;
  size_t value_bytes;
  size_t value_nodes;
  uint32_t value_depth;
  uint32_t steps;
  uint32_t loops;
  uint32_t recursion;
  size_t retained_bytes;
  size_t stack_bytes;
} rf_script_limits;

typedef struct rf_script_diagnostic {
  int status;
  uint32_t phase;
  uint32_t line;
  uint32_t column;
  char message[1024];
} rf_script_diagnostic;

typedef struct rf_script_session rf_script_session;
enum { RF_SCRIPT_NATIVE_MODULE_LIMIT = 16 };
typedef struct rf_script_open {
  size_t struct_size;
  const rf_script_module_source *modules;
  size_t module_count;
  const rf_script_export *exports;
  size_t export_count;
  rf_script_limits limits;
  rf_script_session *session;
  rf_script_diagnostic diagnostic;
  /* Borrowed from the pinned Program generation. The provider owns acquired leases. */
  cmeta_plugin_registry *native_registry;
  const cmeta_plugin_ref *native_plugins;
  size_t native_plugin_count;
  bool require_replayable;
} rf_script_open;

typedef int (*rf_script_result_sink)(void *, const rf_script_value_view *);
typedef struct rf_script_call {
  size_t struct_size;
  rf_script_session *session;
  size_t binding;
  const rf_script_value_view *arguments;
  size_t argument_count;
  rf_script_result_sink sink;
  void *sink_context;
  rf_script_diagnostic diagnostic;
} rf_script_call;

typedef struct rf_script_close {
  size_t struct_size;
  rf_script_session *session;
  rf_script_diagnostic diagnostic;
} rf_script_close;
