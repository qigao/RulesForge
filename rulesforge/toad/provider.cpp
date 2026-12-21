#include "script/script_provider.hpp"
#include <toad/types.h> // Complete toad_value_t before script.h declares C functions returning it.
#include <toad/script.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
struct ToadSession {
  std::thread::id owner = std::this_thread::get_id();
  toad_script_ctx_t *context = nullptr;
  toad_script_result_t *result = nullptr;
  std::vector<toad_script_module_t *> modules;
  struct Export {
    size_t module;
    std::string name;
    size_t arity;
  };
  std::vector<Export> exports;
  rf_script_limits limits{};
  bool active = false;
  toad_script_instance_t *pending_instance = nullptr;
};

static_assert(RF_SCRIPT_VALUE_NULL == TOAD_SCRIPT_VALUE_NULL &&
              RF_SCRIPT_VALUE_BOOL == TOAD_SCRIPT_VALUE_BOOL &&
              RF_SCRIPT_VALUE_INT64 == TOAD_SCRIPT_VALUE_INT64 &&
              RF_SCRIPT_VALUE_NUMBER == TOAD_SCRIPT_VALUE_NUMBER &&
              RF_SCRIPT_VALUE_STRING == TOAD_SCRIPT_VALUE_STRING &&
              RF_SCRIPT_VALUE_ARRAY == TOAD_SCRIPT_VALUE_ARRAY &&
              RF_SCRIPT_VALUE_RECORD == TOAD_SCRIPT_VALUE_RECORD);

template <class Value, class Entry>
struct ToadValueViews {
  std::deque<std::vector<Value>> arrays;
  std::deque<std::vector<Entry>> records;

  template <class Source>
  Value borrow(Source const& input) {
    Value output{};
    output.kind = static_cast<decltype(output.kind)>(input.kind);
    switch (input.kind) {
      case RF_SCRIPT_VALUE_NULL: break;
      case RF_SCRIPT_VALUE_BOOL: output.as.boolean = input.as.boolean; break;
      case RF_SCRIPT_VALUE_INT64: output.as.integer = input.as.integer; break;
      case RF_SCRIPT_VALUE_NUMBER: output.as.number = input.as.number; break;
      case RF_SCRIPT_VALUE_STRING:
        output.as.string = {input.as.string.data, input.as.string.size};
        break;
      case RF_SCRIPT_VALUE_ARRAY: {
        auto& items = arrays.emplace_back(input.as.array.count);
        for (size_t i = 0; i < items.size(); ++i) items[i] = borrow(input.as.array.items[i]);
        output.as.array = {items.data(), items.size()};
        break;
      }
      case RF_SCRIPT_VALUE_RECORD: {
        auto& entries = records.emplace_back(input.as.record.count);
        for (size_t i = 0; i < entries.size(); ++i) {
          auto const& entry = input.as.record.entries[i];
          entries[i] = {{entry.key.data, entry.key.size}, borrow(entry.value)};
        }
        output.as.record = {entries.data(), entries.size()};
        break;
      }
      default: throw std::invalid_argument("Unsupported script value kind");
    }
    return output;
  }
};

int status_from_toad(int status) {
  switch (status) {
    case TOAD_SCRIPT_STATUS_OUT_OF_MEMORY: return RF_SCRIPT_OUT_OF_MEMORY;
    case TOAD_SCRIPT_STATUS_WRONG_THREAD: return RF_SCRIPT_WRONG_THREAD;
    case TOAD_SCRIPT_STATUS_INVALID_ARGUMENT: return RF_SCRIPT_INVALID_ARGUMENT;
    case TOAD_SCRIPT_STATUS_INVALID_STATE: return RF_SCRIPT_INVALID_STATE;
    case TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED: return RF_SCRIPT_LIMIT_EXCEEDED;
    case TOAD_SCRIPT_STATUS_PARSE_ERROR: return RF_SCRIPT_COMPILE_ERROR;
    case TOAD_SCRIPT_STATUS_VALIDATION_ERROR: return RF_SCRIPT_VALIDATION_ERROR;
    case TOAD_SCRIPT_STATUS_REENTRANT_CALL: return RF_SCRIPT_REENTRANT_CALL;
    default: return RF_SCRIPT_RUNTIME_ERROR;
  }
}

int error(ToadSession &s, rf_script_diagnostic &d, int status) {
  rf_script_failure(d, status_from_toad(status), "Toad operation failed");
  toad_script_error_info_t e{};
  e.struct_size = sizeof(e);
  if (s.result && toad_script_result_get_error(s.result, &e) == TOAD_SCRIPT_STATUS_OK) {
    d.phase = e.phase;
    d.line = e.line;
    d.column = e.column;
    std::snprintf(d.message, sizeof(d.message), "Toad status=%d module=%.*s function=%.*s: %.*s", status,
                  static_cast<int>(std::min(e.module_name.size, size_t(128))),
                  e.module_name.data ? e.module_name.data : "",
                  static_cast<int>(std::min(e.function_name.size, size_t(128))),
                  e.function_name.data ? e.function_name.data : "",
                  static_cast<int>(std::min(e.message.size, size_t(700))),
                  e.message.data ? e.message.data : "");
  }
  return d.status;
}

int combine_cleanup_error(rf_script_diagnostic &d, rf_script_diagnostic const &primary,
                          rf_script_diagnostic const &cleanup_diag) {
  if (!primary.status) {
    d = cleanup_diag;
    return cleanup_diag.status;
  }
  d = primary;
  std::snprintf(d.message, sizeof(d.message), "%.700s | cleanup status=%d: %.275s",
                primary.message, cleanup_diag.status, cleanup_diag.message);
  return cleanup_diag.status;
}

bool deny_plugin(const char *, void *) { return false; }

int cleanup(ToadSession &s, rf_script_diagnostic &d) {
  if (s.pending_instance) {
    int status = toad_script_instance_destroy(s.pending_instance, s.result);
    if (status)
      return error(s, d, status);
    s.pending_instance = nullptr;
  }
  for (auto it = s.modules.rbegin(); it != s.modules.rend(); ++it) {
    if (!*it)
      continue;
    int status = toad_script_module_destroy(*it, s.result);
    if (status)
      return error(s, d, status);
    *it = nullptr;
  }
  if (s.result)
    toad_script_result_destroy(s.result);
  s.result = nullptr;
  if (s.context)
    toad_script_free(s.context);
  s.context = nullptr;
  return 0;
}

int create_instance(ToadSession &s, size_t binding, toad_script_instance_t **instance,
                    toad_script_export_handle_t *handle, rf_script_diagnostic &d) {
  auto &e = s.exports.at(binding);
  toad_script_instance_options_t options;
  toad_script_instance_options_init(&options);
  options.mode = TOAD_SCRIPT_EXEC_INTERPRETER;
  options.max_retained_bytes = s.limits.retained_bytes;
  options.max_stack_bytes = s.limits.stack_bytes;
  options.max_recursion = s.limits.recursion;
  options.max_value_depth = s.limits.value_depth;
  options.max_value_nodes = s.limits.value_nodes;
  options.max_result_bytes = s.limits.value_bytes;
  int status = toad_script_instance_create(s.modules.at(e.module), &options, s.result, instance);
  if (status)
    return error(s, d, status);
  status = toad_script_instance_resolve_export(*instance, {e.name.data(), e.name.size()}, s.result,
                                               handle);
  if (status)
    return error(s, d, status);
  toad_script_export_info_t info{};
  info.struct_size = sizeof(info);
  status = toad_script_instance_get_export_info(*instance, *handle, s.result, &info);
  if (status)
    return error(s, d, status);
  if (e.arity < info.min_arity || e.arity > info.max_arity)
    return rf_script_failure(d, RF_SCRIPT_VALIDATION_ERROR,
                      "Export arity does not match binding");
  return 0;
}

int open_impl(void *, rf_script_open *request) {
  if (!request || request->struct_size != sizeof(*request))
    return RF_SCRIPT_INVALID_ARGUMENT;
  request->session = nullptr;
  if (std::strcmp(toad_script_version(), TOAD_SCRIPT_VERSION_STRING) != 0)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_STATE,
                             "Loaded Toad runtime does not match the selected SDK");
  std::unique_ptr<ToadSession> s(new (std::nothrow) ToadSession);
  if (!s)
    return rf_script_failure(request->diagnostic, RF_SCRIPT_OUT_OF_MEMORY,
                      "Script session allocation failed");
  s->limits = request->limits;
  try {
    if (!request->modules || !request->module_count || !request->exports || !request->export_count)
      return rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_ARGUMENT,
                        "Empty script deployment");
    if (request->native_plugin_count > RF_SCRIPT_NATIVE_MODULE_LIMIT ||
        (request->native_plugin_count && (!request->native_registry || !request->native_plugins)))
      return rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_ARGUMENT,
                        "Invalid native module deployment");
    s->context =
        toad_script_init_with_plugin_authorizer(TOAD_SCRIPT_INIT_BARE, deny_plugin, nullptr);
    if (!s->context)
      throw std::bad_alloc();
    toad_script_memory_policy_t memory;
    if (toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SERVICE, &memory))
      throw std::runtime_error("Cannot initialize Toad memory policy");
    memory.max_context_bytes = s->limits.retained_bytes;
    memory.max_task_bytes = s->limits.retained_bytes;
    memory.max_external_value_bytes = s->limits.value_bytes;
    memory.scratch_trim_threshold_bytes =
        std::min(memory.scratch_trim_threshold_bytes, memory.max_context_bytes);
    if (toad_script_set_memory_policy(s->context, &memory))
      throw std::length_error("Toad context memory policy rejected");
    int status = toad_script_result_create(s->context, &s->result);
    if (status)
      throw std::bad_alloc();
    for (size_t i = 0; i < request->native_plugin_count; ++i) {
      status = toad_script_context_register_plugin(s->context, request->native_registry,
                                                   request->native_plugins[i], s->result);
      if (status) {
        status = error(*s, request->diagnostic, status);
        break;
      }
    }
    s->modules.resize(request->module_count);
    for (size_t i = 0; !status && i < request->module_count; ++i) {
      toad_script_module_options_t options;
      toad_script_module_options_init(&options);
      auto const& module = request->modules[i];
      options.module_name = {module.name.data, module.name.size};
      options.flags = TOAD_SCRIPT_MODULE_EXPLICIT_CALLS;
      options.max_source_bytes = s->limits.source_bytes;
      status = toad_script_module_compile(s->context, {module.source.data, module.source.size}, &options,
                                          s->result, &s->modules[i]);
      if (status) {
        status = error(*s, request->diagnostic, status);
        break;
      }
    }
    if (!status) {
      for (size_t i = 0; i < request->export_count; ++i) {
        auto const &e = request->exports[i];
        if (e.module_index >= s->modules.size()) {
          status = rf_script_failure(request->diagnostic, RF_SCRIPT_INVALID_ARGUMENT,
                              "Invalid module index");
          break;
        }
        s->exports.push_back({e.module_index, std::string(e.name.data, e.name.size), e.arity});
        auto &instance = s->pending_instance;
        toad_script_export_handle_t handle = 0;
        status = create_instance(*s, i, &instance, &handle, request->diagnostic);
        if (instance) {
          rf_script_diagnostic destroy_diag{};
          int closed = toad_script_instance_destroy(instance, s->result);
          if (closed) {
            error(*s, destroy_diag, closed);
            status = combine_cleanup_error(request->diagnostic,
                                           status ? request->diagnostic : rf_script_diagnostic{},
                                           destroy_diag);
            break;
          }
          instance = nullptr;
        }
        if (status)
          break;
      }
    }
    if (!status) {
      request->session = reinterpret_cast<rf_script_session*>(s.release());
      return 0;
    }
    auto saved = request->diagnostic;
    rf_script_diagnostic cleanup_diag{};
    if (cleanup(*s, cleanup_diag)) {
      request->session = reinterpret_cast<rf_script_session*>(s.release());
      return combine_cleanup_error(request->diagnostic, saved, cleanup_diag);
    }
    request->diagnostic = saved;
    return status;
  } catch (std::bad_alloc const &) {
    rf_script_failure(request->diagnostic, RF_SCRIPT_OUT_OF_MEMORY,
               "Script session allocation failed");
  } catch (std::length_error const &e) {
    rf_script_failure(request->diagnostic, RF_SCRIPT_LIMIT_EXCEEDED, e.what());
  } catch (std::exception const &e) {
    rf_script_failure(request->diagnostic, RF_SCRIPT_RUNTIME_ERROR, e.what());
  }
  auto saved = request->diagnostic;
  rf_script_diagnostic cleanup_diag{};
  if (cleanup(*s, cleanup_diag)) {
    request->session = reinterpret_cast<rf_script_session*>(s.release());
    return combine_cleanup_error(request->diagnostic, saved, cleanup_diag);
  }
  request->diagnostic = saved;
  return saved.status;
}

int invoke_impl(void *, rf_script_call *r) {
  if (!r || r->struct_size != sizeof(*r) || !r->session || !r->sink)
    return RF_SCRIPT_INVALID_ARGUMENT;
  auto &s = *reinterpret_cast<ToadSession*>(r->session);
  if (s.owner != std::this_thread::get_id())
    return rf_script_failure(r->diagnostic, RF_SCRIPT_WRONG_THREAD,
                      "Script owner thread mismatch");
  if (s.active)
    return rf_script_failure(r->diagnostic, RF_SCRIPT_REENTRANT_CALL, "Reentrant script call");
  if (r->binding >= s.exports.size() || r->argument_count != s.exports[r->binding].arity ||
      (r->argument_count && !r->arguments))
    return rf_script_failure(r->diagnostic, RF_SCRIPT_INVALID_ARGUMENT,
                      "Invalid script binding/arguments");
  s.active = true;
  struct Active {
    bool &v;
    ~Active() { v = false; }
  } active{s.active};
  auto &instance = s.pending_instance;
  if (instance)
    return rf_script_failure(r->diagnostic, RF_SCRIPT_INVALID_STATE,
                      "Previous instance cleanup failed");
  int status = 0;
  try {
    toad_script_export_handle_t handle = 0;
    status = create_instance(s, r->binding, &instance, &handle, r->diagnostic);
    if (!status) {
      toad_script_call_options_t options;
      toad_script_call_options_init(&options);
      options.max_steps = s.limits.steps;
      options.max_loop_iterations = s.limits.loops;
      options.max_recursion = s.limits.recursion;
      options.max_result_bytes = s.limits.value_bytes;
      ToadValueViews<toad_script_value_view_t, toad_script_record_entry_view_t> inputs;
      std::vector<toad_script_value_view_t> arguments;
      arguments.reserve(r->argument_count);
      for (size_t i = 0; i < r->argument_count; ++i)
        arguments.push_back(inputs.borrow(r->arguments[i]));
      status = toad_script_instance_call(instance, handle, arguments.data(), arguments.size(),
                                         &options, s.result);
      if (status)
        status = error(s, r->diagnostic, status);
      else {
        toad_script_value_view_t value{};
        status = toad_script_result_get_value(s.result, &value);
        if (status)
          status = error(s, r->diagnostic, status);
        else {
          ToadValueViews<rf_script_value_view, rf_script_record_entry_view> outputs;
          auto result = outputs.borrow(value);
          status = r->sink(r->sink_context, &result);
          if (status) rf_script_failure(r->diagnostic, status, "Script result rejected by host");
        }
      }
    }
  } catch (std::bad_alloc const &) {
    status = rf_script_failure(r->diagnostic, RF_SCRIPT_OUT_OF_MEMORY,
                        "Script call allocation failed");
  } catch (std::exception const &e) {
    status = rf_script_failure(r->diagnostic, RF_SCRIPT_RUNTIME_ERROR, e.what());
  }
  if (instance) {
    rf_script_diagnostic destroy_diag{};
    int closed = toad_script_instance_destroy(instance, s.result);
    if (closed) {
      error(s, destroy_diag, closed);
      return combine_cleanup_error(r->diagnostic, status ? r->diagnostic : rf_script_diagnostic{},
                                   destroy_diag);
    }
    instance = nullptr;
  }
  toad_script_result_reset(s.result);
  return status;
}

int close_impl(void *, rf_script_close *r) {
  if (!r || r->struct_size != sizeof(*r) || !r->session)
    return RF_SCRIPT_INVALID_ARGUMENT;
  auto &s = *reinterpret_cast<ToadSession*>(r->session);
  if (s.owner != std::this_thread::get_id())
    return rf_script_failure(r->diagnostic, RF_SCRIPT_WRONG_THREAD,
                      "Script owner thread mismatch");
  if (s.active)
    return rf_script_failure(r->diagnostic, RF_SCRIPT_REENTRANT_CALL, "Script call is active");
  int status = cleanup(s, r->diagnostic);
  if (!status) {
    delete &s;
    r->session = nullptr;
  }
  return status;
}

} // namespace

RF_SCRIPT_PLUGIN(rulesforge_toad, RF_TOAD_PLUGIN_ID, RulesForgeToad);
