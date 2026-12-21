// Include the header file to get type definitions
#include "rules_forge.h"

// Include C string handling
#include <core/fmt.h>
#include <climits>
#include <filesystem>
#include <iterator>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>


// Include C++ backend
#include "diagnostics/errors.hpp"
#include "diagnostics/exceptions.hpp"
#include "model/data_bind_fact.hpp"
#include "runtime/continuous_session.hpp"
#include "runtime/knowledge_base.hpp"
#include "runtime/query_result.hpp"
#include "script/script_program.hpp"
#include "runtime/stateful_session.hpp"
#include "rfl_parser.hpp"


#include <data_bind.h>

using namespace rulesforge;

namespace {
thread_local char last_error[1024] = "";

static void set_error(const char *msg) { fmt(last_error, sizeof(last_error), "{}", msg); }

static void set_error_fmt(const char *prefix, const char *detail) {
  fmt(last_error, sizeof(last_error), "{}{}", prefix, detail);
}

static char const *data_bind_error_detail(DataBindStatus status, DataBindError const &error) {
  if (error.message[0] != '\0') {
    return error.message;
  }
  char const *status_name = data_bind_status_name(status);
  return status_name ? status_name : "unknown DataBind error";
}

static ruleforge_status_t map_session_inconsistent(SessionInconsistentException const &e) {
  set_error(e.what());
  return RULES_FORGE_ERROR_SESSION_INCONSISTENT;
}

static std::string unqualified_type_name(std::string const &type_name) {
  auto const dot = type_name.find_last_of('.');
  return dot == std::string::npos ? type_name : type_name.substr(dot + 1);
}

static bool is_schema_imported_fact_type(StatefulSession const &session, char const *fact_type) {
  if (!fact_type) {
    return false;
  }
  auto const kb = session.get_knowledge_base();
  if (!kb) {
    return false;
  }
  std::string const requested(fact_type);
  for (auto const &decl : kb->get_parser_state().parsed_declarations) {
    if (decl.annotations.find("schema_source") == decl.annotations.end()) {
      continue;
    }
    if (decl.type_name == requested || unqualified_type_name(decl.type_name) == requested) {
      return true;
    }
  }
  return false;
}

static bool is_schema_imported_fact_type(KnowledgeBase const &kb, char const *fact_type) {
  return fact_type != nullptr && kb.has_data_bind_type(fact_type);
}

static ruleforge_status_t require_schema_imported_fact_type(StatefulSession const &session,
                                                            char const *fact_type) {
  if (is_schema_imported_fact_type(session, fact_type)) {
    return RULES_FORGE_OK;
  }
  fmt(last_error, sizeof(last_error),
      "External input fact type '{}' must be imported into the knowledge base from a .schema file.",
      fact_type ? fact_type : "<null>");
  return RULES_FORGE_ERROR_INVALID_ARGUMENT;
}

static ruleforge_status_t require_schema_imported_fact_type(KnowledgeBase const &kb,
                                                            char const *fact_type) {
  if (is_schema_imported_fact_type(kb, fact_type)) {
    return RULES_FORGE_OK;
  }
  fmt(last_error, sizeof(last_error),
      "External input fact type '{}' must be imported into the knowledge base from a .schema file.",
      fact_type ? fact_type : "<null>");
  return RULES_FORGE_ERROR_INVALID_ARGUMENT;
}

struct DataBindHandleDeleter {
  void operator()(DataBind *codec) const { data_bind_free(codec); }
};

struct DataBindValueDeleter {
  void operator()(DataBindValue *value) const { data_bind_value_free(value); }
};

struct DataBindObjectDeleter {
  void operator()(DataBindObject *object) const { data_bind_object_free(object); }
};

struct DataBindStreamDeleter {
  void operator()(data_bind_stream_t *stream) const { data_bind_stream_destroy(stream); }
};

using DataBindHandle = std::shared_ptr<DataBind>;
using DataBindValueHandle = std::unique_ptr<DataBindValue, DataBindValueDeleter>;
using DataBindObjectHandle = std::unique_ptr<DataBindObject, DataBindObjectDeleter>;
using DataBindStreamHandle = std::unique_ptr<data_bind_stream_t, DataBindStreamDeleter>;

constexpr int kMinimumDataBindVersion = 30000;
constexpr int kRequiredDataBindAbi = 15;

struct DataBindView {
  DataBind *value = nullptr;
  DataBind *get() const { return value; }
  explicit operator bool() const { return value != nullptr; }
};

static DataBindView get_kb_data_bind_or_set_error(KnowledgeBase const &kb, char const *fact_type) {
  if (!fact_type) {
    set_error("Fact type is NULL");
    return {};
  }
  DataBind *codec = kb.find_data_bind_codec(fact_type);
  auto const *imported_path = kb.find_data_bind_schema_path(fact_type);
  if (!codec || !imported_path) {
    fmt(last_error, sizeof(last_error),
        "Fact type '{}' is not provided by an imported DataBind schema.", fact_type);
    return {};
  }
  return {codec};
}

static ruleforge_status_t insert_data_bind_fact(StatefulSession &session, char const *fact_type,
                                                DataBindValue const *value,
                                                ruleforge_fact_t *out_fact) {
  if (!fact_type || !value) {
    set_error("Fact type or bound value is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (data_bind_value_kind(value) != DATA_BIND_VALUE_OBJECT) {
    set_error("DataBind result is not an object fact");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  Fact *fact = session.create_fact(fact_type);
  auto const kb = session.get_knowledge_base();
  DataBind *codec = kb ? kb->find_data_bind_codec(fact_type) : nullptr;
  if (!populate_fact_from_data_bind_value(*fact, value, codec, fact_type)) {
    session.fact_store().release_fact(fact);
    set_error("Failed to convert DataBind result to fact");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  session.add_fact(fact);
  if (out_fact) {
    *out_fact = reinterpret_cast<ruleforge_fact_t>(fact);
  }
  return RULES_FORGE_OK;
}

static ruleforge_status_t insert_data_bind_fact_list(StatefulSession &session,
                                                     char const *fact_type,
                                                     DataBindValue const *value,
                                                     ruleforge_fact_t **out_facts,
                                                     int *out_loaded_count) {
  if (out_facts) {
    *out_facts = nullptr;
  }
  if (out_loaded_count) {
    *out_loaded_count = 0;
  }
  if (!fact_type || !value) {
    set_error("Fact type or bound value list is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (data_bind_value_kind(value) != DATA_BIND_VALUE_LIST) {
    set_error("DataBind all-result is not a list");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  size_t count = data_bind_value_count(value);

  // Phase 1: validate all items and build fact objects BEFORE inserting any.
  // This ensures we do not leave the session with partially inserted facts if
  // a later item is invalid.
  struct BuiltFact {
    Fact *fact;
  };
  std::vector<BuiltFact> built;
  built.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    DataBindValue const *item = data_bind_value_at(value, i);
    if (!item || data_bind_value_kind(item) != DATA_BIND_VALUE_OBJECT) {
      set_error("DataBind list item is not an object fact");
      // Facts created so far are arena-owned; they will be freed with the session.
      // They have NOT been add_fact'd yet, so working memory is still clean.
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    Fact *fact = session.create_fact(fact_type);
    auto const kb = session.get_knowledge_base();
    DataBind *codec = kb ? kb->find_data_bind_codec(fact_type) : nullptr;
    if (!populate_fact_from_data_bind_value(*fact, item, codec, fact_type)) {
      set_error("Failed to convert DataBind list item to fact");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    built.push_back({fact});
  }

  std::unique_ptr<ruleforge_fact_t, decltype(&std::free)> fact_array(nullptr, &std::free);
  if (out_facts && !built.empty()) {
    fact_array.reset(
        static_cast<ruleforge_fact_t *>(std::calloc(built.size(), sizeof(ruleforge_fact_t))));
    if (!fact_array) {
      set_error("Failed to allocate fact handle array");
      return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
    }
  }

  // Phase 2: all validation and output allocation succeeded; commit the facts.
  std::vector<Fact *> facts_to_insert;
  facts_to_insert.reserve(built.size());
  for (auto const &built_fact : built) {
    facts_to_insert.push_back(built_fact.fact);
  }
  session.add_facts(facts_to_insert);
  for (size_t i = 0; i < built.size(); ++i) {
    if (fact_array) {
      fact_array.get()[i] = reinterpret_cast<ruleforge_fact_t>(built[i].fact);
    }
  }

  if (out_facts) {
    *out_facts = fact_array.release();
  }
  if (out_loaded_count) {
    *out_loaded_count = static_cast<int>(built.size());
  }
  return RULES_FORGE_OK;
}

struct KnowledgeBaseWrapper {
  std::shared_ptr<KnowledgeBase> kb;
  std::vector<cmeta_data_desc const *> external_cmeta_types;
  std::vector<CmetaFunctionDescriptor> cmeta_functions;
};

static void replay_cmeta_functions(KnowledgeBase &kb,
                                   std::vector<CmetaFunctionDescriptor> const &fns) {
  for (auto const &fn : fns) {
    kb.register_cmeta_function(fn.desc, fn.invoke, fn.user_data);
  }
}

thread_local CmetaValueMaterializer g_tls_cmeta_materializer;

} // namespace

ruleforge_status_t ruleforge_init() {
  int const library_version = data_bind_library_version();
  int const library_abi = data_bind_abi_version();
  if (library_version < kMinimumDataBindVersion || library_abi != kRequiredDataBindAbi ||
      DATA_BIND_ABI_VERSION != kRequiredDataBindAbi) {
    fmt(last_error, sizeof(last_error),
        "Incompatible DataBind library: need version >= 3.0.0 with ABI {}, got {} with ABI {}",
        kRequiredDataBindAbi, data_bind_version_string() ? data_bind_version_string() : "<unknown>",
        library_abi);
    return RULES_FORGE_ERROR_GENERIC;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_cleanup() {
  g_tls_cmeta_materializer.clear();
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

const char *ruleforge_get_last_error_message() { return last_error; }

const char *ruleforge_get_version() { return RULESFORGE_VERSION_STRING; }

ruleforge_status_t ruleforge_kb_create(ruleforge_knowledge_base_t *out_kb) {
  if (!out_kb) {
    set_error("Output Knowledge Base pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto kb_wrapper = new KnowledgeBaseWrapper();
    kb_wrapper->kb = KnowledgeBase::create_empty();
    *out_kb = reinterpret_cast<ruleforge_knowledge_base_t>(kb_wrapper);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to create Knowledge Base: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_register_cmeta_type(ruleforge_knowledge_base_t kb,
                                                    const cmeta_data_desc *desc,
                                                    uint32_t *out_type_id) {
  if (out_type_id) *out_type_id = 0;
  if (!kb || !desc) {
    set_error("Knowledge Base or CMeta descriptor is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);
    if (!kb_wrapper->kb) {
      set_error("Knowledge Base is not initialized");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    size_t const before = kb_wrapper->kb->type_catalog().external_cmeta_descs().size();
    uint32_t const type_id = kb_wrapper->kb->register_cmeta_type(desc);
    if (kb_wrapper->kb->type_catalog().external_cmeta_descs().size() > before) {
      kb_wrapper->external_cmeta_types.push_back(desc);
    }
    if (out_type_id) *out_type_id = type_id;
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to register CMeta type: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_find_type_id(ruleforge_knowledge_base_t kb,
                                             const char *type_name,
                                             uint32_t *out_type_id) {
  if (out_type_id) *out_type_id = 0;
  if (!kb || !type_name || !out_type_id) {
    set_error("Knowledge Base, type name, or output type_id pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper const *>(kb);
  if (!kb_wrapper->kb) {
    set_error("Knowledge Base is not initialized");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *td = kb_wrapper->kb->type_catalog().find_by_name(type_name);
  if (!td) {
    set_error_fmt("Unknown type in Knowledge Base: ", type_name);
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_type_id = td->type_id;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_kb_get_type_desc(ruleforge_knowledge_base_t kb,
                                              uint32_t type_id,
                                              const cmeta_data_desc **out_desc) {
  if (out_desc) *out_desc = nullptr;
  if (!kb || !out_desc || type_id == 0) {
    set_error("Knowledge Base, type_id, or output descriptor pointer is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper const *>(kb);
  if (!kb_wrapper->kb) {
    set_error("Knowledge Base is not initialized");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *td = kb_wrapper->kb->type_catalog().find_by_id(type_id);
  if (!td || !td->cmeta_desc) {
    set_error("Type ID not found in Knowledge Base");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_desc = td->cmeta_desc;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_kb_register_cmeta_function(
    ruleforge_knowledge_base_t kb, const cmeta_function_desc *fn,
    ruleforge_cmeta_function_invoke_fn invoke, void *user_data) {
  if (!kb || !fn || !invoke) {
    set_error("Knowledge Base, function descriptor, or invoker is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);
    if (!kb_wrapper->kb) {
      set_error("Knowledge Base is not initialized");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    kb_wrapper->kb->register_cmeta_function(fn, invoke, user_data);
    bool updated = false;
    for (auto &existing : kb_wrapper->cmeta_functions) {
      if (existing.name == fn->name) {
        existing = CmetaFunctionDescriptor{fn->name, fn, invoke, user_data};
        updated = true;
        break;
      }
    }
    if (!updated) {
      kb_wrapper->cmeta_functions.push_back(
          CmetaFunctionDescriptor{fn->name, fn, invoke, user_data});
    }
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to register CMeta function: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_load_rfl(ruleforge_knowledge_base_t kb, const char *rfl_source) {
  if (!kb) {
    set_error("Knowledge Base handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!rfl_source) {
    set_error("RFL source is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    ParsingResult result;
    auto kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);

    auto compiled_kb = build_knowledge_base(
        rfl_source, result, "C_API_Source", true, {}, kb_wrapper->external_cmeta_types);

    if (!result.success || !compiled_kb) {
      std::string error_msg = "RFL compilation failed: ";
      for (const auto &err : result.errors) {
        error_msg += err.to_string() + "; ";
      }
      if (result.errors.empty()) {
        error_msg += "Unknown compilation error.";
      }
      fmt(last_error, sizeof(last_error), "{}", error_msg);
      return RULES_FORGE_ERROR_COMPILATION_FAILED;
    }

    replay_cmeta_functions(*compiled_kb, kb_wrapper->cmeta_functions);
    kb_wrapper->kb = std::move(compiled_kb);

    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to load RFL: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_load_rfl_files(ruleforge_knowledge_base_t kb,
                                               const char **file_paths, int file_count,
                                               const char **base_dirs, int base_dir_count) {
  if (!kb || !file_paths || file_count <= 0) {
    set_error("Invalid arguments");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);
    std::vector<std::string> files;
    for (int i = 0; i < file_count; i++) {
      if (file_paths[i]) {
        files.emplace_back(file_paths[i]);
      }
    }

    std::vector<std::string> dirs;
    for (int i = 0; i < base_dir_count; i++) {
      if (base_dirs[i]) {
        dirs.emplace_back(base_dirs[i]);
      }
    }
    if (files.size() == 1 && dirs.empty()) {
      dirs.push_back(std::filesystem::path(files[0]).parent_path().string());
    }

    ParsingResult result;
    auto compiled_kb =
        build_knowledge_base(files, dirs, result, kb_wrapper->external_cmeta_types);

    if (!result.success || !compiled_kb) {
      std::string error_msg = "RFL compilation failed: ";
      for (const auto &err : result.errors) {
        error_msg += err.to_string() + "; ";
      }
      if (result.errors.empty()) {
        error_msg += "Unknown compilation error.";
      }
      fmt(last_error, sizeof(last_error), "{}", error_msg);
      return RULES_FORGE_ERROR_COMPILATION_FAILED;
    }

    replay_cmeta_functions(*compiled_kb, kb_wrapper->cmeta_functions);
    kb_wrapper->kb = std::move(compiled_kb);

    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to load RFL files: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_load_decision_table_csv(ruleforge_knowledge_base_t kb,
                                                        const char *csv_source) {
  if (!kb) {
    set_error("Knowledge Base handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!csv_source) {
    set_error("CSV source is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    ParsingResult result;
    auto kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);

    auto compiled_kb = build_knowledge_base_from_csv_string(csv_source, result, "C_API_CSV_Source");

    if (!result.success || !compiled_kb) {
      std::string error_msg = "Decision table compilation failed: ";
      for (const auto &err : result.errors) {
        error_msg += err.to_string() + "; ";
      }
      if (result.errors.empty()) {
        error_msg += "Unknown compilation error.";
      }
      fmt(last_error, sizeof(last_error), "{}", error_msg);
      return RULES_FORGE_ERROR_COMPILATION_FAILED;
    }

    kb_wrapper->kb = std::move(compiled_kb);

    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to load CSV: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_destroy(ruleforge_knowledge_base_t kb) {
  if (!kb) {
    set_error("Knowledge Base handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);

    delete kb_wrapper;
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to destroy Knowledge Base: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_kb_has_schema_type(ruleforge_knowledge_base_t kb,
                                                char const *type_name, int *out_exists) {
  if (out_exists) {
    *out_exists = 0;
  }
  if (!kb || !type_name || !out_exists) {
    set_error("Knowledge Base, type name, or output pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *wrapper = reinterpret_cast<KnowledgeBaseWrapper const *>(kb);
  if (!wrapper->kb) {
    set_error("Knowledge Base is not initialized");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_exists = wrapper->kb->has_data_bind_type(type_name) ? 1 : 0;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

// Session wrapper for safe C++/C interop
struct StatefulSessionWrapper {
  std::unique_ptr<ScriptProgramSession> program_session;
  std::unique_ptr<StatefulSession> session;
  size_t active_data_bind_streams = 0;
};

struct ruleforge_program_handle_s {
  std::unique_ptr<ScriptProgram> program;
};

template <class Wrapper>
static bool admit_program_session(Wrapper const *wrapper) {
  if (!wrapper || !wrapper->program_session)
    return true;
  if (!wrapper->program_session->owner_thread()) {
    set_error("Program session owner thread mismatch");
    return false;
  }
  if (wrapper->session->is_executing()) {
    set_error("Program session execution is active");
    return false;
  }
  return true;
}

template <class F>
static ruleforge_status_t program_boundary(F &&body, ruleforge_status_t failure) {
  try {
    body();
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::bad_alloc const &) {
    set_error("Program allocation failed");
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (std::length_error const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return failure;
  } catch (std::logic_error const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    set_error(e.what());
    return failure;
  }
}

ruleforge_status_t ruleforge_program_create(const char *path, ruleforge_program_t *out) {
  if (out)
    *out = nullptr;
  if (!path || !out) {
    set_error("Program path/output is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary(
      [&] {
        auto h = std::make_unique<ruleforge_program_handle_s>();
        h->program = std::make_unique<ScriptProgram>(path);
        *out = h.release();
      },
      RULES_FORGE_ERROR_COMPILATION_FAILED);
}
ruleforge_status_t ruleforge_program_reload(ruleforge_program_t program, const char *path) {
  if (!program || !path) {
    set_error("Program/path is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary([&] { program->program->reload(path); },
                          RULES_FORGE_ERROR_COMPILATION_FAILED);
}
ruleforge_status_t ruleforge_program_create_session(ruleforge_program_t program,
                                                    ruleforge_stateful_session_t *out) {
  if (out)
    *out = nullptr;
  if (!program || !out) {
    set_error("Program/session output is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary(
      [&] {
        auto h = std::make_unique<StatefulSessionWrapper>();
        h->program_session = program->program->create_session();
        h->session = h->program_session->create_engine();
        *out = reinterpret_cast<ruleforge_stateful_session_t>(h.release());
      },
      RULES_FORGE_ERROR_SESSION_CREATION_FAILED);
}
ruleforge_status_t ruleforge_program_close(ruleforge_program_t program) {
  if (!program) {
    set_error("Program is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary([&] { program->program->close(); }, RULES_FORGE_ERROR_GENERIC);
}
ruleforge_status_t ruleforge_program_destroy(ruleforge_program_t program) {
  if (!program) {
    set_error("Program is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary(
      [&] {
        program->program->destroy();
        delete program;
      },
      RULES_FORGE_ERROR_GENERIC);
}

struct ContinuousSessionWrapper {
  std::unique_ptr<ScriptProgramSession> program_session;
  std::shared_ptr<KnowledgeBase> kb;
  std::unique_ptr<ContinuousSession> session;
  size_t max_pending_results = 0;
  size_t active_data_bind_streams = 0;
};

struct ruleforge_continuous_result_handle_s {
  ContinuousStepResult result;
  std::vector<Fact> output_facts;
};

struct ruleforge_continuous_data_bind_stream_handle_s {
  ContinuousSessionWrapper *session_wrapper = nullptr;
  DataBindView codec;
  DataBindValueHandle value;
  DataBindValue *output_value = nullptr;
  DataBindStreamHandle stream;
  DataBindError error = DATA_BIND_ERROR_INIT;
  std::string fact_type;
  std::string event_id;
  std::string event_id_field;
  std::string entry_point;
  std::string event_time_field;
  std::vector<EventEnvelope> pending_events;
  std::string callback_error;
  int64_t event_time_ms = 0;
  bool multiple = false;
  bool failed = false;
  bool finished = false;
};

struct ruleforge_data_bind_stream_handle_s {
  StatefulSessionWrapper *session_wrapper = nullptr;
  DataBindView codec;
  DataBindValueHandle value;
  DataBindValue *output_value = nullptr;
  DataBindStreamHandle stream;
  DataBindError error = DATA_BIND_ERROR_INIT;
  std::string fact_type;
  bool multiple = false;
  bool failed = false;
  bool finished = false;
};

namespace {

static data_bind_stream_t *create_configured_data_bind_stream(
    DataBind *codec, DataBindFormat format, DataBindStreamSelection selection,
    char const *type_name, char const *path, DataBindValue **out_value, DataBindError *error,
    DataBindRecordFn record_callback = nullptr, void *record_callback_user = nullptr) {
  DataBindStreamConfig config = DATA_BIND_STREAM_CONFIG_INIT;
  config.format = format;
  config.selection = selection;
  config.type_name = type_name;
  config.path = path;
  config.record_callback = record_callback;
  config.record_callback_user = record_callback_user;
  config.out_value = out_value;

  data_bind_stream_t *stream = nullptr;
  DataBindStatus const status = data_bind_stream_create(codec, &config, &stream, error);
  return status == DATA_BIND_OK ? stream : nullptr;
}

static ruleforge_status_t
prepare_data_bind_stream(ruleforge_stateful_session_t session, char const *fact_type, bool multiple,
                         ruleforge_data_bind_stream_t *out_stream,
                         std::unique_ptr<ruleforge_data_bind_stream_handle_s> &handle) {
  if (out_stream) {
    *out_stream = nullptr;
  }
  if (!session || !fact_type || !out_stream) {
    set_error("Session, fact type, or output stream is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  try {
    auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    auto type_status = require_schema_imported_fact_type(*session_wrapper->session, fact_type);
    if (type_status != RULES_FORGE_OK) {
      return type_status;
    }
    handle = std::make_unique<ruleforge_data_bind_stream_handle_s>();
    handle->session_wrapper = session_wrapper;
    auto const kb = session_wrapper->session->get_knowledge_base();
    handle->codec = kb ? get_kb_data_bind_or_set_error(*kb, fact_type) : DataBindView{};
    handle->fact_type = fact_type;
    handle->multiple = multiple;
    if (!handle->codec) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    return RULES_FORGE_OK;
  } catch (std::bad_alloc const &) {
    set_error("Failed to allocate DataBind stream");
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to create DataBind stream: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

static ruleforge_status_t
publish_data_bind_stream(std::unique_ptr<ruleforge_data_bind_stream_handle_s> handle,
                         data_bind_stream_t *raw_stream, ruleforge_data_bind_stream_t *out_stream) {
  handle->stream.reset(raw_stream);
  if (!handle->stream) {
    set_error_fmt("DataBind stream creation failed: ",
                  data_bind_error_detail(DATA_BIND_ERR_INVALID_ARG, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  ++handle->session_wrapper->active_data_bind_streams;
  *out_stream = handle.release();
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

static ruleforge_status_t
reject_unusable_data_bind_stream(ruleforge_data_bind_stream_handle_s const *stream) {
  if (!stream) {
    set_error("DataBind stream handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (stream->failed || stream->finished) {
    set_error("DataBind stream is no longer usable");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return RULES_FORGE_OK;
}

static ruleforge_status_t map_continuous_exception(std::exception const &e) {
  set_error(e.what());
  if (dynamic_cast<std::length_error const *>(&e)) {
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  }
  if (dynamic_cast<std::bad_alloc const *>(&e)) {
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  }
  if (dynamic_cast<std::invalid_argument const *>(&e)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return RULES_FORGE_ERROR_GENERIC;
}

static std::unique_ptr<ruleforge_continuous_result_handle_s>
prepare_continuous_result(ContinuousSessionWrapper const &wrapper) {
  auto handle = std::make_unique<ruleforge_continuous_result_handle_s>();
  handle->output_facts.reserve(wrapper.max_pending_results);
  return handle;
}

static ruleforge_status_t
publish_continuous_result(std::unique_ptr<ruleforge_continuous_result_handle_s> handle,
                          ContinuousStepResult result, ruleforge_continuous_result_t *out_result) {
  if (!out_result) {
    set_error("Output continuous result pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  handle->result = std::move(result);
  handle->output_facts.clear();
  handle->output_facts.reserve(handle->result.outputs.size());
  for (auto &output : handle->result.outputs) {
    Fact fact;
    fact.id = output.fact_id;
    fact.type = output.fact_type;
    fact.fields = output.fields;
    if (output.native_payload) {
      fact.type_id = output.type_desc->type_id;
      fact.type_desc = output.type_desc;
      fact.present_mask = output.present_mask;
      fact.native_payload = output.native_payload.get();
      fact.native_payload_size = output.type_desc->payload_size;
      fact.flags = FACT_FLAG_NATIVE_BACKED;
    }
    handle->output_facts.push_back(std::move(fact));
  }
  *out_result = handle.release();
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

static std::shared_ptr<Fact>
fact_from_data_bind_value(char const *fact_type, DataBindValue const *value, DataBind *codec) {
  if (!fact_type || !value || data_bind_value_kind(value) != DATA_BIND_VALUE_OBJECT) {
    throw std::invalid_argument("DataBind result is not an object fact");
  }
  auto fact = std::make_shared<Fact>();
  fact->type = fact_type;
  if (!populate_fact_from_data_bind_value(*fact, value, codec, fact_type)) {
    throw std::invalid_argument("Failed to convert DataBind result to fact");
  }
  return fact;
}

static ruleforge_status_t
push_continuous_bound_value(ContinuousSessionWrapper *wrapper, char const *fact_type,
                            char const *event_id, char const *entry_point, int64_t event_time_ms,
                            DataBindValue const *value, ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!wrapper || !wrapper->session || !fact_type || !event_id || !entry_point || !out_result) {
    set_error("Continuous session, event metadata, or output result is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto fact =
        fact_from_data_bind_value(fact_type, value, wrapper->kb->find_data_bind_codec(fact_type));
    auto result_handle = prepare_continuous_result(*wrapper);
    EventEnvelope event{event_id, entry_point, event_time_ms, std::move(fact)};
    return publish_continuous_result(std::move(result_handle),
                                     wrapper->session->push(std::move(event)), out_result);
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

static ruleforge_status_t
push_continuous_bound_object(ContinuousSessionWrapper *wrapper, DataBindObject const *object,
                             char const *event_id, char const *entry_point, int64_t event_time_ms,
                             ruleforge_continuous_result_t *out_result) {
  if (!object) {
    if (out_result) {
      *out_result = nullptr;
    }
    set_error("DataBindObject is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return push_continuous_bound_value(wrapper, data_bind_object_type_name(object), event_id,
                                     entry_point, event_time_ms, data_bind_object_value(object),
                                     out_result);
}

static EventEnvelope
continuous_event_from_bound_value(char const *fact_type, char const *event_id_field,
                                  char const *event_time_field, char const *entry_point,
                                  DataBindValue const *value, DataBind *codec) {
  if (!value || data_bind_value_kind(value) != DATA_BIND_VALUE_OBJECT) {
    throw std::invalid_argument("DataBind continuous event is not an object");
  }
  DataBindValue const *id_value = data_bind_value_get(value, event_id_field);
  DataBindValue const *time_value = data_bind_value_get(value, event_time_field);
  char const *event_id = nullptr;
  size_t event_id_len = 0;
  if (data_bind_value_get_string(id_value, &event_id, &event_id_len) != DATA_BIND_OK) {
    throw std::invalid_argument("Continuous event ID field must be a string");
  }
  if (!event_id || event_id_len == 0 || event_id[0] == '\0') {
    throw std::invalid_argument("Continuous event ID field cannot be empty");
  }
  auto const time_kind = time_value ? data_bind_value_kind(time_value) : DATA_BIND_VALUE_NULL;
  int64_t event_time_ms = 0;
  if ((time_kind != DATA_BIND_VALUE_INT && time_kind != DATA_BIND_VALUE_INT64) ||
      data_bind_value_get_int64(time_value, &event_time_ms) != DATA_BIND_OK) {
    throw std::invalid_argument("Continuous event time field must be int or int64");
  }
  // Event identifiers use the C API's NUL-terminated string semantics.
  std::string_view id(event_id, event_id_len);
  return EventEnvelope{std::string(id.substr(0, id.find('\0'))), entry_point, event_time_ms,
                       fact_from_data_bind_value(fact_type, value, codec)};
}

static ruleforge_status_t
push_continuous_bound_list(ContinuousSessionWrapper *wrapper, char const *fact_type,
                           char const *event_id_field, char const *event_time_field,
                           char const *entry_point, DataBindValue const *value,
                           ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!wrapper || !wrapper->session || !fact_type || !event_id_field || !event_time_field ||
      !entry_point || !value || !out_result) {
    set_error("Continuous event batch arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (data_bind_value_kind(value) != DATA_BIND_VALUE_LIST) {
    set_error("DataBind continuous batch result is not a list");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  try {
    size_t const count = data_bind_value_count(value);
    std::vector<EventEnvelope> events;
    events.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      DataBindValue const *item = data_bind_value_at(value, i);
      events.push_back(continuous_event_from_bound_value(
          fact_type, event_id_field, event_time_field, entry_point, item,
          wrapper->kb->find_data_bind_codec(fact_type)));
    }

    auto result_handle = prepare_continuous_result(*wrapper);
    return publish_continuous_result(std::move(result_handle), wrapper->session->push_batch(events),
                                     out_result);
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

static DataBindRecordAction collect_continuous_stream_record(void *user_data,
                                                             DataBindValue const *record,
                                                             uint64_t record_index) {
  auto *handle = static_cast<ruleforge_continuous_data_bind_stream_handle_s *>(user_data);
  if (!handle || record_index != handle->pending_events.size()) {
    return DATA_BIND_RECORD_ERROR;
  }
  try {
    handle->pending_events.push_back(continuous_event_from_bound_value(
        handle->fact_type.c_str(), handle->event_id_field.c_str(), handle->event_time_field.c_str(),
        handle->entry_point.c_str(), record, handle->codec.get()));
    return DATA_BIND_RECORD_CONTINUE;
  } catch (std::exception const &e) {
    handle->callback_error = e.what();
    return DATA_BIND_RECORD_ERROR;
  } catch (...) {
    handle->callback_error = "Failed to convert DataBind streaming record";
    return DATA_BIND_RECORD_ERROR;
  }
}

static ruleforge_status_t
validate_continuous_path_arguments(ruleforge_continuous_session_t session, char const *fact_type,
                                   char const *source, char const *path, char const *event_id_field,
                                   char const *event_time_field, char const *entry_point,
                                   ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!session || !fact_type || !source || !path || path[0] == '\0' || !event_id_field ||
      event_id_field[0] == '\0' || !event_time_field || event_time_field[0] == '\0' ||
      !entry_point || entry_point[0] == '\0' || !out_result) {
    set_error("Continuous path input arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return require_schema_imported_fact_type(*wrapper->kb, fact_type);
}

static ruleforge_status_t prepare_continuous_path_stream(
    ruleforge_continuous_session_t session, char const *fact_type, char const *path,
    char const *event_id_field, char const *event_time_field, char const *entry_point,
    ruleforge_continuous_data_bind_stream_t *out_stream,
    std::unique_ptr<ruleforge_continuous_data_bind_stream_handle_s> &handle) {
  if (out_stream) {
    *out_stream = nullptr;
  }
  if (!session || !fact_type || !path || path[0] == '\0' || !event_id_field ||
      event_id_field[0] == '\0' || !event_time_field || event_time_field[0] == '\0' ||
      !entry_point || entry_point[0] == '\0' || !out_stream) {
    set_error("Continuous path stream arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
    if (!admit_program_session(wrapper)) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    auto type_status = require_schema_imported_fact_type(*wrapper->kb, fact_type);
    if (type_status != RULES_FORGE_OK) {
      return type_status;
    }
    handle = std::make_unique<ruleforge_continuous_data_bind_stream_handle_s>();
    handle->session_wrapper = wrapper;
    handle->codec = get_kb_data_bind_or_set_error(*wrapper->kb, fact_type);
    handle->fact_type = fact_type;
    handle->event_id_field = event_id_field;
    handle->event_time_field = event_time_field;
    handle->entry_point = entry_point;
    handle->multiple = true;
    return handle->codec ? RULES_FORGE_OK : RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

static ruleforge_status_t publish_continuous_path_stream(
    std::unique_ptr<ruleforge_continuous_data_bind_stream_handle_s> handle,
    data_bind_stream_t *raw_stream, ruleforge_continuous_data_bind_stream_t *out_stream) {
  handle->stream.reset(raw_stream);
  if (!handle->stream) {
    set_error_fmt("Continuous DataBind stream creation failed: ",
                  data_bind_error_detail(DATA_BIND_ERR_INVALID_ARG, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  ++handle->session_wrapper->active_data_bind_streams;
  *out_stream = handle.release();
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

static DataBindFormat map_data_bind_format(ruleforge_data_format_t format) {
  switch (format) {
  case RULES_FORGE_FORMAT_JSON:
    return DATA_BIND_FORMAT_JSON;
  case RULES_FORGE_FORMAT_YAML:
    return DATA_BIND_FORMAT_YAML;
  case RULES_FORGE_FORMAT_XML:
    return DATA_BIND_FORMAT_XML;
  case RULES_FORGE_FORMAT_CSV:
    return DATA_BIND_FORMAT_CSV;
  case RULES_FORGE_FORMAT_BINARY:
    return DATA_BIND_FORMAT_BINARY;
  }
  return DATA_BIND_FORMAT_NONE;
}

static bool map_stream_format(ruleforge_data_format_t format, DataBindFormat *out_format) {
  *out_format = map_data_bind_format(format);
  return *out_format != DATA_BIND_FORMAT_NONE && *out_format != DATA_BIND_FORMAT_BINARY;
}

} // namespace

ruleforge_status_t ruleforge_session_create(ruleforge_knowledge_base_t kb,
                                            ruleforge_stateful_session_t *out_session) {
  if (!kb) {
    set_error("Knowledge Base handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!out_session) {
    set_error("Output Session pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);
    if (!kb_wrapper->kb) {
      set_error("Knowledge Base is not initialized");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    auto session_wrapper = new StatefulSessionWrapper();
    session_wrapper->session = kb_wrapper->kb->create_session();
    if (!session_wrapper->session) {
      delete session_wrapper;
      set_error("Failed to create session from Knowledge Base");
      return RULES_FORGE_ERROR_SESSION_CREATION_FAILED;
    }
    *out_session = reinterpret_cast<ruleforge_stateful_session_t>(session_wrapper);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to create session: ", e.what());
    return RULES_FORGE_ERROR_SESSION_CREATION_FAILED;
  }
}

ruleforge_status_t ruleforge_continuous_config_init(ruleforge_continuous_config_t *config) {
  if (!config) {
    set_error("Continuous config pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  ContinuousSessionConfig defaults;
  *config = {};
  config->abi_version = RULEFORGE_CONTINUOUS_CONFIG_ABI_V1;
  config->struct_size = sizeof(*config);
  config->max_active_events = defaults.max_active_events;
  config->max_dedup_entries = defaults.max_dedup_entries;
  config->max_pending_result_batches = defaults.max_pending_result_batches;
  config->max_pending_results = defaults.max_pending_results;
  config->max_input_batch_size = defaults.max_input_batch_size;
  config->max_replay_steps = defaults.max_replay_steps;
  config->max_rules_per_step = defaults.max_rules_per_step;
  config->allowed_lateness_ms = defaults.allowed_lateness_ms;
  config->event_retention_ms = defaults.event_retention_ms;
  config->dedup_retention_ms = defaults.dedup_retention_ms;
  config->max_event_time_lead_ms = defaults.max_event_time_lead_ms;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

static ruleforge_status_t create_continuous_session(ruleforge_knowledge_base_t kb,
                                                     ruleforge_program_t program,
                                                     ruleforge_continuous_config_t const *config,
                                                     ruleforge_continuous_session_t *out_session) {
  if (out_session) {
    *out_session = nullptr;
  }
  if ((!kb && !program) || !config || !out_session) {
    set_error("Session source, continuous config, or output session is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (config->abi_version != RULEFORGE_CONTINUOUS_CONFIG_ABI_V1 ||
      config->struct_size < sizeof(*config)) {
    set_error("Unsupported continuous config ABI version or structure size");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (config->output_fact_type_count != 0 && !config->output_fact_types) {
    set_error("Continuous output fact type array is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  try {
    auto *kb_wrapper = reinterpret_cast<KnowledgeBaseWrapper *>(kb);
    if (kb_wrapper && !kb_wrapper->kb) {
      set_error("Knowledge Base is not initialized");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    ContinuousSessionConfig cpp_config;
    cpp_config.max_active_events = config->max_active_events;
    cpp_config.max_dedup_entries = config->max_dedup_entries;
    cpp_config.max_pending_result_batches = config->max_pending_result_batches;
    cpp_config.max_pending_results = config->max_pending_results;
    cpp_config.max_input_batch_size = config->max_input_batch_size;
    cpp_config.max_replay_steps = config->max_replay_steps;
    cpp_config.max_rules_per_step = config->max_rules_per_step;
    cpp_config.allowed_lateness_ms = config->allowed_lateness_ms;
    cpp_config.event_retention_ms = config->event_retention_ms;
    cpp_config.dedup_retention_ms = config->dedup_retention_ms;
    cpp_config.max_event_time_lead_ms = config->max_event_time_lead_ms;
    cpp_config.output_fact_types.reserve(config->output_fact_type_count);
    for (size_t i = 0; i < config->output_fact_type_count; ++i) {
      if (!config->output_fact_types[i]) {
        set_error("Continuous output fact type contains NULL");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      cpp_config.output_fact_types.emplace_back(config->output_fact_types[i]);
    }

    if (cpp_config.max_active_events == 0 || cpp_config.max_dedup_entries == 0 ||
        cpp_config.max_pending_result_batches == 0 || cpp_config.max_pending_results == 0 ||
        cpp_config.max_input_batch_size == 0 || cpp_config.max_replay_steps == 0 ||
        cpp_config.max_rules_per_step <= 0 || cpp_config.allowed_lateness_ms < 0 ||
        cpp_config.event_retention_ms <= 0 || cpp_config.dedup_retention_ms <= 0 ||
        cpp_config.max_event_time_lead_ms < 0) {
      set_error("Continuous session limits must be positive and bounded");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    for (auto const &type : cpp_config.output_fact_types) {
      if (type.empty()) {
        set_error("Output fact type cannot be empty");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
    }

    auto wrapper = std::make_unique<ContinuousSessionWrapper>();
    if (program) {
      wrapper->program_session = program->program->create_session(/*require_replayable=*/true);
      wrapper->kb = wrapper->program_session->knowledge_base();
    } else {
      wrapper->kb = kb_wrapper->kb;
    }
    wrapper->max_pending_results = cpp_config.max_pending_results;
    wrapper->session = std::make_unique<ContinuousSession>(
        wrapper->kb, std::move(cpp_config), wrapper->program_session.get());
    *out_session = reinterpret_cast<ruleforge_continuous_session_t>(wrapper.release());
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (std::length_error const &e) {
    return map_continuous_exception(e);
  } catch (std::logic_error const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_session_create(
    ruleforge_knowledge_base_t kb, ruleforge_continuous_config_t const *config,
    ruleforge_continuous_session_t *out_session) {
  return create_continuous_session(kb, nullptr, config, out_session);
}

ruleforge_status_t ruleforge_program_create_continuous_session(
    ruleforge_program_t program, ruleforge_continuous_config_t const *config,
    ruleforge_continuous_session_t *out_session) {
  return create_continuous_session(nullptr, program, config, out_session);
}

ruleforge_status_t ruleforge_continuous_session_destroy(ruleforge_continuous_session_t session) {
  if (!session) {
    set_error("Continuous session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (wrapper->active_data_bind_streams != 0) {
    set_error("Cannot destroy continuous session while DataBind streams are active");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (wrapper->program_session) {
    return program_boundary(
        [&] {
          wrapper->program_session->close_runtime();
          wrapper->session.reset();
          wrapper->kb.reset();
          wrapper->program_session->release_scope();
          delete wrapper;
        },
        RULES_FORGE_ERROR_GENERIC);
  }
  delete wrapper;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_continuous_validate_route(ruleforge_continuous_session_t session,
                                                       char const *entry_point,
                                                       char const *fact_type) {
  if (!session || !entry_point || !*entry_point || !fact_type || !*fact_type) {
    set_error("Continuous route arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *wrapper = reinterpret_cast<ContinuousSessionWrapper const *>(session);
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return program_boundary(
      [&] {
        if (require_schema_imported_fact_type(*wrapper->kb, fact_type) != RULES_FORGE_OK) {
          throw std::invalid_argument(last_error);
        }
        wrapper->session->validate_route(entry_point, fact_type);
      },
      RULES_FORGE_ERROR_INVALID_ARGUMENT);
}

ruleforge_status_t ruleforge_continuous_push_cmeta(
    ruleforge_continuous_session_t session, uint32_t type_id,
    const void *native_data, size_t size, char const *event_id,
    char const *entry_point, int64_t event_time_ms,
    ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  if (!wrapper || !wrapper->session || type_id == 0 || !native_data || !event_id ||
      !entry_point || !out_result) {
    set_error("Continuous session, native event payload, or output result is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto result_handle = prepare_continuous_result(*wrapper);
    return publish_continuous_result(
        std::move(result_handle),
        wrapper->session->push_cmeta(type_id, native_data, size, event_id, entry_point,
                                     event_time_ms),
        out_result);
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_push_encoded(
    ruleforge_continuous_session_t session, char const *fact_type,
    ruleforge_data_format_t format, void const *data, size_t len, char const *event_id,
    char const *entry_point, int64_t event_time_ms,
    ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!session || !fact_type || !data || !event_id || !entry_point || !out_result) {
    set_error("Continuous event arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto type_status = require_schema_imported_fact_type(*wrapper->kb, fact_type);
  if (type_status != RULES_FORGE_OK) {
    return type_status;
  }
  auto codec = get_kb_data_bind_or_set_error(*wrapper->kb, fact_type);
  if (!codec) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindObject *raw_object = nullptr;
  DataBindError error = DATA_BIND_ERROR_INIT;
  auto db_format = map_data_bind_format(format);
  if (db_format == DATA_BIND_FORMAT_NONE || db_format == DATA_BIND_FORMAT_CSV) {
    set_error("Unsupported continuous single-event format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (db_format == DATA_BIND_FORMAT_BINARY && len == 0) {
    set_error("Binary payload length must be positive");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto bind_status = data_bind_object_from(codec.get(), fact_type, db_format, data, len,
                                           nullptr, &raw_object, &error);
  DataBindObjectHandle object(raw_object);
  if (bind_status != DATA_BIND_OK) {
    set_error_fmt("Continuous DataBind parse failed: ", data_bind_error_detail(bind_status, error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return push_continuous_bound_object(wrapper, object.get(), event_id, entry_point, event_time_ms,
                                      out_result);
}

ruleforge_status_t ruleforge_continuous_push_encoded_batch(
    ruleforge_continuous_session_t session, char const *fact_type, ruleforge_data_format_t format,
    void const *data, size_t len, char const *path, char const *event_id_field,
    char const *event_time_field, char const *entry_point,
    ruleforge_continuous_result_t *out_result) {
  auto validation = validate_continuous_path_arguments(
      session, fact_type, static_cast<char const *>(data), path, event_id_field, event_time_field,
      entry_point, out_result);
  if (validation != RULES_FORGE_OK) {
    return validation;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  auto codec = get_kb_data_bind_or_set_error(*wrapper->kb, fact_type);
  if (!codec) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindValue *raw_value = nullptr;
  DataBindError error = DATA_BIND_ERROR_INIT;
  DataBindStatus status = DATA_BIND_ERR_INVALID_ARG;
  char const *source = static_cast<char const *>(data);
  switch (format) {
  case RULES_FORGE_FORMAT_JSON:
    status = data_bind_parse_json_path_all(codec.get(), fact_type, source, len, path, &raw_value,
                                           &error);
    break;
  case RULES_FORGE_FORMAT_YAML:
    status = data_bind_parse_yaml_path_all(codec.get(), fact_type, source, len, path, &raw_value,
                                           &error);
    break;
  case RULES_FORGE_FORMAT_CSV:
    status =
        data_bind_parse_csv_path(codec.get(), fact_type, source, len, path, &raw_value, &error);
    break;
  case RULES_FORGE_FORMAT_XML:
    status = data_bind_parse_xml_path_all(codec.get(), fact_type, source, len, path, &raw_value,
                                          &error);
    break;
  default:
    set_error("Unsupported continuous batch format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindValueHandle value(raw_value);
  if (status != DATA_BIND_OK) {
    set_error_fmt("Continuous DataBind path parse failed: ", data_bind_error_detail(status, error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return push_continuous_bound_list(wrapper, fact_type, event_id_field, event_time_field,
                                    entry_point, value.get(), out_result);
}

ruleforge_status_t
ruleforge_continuous_advance_watermark(ruleforge_continuous_session_t session, int64_t watermark_ms,
                                       ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!session || !out_result) {
    set_error("Continuous session or output result is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
    if (!admit_program_session(wrapper)) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    auto result_handle = prepare_continuous_result(*wrapper);
    return publish_continuous_result(std::move(result_handle),
                                     wrapper->session->advance_watermark(watermark_ms), out_result);
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_drain(ruleforge_continuous_session_t session,
                                              ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  if (!session || !out_result) {
    set_error("Continuous session or output result is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
    if (!admit_program_session(wrapper)) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    auto result_handle = prepare_continuous_result(*wrapper);
    return publish_continuous_result(std::move(result_handle), wrapper->session->drain(),
                                     out_result);
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_acknowledge(ruleforge_continuous_session_t session,
                                                    uint64_t batch_id) {
  if (!session) {
    set_error("Continuous session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
    if (!admit_program_session(wrapper)) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    wrapper->session->acknowledge(batch_id);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_get_metrics(ruleforge_continuous_session_t session,
                                                    ruleforge_continuous_metrics_t *out_metrics) {
  if (!session || !out_metrics) {
    set_error("Continuous session or output metrics is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
  if (!admit_program_session(wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto metrics = wrapper->session->metrics();
  *out_metrics = {metrics.accepted_events,
                  metrics.expired_events,
                  metrics.rejected_duplicates,
                  metrics.rejected_late_events,
                  metrics.rejected_resource_limits,
                  metrics.replay_recoveries,
                  metrics.active_events,
                  metrics.dedup_entries,
                  metrics.pending_result_batches,
                  metrics.pending_results};
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_continuous_stream_create(
    ruleforge_continuous_session_t session, char const *fact_type, ruleforge_data_format_t format,
    char const *event_id, char const *entry_point, int64_t event_time_ms,
    ruleforge_continuous_data_bind_stream_t *out_stream) {
  if (out_stream) {
    *out_stream = nullptr;
  }
  if (!session || !fact_type || !event_id || !entry_point || !out_stream) {
    set_error("Continuous DataBind stream arguments are invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (format != RULES_FORGE_FORMAT_JSON && format != RULES_FORGE_FORMAT_YAML) {
    set_error("Unsupported continuous single-event stream format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindFormat db_format{};
  map_stream_format(format, &db_format);
  try {
    auto *wrapper = reinterpret_cast<ContinuousSessionWrapper *>(session);
    if (!admit_program_session(wrapper)) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    auto type_status = require_schema_imported_fact_type(*wrapper->kb, fact_type);
    if (type_status != RULES_FORGE_OK) {
      return type_status;
    }
    auto handle = std::make_unique<ruleforge_continuous_data_bind_stream_handle_s>();
    handle->session_wrapper = wrapper;
    handle->codec = get_kb_data_bind_or_set_error(*wrapper->kb, fact_type);
    handle->fact_type = fact_type;
    handle->event_id = event_id;
    handle->entry_point = entry_point;
    handle->event_time_ms = event_time_ms;
    if (!handle->codec) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    handle->stream.reset(create_configured_data_bind_stream(
        handle->codec.get(), db_format, DATA_BIND_STREAM_SELECT_ROOT, fact_type, nullptr,
        &handle->output_value, &handle->error));
    if (!handle->stream) {
      set_error_fmt("DataBind stream creation failed: ",
                    data_bind_error_detail(DATA_BIND_ERR_INVALID_ARG, handle->error));
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    ++wrapper->active_data_bind_streams;
    *out_stream = handle.release();
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::exception const &e) {
    return map_continuous_exception(e);
  }
}

ruleforge_status_t ruleforge_continuous_batch_stream_create(
    ruleforge_continuous_session_t session, char const *fact_type, ruleforge_data_format_t format,
    char const *path, char const *event_id_field, char const *event_time_field,
    char const *entry_point, ruleforge_continuous_data_bind_stream_t *out_stream) {
  DataBindFormat db_format{};
  if (!map_stream_format(format, &db_format)) {
    if (out_stream) {
      *out_stream = nullptr;
    }
    set_error("Unsupported continuous batch stream format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  std::unique_ptr<ruleforge_continuous_data_bind_stream_handle_s> handle;
  auto status = prepare_continuous_path_stream(session, fact_type, path, event_id_field,
                                               event_time_field, entry_point, out_stream, handle);
  if (status != RULES_FORGE_OK) {
    return status;
  }
  auto *stream = create_configured_data_bind_stream(
      handle->codec.get(), db_format, DATA_BIND_STREAM_SELECT_PATH_ALL, fact_type, path,
      &handle->output_value, &handle->error, collect_continuous_stream_record, handle.get());
  return publish_continuous_path_stream(std::move(handle), stream, out_stream);
}

static ruleforge_status_t reject_unusable_continuous_data_bind_stream(
    ruleforge_continuous_data_bind_stream_handle_s const *stream) {
  if (!stream) {
    set_error("Continuous DataBind stream handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(stream->session_wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (stream->failed || stream->finished) {
    set_error("Continuous DataBind stream is no longer usable");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  return RULES_FORGE_OK;
}

ruleforge_status_t
ruleforge_continuous_data_bind_stream_feed(ruleforge_continuous_data_bind_stream_t stream,
                                           void const *data, size_t len) {
  auto *handle = reinterpret_cast<ruleforge_continuous_data_bind_stream_handle_s *>(stream);
  auto state_status = reject_unusable_continuous_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }
  if (!data && len != 0) {
    set_error("Continuous DataBind stream chunk is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindStatus status =
      static_cast<DataBindStatus>(data_bind_stream_feed(handle->stream.get(), data, len));
  if (status != DATA_BIND_OK) {
    handle->failed = true;
    handle->pending_events.clear();
    if (!handle->callback_error.empty()) {
      set_error_fmt("Continuous DataBind record callback failed: ", handle->callback_error.c_str());
    } else {
      set_error_fmt("Continuous DataBind stream feed failed: ",
                    data_bind_error_detail(status, handle->error));
    }
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t
ruleforge_continuous_data_bind_stream_feed_file(ruleforge_continuous_data_bind_stream_t stream,
                                                char const *file_path) {
  auto *handle = reinterpret_cast<ruleforge_continuous_data_bind_stream_handle_s *>(stream);
  auto state_status = reject_unusable_continuous_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }
  if (!file_path || file_path[0] == '\0') {
    set_error("Continuous DataBind stream file path is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindStatus status =
      static_cast<DataBindStatus>(data_bind_stream_feed_file(handle->stream.get(), file_path));
  if (status != DATA_BIND_OK) {
    handle->failed = true;
    handle->pending_events.clear();
    set_error_fmt("Continuous DataBind stream file feed failed: ",
                  data_bind_error_detail(status, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t
ruleforge_continuous_data_bind_stream_finish(ruleforge_continuous_data_bind_stream_t stream,
                                             ruleforge_continuous_result_t *out_result) {
  if (out_result) {
    *out_result = nullptr;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_data_bind_stream_handle_s *>(stream);
  auto state_status = reject_unusable_continuous_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }
  if (!out_result) {
    set_error("Output continuous result pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindStatus bind_status =
      static_cast<DataBindStatus>(data_bind_stream_finish(handle->stream.get()));
  handle->finished = true;
  handle->value.reset(handle->output_value);
  handle->output_value = nullptr;
  if (bind_status != DATA_BIND_OK) {
    handle->failed = true;
    if (!handle->callback_error.empty()) {
      set_error_fmt("Continuous DataBind record callback failed: ", handle->callback_error.c_str());
    } else {
      set_error_fmt("Continuous DataBind stream finish failed: ",
                    data_bind_error_detail(bind_status, handle->error));
    }
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (handle->multiple) {
    try {
      auto result_handle = prepare_continuous_result(*handle->session_wrapper);
      return publish_continuous_result(
          std::move(result_handle),
          handle->session_wrapper->session->push_batch(handle->pending_events), out_result);
    } catch (std::exception const &e) {
      return map_continuous_exception(e);
    }
  }
  return push_continuous_bound_value(handle->session_wrapper, handle->fact_type.c_str(),
                                     handle->event_id.c_str(), handle->entry_point.c_str(),
                                     handle->event_time_ms, handle->value.get(), out_result);
}

ruleforge_status_t
ruleforge_continuous_data_bind_stream_destroy(ruleforge_continuous_data_bind_stream_t stream) {
  if (!stream) {
    set_error("Continuous DataBind stream handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_data_bind_stream_handle_s *>(stream);
  if (!admit_program_session(handle->session_wrapper)) {
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (handle->session_wrapper && handle->session_wrapper->active_data_bind_streams != 0) {
    --handle->session_wrapper->active_data_bind_streams;
  }
  delete handle;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_continuous_step_status_t
ruleforge_continuous_result_get_status(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return RULES_FORGE_CONTINUOUS_COMMITTED;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  last_error[0] = '\0';
  return handle->result.status == ContinuousStepStatus::DrainRequired
             ? RULES_FORGE_CONTINUOUS_DRAIN_REQUIRED
             : RULES_FORGE_CONTINUOUS_COMMITTED;
}

uint64_t ruleforge_continuous_result_get_batch_id(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return 0;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  last_error[0] = '\0';
  return handle->result.batch_id;
}

int ruleforge_continuous_result_get_rules_fired(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return -1;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  last_error[0] = '\0';
  return handle->result.rules_fired;
}

size_t ruleforge_continuous_result_get_events_expired(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return 0;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  last_error[0] = '\0';
  return handle->result.events_expired;
}

ruleforge_status_t ruleforge_continuous_result_get_watermark(ruleforge_continuous_result_t result,
                                                             int64_t *out_watermark_ms,
                                                             int *out_has_watermark) {
  if (!result || !out_watermark_ms || !out_has_watermark) {
    set_error("Continuous result or watermark output is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  *out_has_watermark = handle->result.watermark_ms.has_value() ? 1 : 0;
  *out_watermark_ms = handle->result.watermark_ms.value_or(0);
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

int ruleforge_continuous_result_get_output_count(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return -1;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  if (handle->output_facts.size() > static_cast<size_t>(INT_MAX)) {
    set_error("Continuous result output count exceeds int range");
    return -1;
  }
  last_error[0] = '\0';
  return static_cast<int>(handle->output_facts.size());
}

ruleforge_status_t ruleforge_continuous_result_get_output(ruleforge_continuous_result_t result,
                                                          int index, ruleforge_fact_t *out_fact) {
  if (out_fact) {
    *out_fact = nullptr;
  }
  if (!result || !out_fact || index < 0) {
    set_error("Continuous result, output fact, or index is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *handle = reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  if (static_cast<size_t>(index) >= handle->output_facts.size()) {
    set_error("Continuous output index is out of range");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_fact = reinterpret_cast<ruleforge_fact_t>(&handle->output_facts[static_cast<size_t>(index)]);
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_continuous_result_destroy(ruleforge_continuous_result_t result) {
  if (!result) {
    set_error("Continuous result handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  delete reinterpret_cast<ruleforge_continuous_result_handle_s *>(result);
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

// QueryResult wrapper for safe C++/C interop
struct QueryResultWrapper {
  std::unique_ptr<QueryResult> query_result;
};

ruleforge_status_t ruleforge_data_bind_stream_create(ruleforge_stateful_session_t session,
                                                     const char *fact_type,
                                                     ruleforge_data_format_t format,
                                                     const char *path, int select_all,
                                                     ruleforge_data_bind_stream_t *out_stream) {
  DataBindFormat db_format{};
  if (!map_stream_format(format, &db_format)) {
    if (out_stream) {
      *out_stream = nullptr;
    }
    set_error("Unsupported DataBind stream format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  bool const has_path = (path != nullptr && path[0] != '\0');
  bool const multiple = (select_all != 0);
  DataBindStreamSelection selection = DATA_BIND_STREAM_SELECT_ROOT;
  if (format == RULES_FORGE_FORMAT_CSV) {
    if (!multiple) {
      if (out_stream) {
        *out_stream = nullptr;
      }
      set_error("CSV DataBind streams require select_all != 0");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    selection = has_path ? DATA_BIND_STREAM_SELECT_PATH_ALL : DATA_BIND_STREAM_SELECT_ALL;
  } else if (format == RULES_FORGE_FORMAT_XML) {
    if (has_path && !multiple) {
      if (out_stream) {
        *out_stream = nullptr;
      }
      set_error("XML path DataBind streams require select_all != 0");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    if (!has_path && multiple) {
      if (out_stream) {
        *out_stream = nullptr;
      }
      set_error("XML root DataBind streams require select_all == 0");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    selection = has_path ? DATA_BIND_STREAM_SELECT_PATH_ALL : DATA_BIND_STREAM_SELECT_ROOT;
  } else {
    if (has_path) {
      selection = multiple ? DATA_BIND_STREAM_SELECT_PATH_ALL : DATA_BIND_STREAM_SELECT_PATH_FIRST;
    } else {
      selection = multiple ? DATA_BIND_STREAM_SELECT_ALL : DATA_BIND_STREAM_SELECT_ROOT;
    }
  }
  std::unique_ptr<ruleforge_data_bind_stream_handle_s> handle;
  auto status = prepare_data_bind_stream(session, fact_type, multiple, out_stream, handle);
  if (status != RULES_FORGE_OK) {
    return status;
  }
  auto *stream = create_configured_data_bind_stream(
      handle->codec.get(), db_format, selection, fact_type, has_path ? path : nullptr,
      &handle->output_value, &handle->error);
  return publish_data_bind_stream(std::move(handle), stream, out_stream);
}

ruleforge_status_t ruleforge_data_bind_stream_feed(ruleforge_data_bind_stream_t stream,
                                                   const void *data, size_t len) {
  auto *handle = reinterpret_cast<ruleforge_data_bind_stream_handle_s *>(stream);
  if (!admit_program_session(handle->session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  auto state_status = reject_unusable_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }
  if (!data && len != 0) {
    set_error("DataBind stream chunk is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindStatus status =
      static_cast<DataBindStatus>(data_bind_stream_feed(handle->stream.get(), data, len));
  if (status != DATA_BIND_OK) {
    handle->failed = true;
    set_error_fmt("DataBind stream feed failed: ", data_bind_error_detail(status, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_data_bind_stream_feed_file(ruleforge_data_bind_stream_t stream,
                                                        const char *file_path) {
  auto *handle = reinterpret_cast<ruleforge_data_bind_stream_handle_s *>(stream);
  if (!admit_program_session(handle->session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  auto state_status = reject_unusable_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }
  if (!file_path || file_path[0] == '\0') {
    set_error("DataBind stream file path is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  DataBindStatus status =
      static_cast<DataBindStatus>(data_bind_stream_feed_file(handle->stream.get(), file_path));
  if (status != DATA_BIND_OK) {
    handle->failed = true;
    set_error_fmt("DataBind stream file feed failed: ",
                  data_bind_error_detail(status, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_data_bind_stream_finish(ruleforge_data_bind_stream_t stream,
                                                     ruleforge_fact_t **out_facts,
                                                     int *out_loaded_count) {
  if (out_facts) {
    *out_facts = nullptr;
  }
  if (out_loaded_count) {
    *out_loaded_count = 0;
  }
  auto *handle = reinterpret_cast<ruleforge_data_bind_stream_handle_s *>(stream);
  if (!admit_program_session(handle->session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  auto state_status = reject_unusable_data_bind_stream(handle);
  if (state_status != RULES_FORGE_OK) {
    return state_status;
  }

  DataBindStatus bind_status =
      static_cast<DataBindStatus>(data_bind_stream_finish(handle->stream.get()));
  handle->finished = true;
  handle->value.reset(handle->output_value);
  handle->output_value = nullptr;
  if (bind_status != DATA_BIND_OK) {
    handle->failed = true;
    set_error_fmt("DataBind stream finish failed: ",
                  data_bind_error_detail(bind_status, handle->error));
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  try {
    ruleforge_status_t status;
    if (handle->multiple) {
      status =
          insert_data_bind_fact_list(*handle->session_wrapper->session, handle->fact_type.c_str(),
                                     handle->value.get(), out_facts, out_loaded_count);
    } else {
      ruleforge_fact_t *facts = nullptr;
      if (out_facts) {
        facts = static_cast<ruleforge_fact_t *>(std::malloc(sizeof(ruleforge_fact_t)));
        if (!facts) {
          set_error("Failed to allocate fact handle array");
          return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
        }
      }
      ruleforge_fact_t fact = nullptr;
      status = insert_data_bind_fact(*handle->session_wrapper->session, handle->fact_type.c_str(),
                                     handle->value.get(), &fact);
      if (status == RULES_FORGE_OK) {
        if (out_loaded_count) {
          *out_loaded_count = 1;
        }
        if (out_facts) {
          facts[0] = fact;
          *out_facts = facts;
        }
      } else {
        std::free(facts);
      }
    }
    if (status == RULES_FORGE_OK) {
      last_error[0] = '\0';
    }
    return status;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::exception const &e) {
    set_error_fmt("Failed to insert DataBind stream result: ", e.what());
    return RULES_FORGE_ERROR_FACT_INSERTION_FAILED;
  }
}

ruleforge_status_t ruleforge_data_bind_stream_destroy(ruleforge_data_bind_stream_t stream) {
  if (!stream) {
    set_error("DataBind stream handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto *handle = reinterpret_cast<ruleforge_data_bind_stream_handle_s *>(stream);
  if (!admit_program_session(handle->session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  if (handle->session_wrapper && handle->session_wrapper->active_data_bind_streams != 0) {
    --handle->session_wrapper->active_data_bind_streams;
  }
  delete handle;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_session_set_max_memory_bytes(
    ruleforge_stateful_session_t session, size_t max_bytes) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    session_wrapper->session->set_max_memory_bytes(max_bytes);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to set max memory bytes: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_insert_cmeta(
    ruleforge_stateful_session_t session, uint32_t type_id,
    const void *native_data, size_t size, ruleforge_fact_t *out_fact) {
  if (out_fact) *out_fact = nullptr;
  auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
  if (!session_wrapper || !session_wrapper->session || type_id == 0 || !native_data) {
    set_error("Session, type_id, or native_data is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  try {
    Fact *fact = session_wrapper->session->insert_cmeta(type_id, native_data, size);
    if (out_fact) *out_fact = reinterpret_cast<ruleforge_fact_t>(fact);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::bad_alloc const &) {
    set_error("Native fact allocation failed");
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to insert CMeta fact: ", e.what());
    return RULES_FORGE_ERROR_FACT_INSERTION_FAILED;
  }
}

ruleforge_status_t ruleforge_session_insert_cmeta_batch(
    ruleforge_stateful_session_t session, uint32_t type_id,
    const void *native_array, size_t element_size, size_t count,
    ruleforge_fact_t *out_facts) {
  auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
  if (!session_wrapper || !session_wrapper->session || type_id == 0 ||
      (count > 0 && !native_array)) {
    set_error("Session, type_id, or native_array is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  try {
    auto facts = session_wrapper->session->insert_cmeta_batch(
        type_id, native_array, element_size, count);
    if (out_facts) {
      for (size_t i = 0; i < facts.size(); ++i) {
        out_facts[i] = reinterpret_cast<ruleforge_fact_t>(facts[i]);
      }
    }
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::bad_alloc const &) {
    set_error("Native fact batch allocation failed");
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to insert CMeta fact batch: ", e.what());
    return RULES_FORGE_ERROR_FACT_INSERTION_FAILED;
  }
}

ruleforge_status_t ruleforge_session_update_cmeta(
    ruleforge_stateful_session_t session, ruleforge_fact_t fact,
    const void *native_data, size_t size) {
  auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
  if (!session_wrapper || !session_wrapper->session || !fact || !native_data) {
    set_error("Session, fact, or native_data is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  try {
    session_wrapper->session->update_cmeta(reinterpret_cast<Fact *>(fact), native_data, size);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to update CMeta fact: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_retract(
    ruleforge_stateful_session_t session, ruleforge_fact_t fact) {
  auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
  if (!session_wrapper || !session_wrapper->session || !fact) {
    set_error("Session or fact handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!admit_program_session(session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  try {
    session_wrapper->session->retract_fact(reinterpret_cast<Fact *>(fact));
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::invalid_argument const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to retract fact: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_add_data_bind_value(ruleforge_stateful_session_t session,
                                                         const char *fact_type,
                                                         const DataBindValue *value,
                                                         ruleforge_fact_t *out_fact) {
  if (out_fact) {
    *out_fact = nullptr;
  }
  auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
  if (!admit_program_session(session_wrapper))
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  if (!session_wrapper || !session_wrapper->session || !fact_type || fact_type[0] == '\0' ||
      !value) {
    set_error("Session, fact type, or DataBindValue is invalid");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto type_status = require_schema_imported_fact_type(*session_wrapper->session, fact_type);
    if (type_status != RULES_FORGE_OK) {
      return type_status;
    }
    auto status = insert_data_bind_fact(*session_wrapper->session, fact_type, value, out_fact);
    if (status == RULES_FORGE_OK) {
      last_error[0] = '\0';
    }
    return status;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::exception const &e) {
    set_error_fmt("Failed to add DataBindValue fact: ", e.what());
    return RULES_FORGE_ERROR_FACT_INSERTION_FAILED;
  }
}

static ruleforge_status_t publish_single_fact_array(ruleforge_fact_t fact,
                                                    ruleforge_fact_t **out_facts,
                                                    int *out_loaded_count) {
  if (out_facts) {
    auto *arr = static_cast<ruleforge_fact_t *>(std::calloc(1, sizeof(ruleforge_fact_t)));
    if (!arr) {
      set_error("Failed to allocate fact handle array");
      return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
    }
    arr[0] = fact;
    *out_facts = arr;
  }
  if (out_loaded_count) {
    *out_loaded_count = 1;
  }
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_session_insert_encoded(ruleforge_stateful_session_t session,
                                                    const char *fact_type,
                                                    ruleforge_data_format_t format, const void *data,
                                                    size_t len, const char *path, int select_all,
                                                    ruleforge_fact_t **out_facts,
                                                    int *out_loaded_count) {
  if (out_facts) {
    *out_facts = nullptr;
  }
  if (out_loaded_count) {
    *out_loaded_count = 0;
  }
  if (!session || !fact_type || !data) {
    set_error("Session handle, fact type, or input payload is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  bool const has_path = (path != nullptr && path[0] != '\0');
  bool const multiple = (select_all != 0);
  try {
    auto *session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    auto type_status = require_schema_imported_fact_type(*session_wrapper->session, fact_type);
    if (type_status != RULES_FORGE_OK) {
      return type_status;
    }
    auto const kb = session_wrapper->session->get_knowledge_base();
    auto codec = kb ? get_kb_data_bind_or_set_error(*kb, fact_type) : DataBindView{};
    if (!codec) {
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    DataBindError error = DATA_BIND_ERROR_INIT;
    char const *text = static_cast<char const *>(data);

    switch (format) {
    case RULES_FORGE_FORMAT_BINARY: {
      if (len == 0 || has_path || multiple) {
        set_error("Binary fact insertion requires positive length, no path, and select_all == 0");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      DataBindObject *raw_object = nullptr;
      DataBindStatus bind_status = data_bind_object_from(
          codec.get(), fact_type, DATA_BIND_FORMAT_BINARY, data, len, nullptr, &raw_object, &error);
      DataBindObjectHandle object(raw_object);
      if (bind_status != DATA_BIND_OK) {
        set_error_fmt("DataBind binary parse failed: ", data_bind_error_detail(bind_status, error));
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      ruleforge_fact_t inserted = nullptr;
      auto status = insert_data_bind_fact(*session_wrapper->session, fact_type, data_bind_object_value(object.get()), &inserted);
      if (status != RULES_FORGE_OK)
        return status;
      status = publish_single_fact_array(inserted, out_facts, out_loaded_count);
      if (status == RULES_FORGE_OK)
        last_error[0] = '\0';
      return status;
    }
    case RULES_FORGE_FORMAT_JSON: {
      if (!has_path && !multiple) {
        DataBindObject *raw_object = nullptr;
        DataBindStatus bind_status =
            data_bind_object_from(codec.get(), fact_type, DATA_BIND_FORMAT_JSON, text, len,
                                  nullptr, &raw_object, &error);
        DataBindObjectHandle object(raw_object);
        if (bind_status != DATA_BIND_OK) {
          set_error_fmt("DataBind JSON parse failed: ", data_bind_error_detail(bind_status, error));
          return RULES_FORGE_ERROR_INVALID_ARGUMENT;
        }
        ruleforge_fact_t inserted = nullptr;
        auto status = insert_data_bind_fact(*session_wrapper->session, fact_type, data_bind_object_value(object.get()), &inserted);
        if (status != RULES_FORGE_OK)
          return status;
        status = publish_single_fact_array(inserted, out_facts, out_loaded_count);
        if (status == RULES_FORGE_OK)
          last_error[0] = '\0';
        return status;
      }
      DataBindValue *raw_value = nullptr;
      DataBindStatus bind_status = DATA_BIND_ERR_INVALID_ARG;
      if (has_path && multiple) {
        bind_status = data_bind_parse_json_path_all(codec.get(), fact_type, text, len, path,
                                                    &raw_value, &error);
      } else if (has_path) {
        bind_status =
            data_bind_parse_json_path(codec.get(), fact_type, text, len, path, &raw_value, &error);
      } else {
        bind_status = data_bind_parse_json_all(codec.get(), fact_type, text, len, &raw_value, &error);
      }
      DataBindValueHandle value(raw_value);
      if (bind_status != DATA_BIND_OK) {
        set_error_fmt("DataBind JSON parse failed: ", data_bind_error_detail(bind_status, error));
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      if (multiple) {
        auto status = insert_data_bind_fact_list(*session_wrapper->session, fact_type, value.get(),
                                                 out_facts, out_loaded_count);
        if (status == RULES_FORGE_OK)
          last_error[0] = '\0';
        return status;
      }
      ruleforge_fact_t inserted = nullptr;
      auto status =
          insert_data_bind_fact(*session_wrapper->session, fact_type, value.get(), &inserted);
      if (status != RULES_FORGE_OK)
        return status;
      status = publish_single_fact_array(inserted, out_facts, out_loaded_count);
      if (status == RULES_FORGE_OK)
        last_error[0] = '\0';
      return status;
    }
    case RULES_FORGE_FORMAT_YAML: {
      if (!has_path && !multiple) {
        DataBindObject *raw_object = nullptr;
        DataBindStatus bind_status =
            data_bind_object_from(codec.get(), fact_type, DATA_BIND_FORMAT_YAML, text, len,
                                  nullptr, &raw_object, &error);
        DataBindObjectHandle object(raw_object);
        if (bind_status != DATA_BIND_OK) {
          set_error_fmt("DataBind YAML parse failed: ", data_bind_error_detail(bind_status, error));
          return RULES_FORGE_ERROR_INVALID_ARGUMENT;
        }
        ruleforge_fact_t inserted = nullptr;
        auto status = insert_data_bind_fact(*session_wrapper->session, fact_type, data_bind_object_value(object.get()), &inserted);
        if (status != RULES_FORGE_OK)
          return status;
        status = publish_single_fact_array(inserted, out_facts, out_loaded_count);
        if (status == RULES_FORGE_OK)
          last_error[0] = '\0';
        return status;
      }
      DataBindValue *raw_value = nullptr;
      DataBindStatus bind_status = DATA_BIND_ERR_INVALID_ARG;
      if (has_path && multiple) {
        bind_status = data_bind_parse_yaml_path_all(codec.get(), fact_type, text, len, path,
                                                    &raw_value, &error);
      } else if (has_path) {
        bind_status =
            data_bind_parse_yaml_path(codec.get(), fact_type, text, len, path, &raw_value, &error);
      } else {
        bind_status = data_bind_parse_yaml_all(codec.get(), fact_type, text, len, &raw_value, &error);
      }
      DataBindValueHandle value(raw_value);
      if (bind_status != DATA_BIND_OK) {
        set_error_fmt("DataBind YAML parse failed: ", data_bind_error_detail(bind_status, error));
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      if (multiple) {
        auto status = insert_data_bind_fact_list(*session_wrapper->session, fact_type, value.get(),
                                                 out_facts, out_loaded_count);
        if (status == RULES_FORGE_OK)
          last_error[0] = '\0';
        return status;
      }
      ruleforge_fact_t inserted = nullptr;
      auto status =
          insert_data_bind_fact(*session_wrapper->session, fact_type, value.get(), &inserted);
      if (status != RULES_FORGE_OK)
        return status;
      status = publish_single_fact_array(inserted, out_facts, out_loaded_count);
      if (status == RULES_FORGE_OK)
        last_error[0] = '\0';
      return status;
    }
    case RULES_FORGE_FORMAT_CSV: {
      if (!multiple) {
        set_error("CSV fact insertion requires select_all != 0");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      DataBindValue *raw_value = nullptr;
      DataBindStatus bind_status =
          has_path ? data_bind_parse_csv_path(codec.get(), fact_type, text, len, path, &raw_value,
                                              &error)
                   : data_bind_parse_csv_all(codec.get(), fact_type, text, len, &raw_value, &error);
      DataBindValueHandle value(raw_value);
      if (bind_status != DATA_BIND_OK) {
        set_error_fmt("DataBind CSV parse failed: ", data_bind_error_detail(bind_status, error));
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      auto status = insert_data_bind_fact_list(*session_wrapper->session, fact_type, value.get(),
                                               out_facts, out_loaded_count);
      if (status == RULES_FORGE_OK)
        last_error[0] = '\0';
      return status;
    }
    case RULES_FORGE_FORMAT_XML: {
      if (!multiple) {
        set_error("XML fact insertion requires select_all != 0");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      DataBindValue *raw_value = nullptr;
      DataBindStatus bind_status = data_bind_parse_xml_path_all(
          codec.get(), fact_type, text, len, has_path ? path : nullptr, &raw_value, &error);
      DataBindValueHandle value(raw_value);
      if (bind_status != DATA_BIND_OK) {
        set_error_fmt("DataBind XML parse failed: ", data_bind_error_detail(bind_status, error));
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      auto status = insert_data_bind_fact_list(*session_wrapper->session, fact_type, value.get(),
                                               out_facts, out_loaded_count);
      if (status == RULES_FORGE_OK)
        last_error[0] = '\0';
      return status;
    }
    }
    set_error("Unsupported DataBind format");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (std::exception const &e) {
    set_error_fmt("Failed to add schema-bound facts: ", e.what());
    return RULES_FORGE_ERROR_FACT_INSERTION_FAILED;
  }
}

void ruleforge_fact_array_free(ruleforge_fact_t *facts) { std::free(facts); }

ruleforge_status_t ruleforge_session_fire_all_rules(ruleforge_stateful_session_t session,
                                                    int max_rules, int *out_fired_count) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    if (!session_wrapper->session->is_consistent()) {
      set_error("Session is inconsistent due to a previous failed RHS transaction. Call reset() "
                "before firing again.");
      return RULES_FORGE_ERROR_SESSION_INCONSISTENT;
    }
    int fired = session_wrapper->session->fire_all_rules(max_rules);
    if (out_fired_count) {
      *out_fired_count = fired;
    }
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::bad_alloc const &) {
    set_error("Script execution allocation failed");
    return RULES_FORGE_ERROR_MEMORY_ALLOCATION;
  } catch (ResourceLimitException const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (std::length_error const &e) {
    set_error(e.what());
    return RULES_FORGE_ERROR_RESOURCE_LIMIT;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (const std::exception &e) {
    set_error_fmt("Failed to fire rules: ", e.what());
    auto wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!wrapper->session->is_consistent())
      return RULES_FORGE_ERROR_SESSION_INCONSISTENT;
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_reset(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    session_wrapper->session->reset();
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to reset session: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

int ruleforge_session_get_fact_count(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return -1;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return -1;
    last_error[0] = '\0';
    return static_cast<int>(session_wrapper->session->get_fact_count());
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get fact count: ", e.what());
    return -1;
  }
}

ruleforge_status_t ruleforge_session_query(ruleforge_stateful_session_t session,
                                          const char *query_name,
                                          const ruleforge_query_argument_t *arguments,
                                          size_t argument_count,
                                          ruleforge_query_result_t *out_query_result) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!query_name) {
    set_error("Query name is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (!out_query_result) {
    set_error("Output Query Result pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_query_result = nullptr;
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;

    if (!arguments && argument_count != 0) {
      set_error("Query arguments are NULL");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    std::vector<QueryValue> inputs;
    inputs.reserve(argument_count);
    for (size_t i = 0; i < argument_count; ++i) {
      auto const& argument = arguments[i];
      if ((argument.fact != nullptr) + (argument.value != nullptr) + (argument.projected != nullptr) != 1) {
        set_error("Each query argument requires exactly one fact or value");
        return RULES_FORGE_ERROR_INVALID_ARGUMENT;
      }
      if (argument.fact) {
        inputs.emplace_back(reinterpret_cast<Fact*>(argument.fact));
      } else if (argument.value) {
        inputs.emplace_back(data_bind_value_to_constraint(argument.value));
      } else {
        inputs.emplace_back(*reinterpret_cast<ConstraintValue const*>(argument.projected));
      }
    }
    QueryResult query_result = session_wrapper->session->execute_query(query_name, inputs);
    if (!query_result.success()) {
      set_error(query_result.error_message().c_str());
      return RULES_FORGE_ERROR_QUERY_FAILED;
    }

    auto result_wrapper = std::make_unique<QueryResultWrapper>();
    result_wrapper->query_result = std::make_unique<QueryResult>(std::move(query_result));
    *out_query_result = reinterpret_cast<ruleforge_query_result_t>(result_wrapper.release());
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (const std::exception &e) {
    set_error_fmt("Failed to execute query: ", e.what());
    return RULES_FORGE_ERROR_QUERY_FAILED;
  }
}

ruleforge_status_t ruleforge_session_destroy(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    if (session_wrapper->active_data_bind_streams != 0) {
      set_error("Cannot destroy session while DataBind streams are active");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    if (session_wrapper->program_session) {
      session_wrapper->program_session->close_runtime();
      session_wrapper->session.reset();
      session_wrapper->program_session->release_scope();
    }
    delete session_wrapper;
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to destroy session: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

// Query result functions
static ruleforge_query_value_t query_value_handle(ConstraintValue const& value) {
  return reinterpret_cast<ruleforge_query_value_t>(&value);
}

int ruleforge_query_result_get_column_count(ruleforge_query_result_t result) {
  auto const* wrapper = reinterpret_cast<QueryResultWrapper const*>(result);
  if (!wrapper || wrapper->query_result->columns().size() > INT_MAX) {
    set_error("Invalid query result or column count");
    return -1;
  }
  last_error[0] = '\0';
  return static_cast<int>(wrapper->query_result->columns().size());
}

const char *ruleforge_query_result_get_column_name(ruleforge_query_result_t result, size_t column) {
  auto const* wrapper = reinterpret_cast<QueryResultWrapper const*>(result);
  if (!wrapper || column >= wrapper->query_result->columns().size()) {
    set_error("Invalid query result or column index");
    return nullptr;
  }
  last_error[0] = '\0';
  return wrapper->query_result->columns()[column].c_str();
}

ruleforge_status_t ruleforge_query_result_get_cell(ruleforge_query_result_t result, size_t row,
                                                  size_t column, ruleforge_query_cell_t *out_cell) {
  auto const* wrapper = reinterpret_cast<QueryResultWrapper const*>(result);
  if (!wrapper || !out_cell || row >= wrapper->query_result->size() ||
      column >= wrapper->query_result->columns().size()) {
    set_error("Invalid query result, row, column, or cell output");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }

  auto const& cell = wrapper->query_result->at(row).at(column);
  if (auto const* fact = std::get_if<Fact*>(&cell)) {
    *out_cell = {reinterpret_cast<ruleforge_fact_t>(*fact), nullptr};
  } else {
    *out_cell = {nullptr, query_value_handle(std::get<ConstraintValue>(cell))};
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_query_value_get_cmeta(ruleforge_query_value_t value,
                                                   const cmeta_data_desc **out_desc,
                                                   const void **out_data,
                                                   size_t *out_size) {
  if (out_desc) *out_desc = nullptr;
  if (out_data) *out_data = nullptr;
  if (out_size) *out_size = 0;
  if (!value || !out_desc || !out_data || !out_size) {
    set_error("Query value or CMeta output pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    g_tls_cmeta_materializer.clear();
    auto const &cv = *reinterpret_cast<ConstraintValue const *>(value);
    TypeCatalog::describe_constraint_value(cv, g_tls_cmeta_materializer,
                                           *out_desc, *out_data, *out_size);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to read query value via CMeta: ", e.what());
    return RULES_FORGE_ERROR_QUERY_FAILED;
  }
}

ruleforge_status_t ruleforge_query_value_get_count(ruleforge_query_value_t value,
                                                   size_t *out_count) {
  if (out_count) *out_count = 0;
  if (!value || !out_count) {
    set_error("Query value or count output pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const &cv = *reinterpret_cast<ConstraintValue const *>(value);
  if (auto const *fl = std::get_if<FactList>(&cv)) {
    *out_count = fl->facts.size();
  } else if (auto const *tl = std::get_if<std::shared_ptr<TypedList>>(&cv)) {
    *out_count = *tl ? (*tl)->values.size() : 0;
  } else if (auto const *vs = std::get_if<std::shared_ptr<ValueSet>>(&cv)) {
    *out_count = *vs ? (*vs)->values.size() : 0;
  } else if (auto const *vm = std::get_if<std::shared_ptr<ValueMap>>(&cv)) {
    *out_count = *vm ? (*vm)->entries.size() : 0;
  } else {
    set_error("Query value is not a collection");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_query_value_get_element(ruleforge_query_value_t value, size_t index,
    ruleforge_query_value_t *out_key, ruleforge_query_cell_t *out_cell) {
  if (!value || !out_key || !out_cell) {
    set_error("Query value, key output, or cell output is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_key = nullptr;
  *out_cell = {};
  auto const& collection = *reinterpret_cast<ConstraintValue const*>(value);
  if (auto const* facts = std::get_if<FactList>(&collection); facts && index < facts->facts.size()) {
    out_cell->fact = reinterpret_cast<ruleforge_fact_t>(facts->facts[index]);
  } else if (auto const* list = std::get_if<std::shared_ptr<TypedList>>(&collection);
      list && *list && index < (*list)->values.size()) {
    out_cell->value = query_value_handle((*list)->values[index]);
  } else if (auto const* set = std::get_if<std::shared_ptr<ValueSet>>(&collection);
      set && *set && index < (*set)->values.size()) {
    out_cell->value = query_value_handle(*std::next((*set)->values.begin(), static_cast<std::ptrdiff_t>(index)));
  } else if (auto const* map = std::get_if<std::shared_ptr<ValueMap>>(&collection);
      map && *map && index < (*map)->entries.size()) {
    auto const& [key, item] = *std::next((*map)->entries.begin(), static_cast<std::ptrdiff_t>(index));
    *out_key = query_value_handle(key);
    out_cell->value = query_value_handle(item);
  } else {
    set_error("Query value is not a collection or the index is out of bounds");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

int ruleforge_query_result_get_size(ruleforge_query_result_t query_result) {
  if (!query_result) {
    set_error("Query Result handle is NULL");
    return -1;
  }
  try {
    auto result_wrapper = reinterpret_cast<QueryResultWrapper *>(query_result);
    last_error[0] = '\0';
    return static_cast<int>(result_wrapper->query_result->size());
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get query result size: ", e.what());
    return -1;
  }
}

ruleforge_status_t ruleforge_query_result_get_fact_at_index(ruleforge_query_result_t query_result,
                                                            int row_index, const char *binding_name,
                                                            ruleforge_fact_t *out_fact) {
  if (!query_result || !binding_name || !out_fact) {
    set_error("Query Result handle, binding name, or output Fact pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  if (row_index < 0) {
    set_error("Row index is negative");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto result_wrapper = reinterpret_cast<QueryResultWrapper *>(query_result);

    if (row_index >= static_cast<int>(result_wrapper->query_result->size())) {
      set_error("Row index out of bounds");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    // Use iterator to access row at index
    auto it = result_wrapper->query_result->begin();
    std::advance(it, row_index);

    // Get the fact from the query result row
    auto fact_opt = (*it).get(std::string(binding_name));
    if (!fact_opt) {
      set_error("Binding name not found");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    // Return the raw pointer - ownership remains with QueryResult
    *out_fact = reinterpret_cast<ruleforge_fact_t>(*fact_opt);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get fact: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_query_result_destroy(ruleforge_query_result_t query_result) {
  if (!query_result) {
    set_error("Query Result handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto result_wrapper = reinterpret_cast<QueryResultWrapper *>(query_result);
    delete result_wrapper;
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to destroy query result: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

// --- Zero-Copy CMeta Fact Reflection ---
ruleforge_status_t ruleforge_fact_get_cmeta(ruleforge_fact_t fact,
                                            const cmeta_data_desc **out_desc,
                                            const void **out_data,
                                            size_t *out_size) {
  if (out_desc) *out_desc = nullptr;
  if (out_data) *out_data = nullptr;
  if (out_size) *out_size = 0;
  if (!fact || !out_desc || !out_data || !out_size) {
    set_error("Fact handle or CMeta output pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  auto const *f = reinterpret_cast<Fact const *>(fact);
  if (!f->is_native_backed() || !f->type_desc->cmeta_desc) {
    set_error("Fact does not have a native CMeta payload");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  *out_desc = f->type_desc->cmeta_desc;
  *out_data = f->native_payload;
  *out_size = f->native_payload_size;
  last_error[0] = '\0';
  return RULES_FORGE_OK;
}

ruleforge_status_t ruleforge_fact_get_field_cmeta(ruleforge_fact_t fact,
                                                  const char *field_name,
                                                  const cmeta_data_desc **out_desc,
                                                  const void **out_data,
                                                  size_t *out_size) {
  if (out_desc) *out_desc = nullptr;
  if (out_data) *out_data = nullptr;
  if (out_size) *out_size = 0;
  if (!fact || !field_name || !out_desc || !out_data || !out_size) {
    set_error("Fact handle, field name, or CMeta output pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto const *f = reinterpret_cast<Fact const *>(fact);
    if (f->is_native_backed()) {
      if (auto const *fd = f->type_desc->find_field(field_name)) {
        if (f->is_field_present(fd->index) &&
            TypeCatalog::get_field_cmeta_view(*f->type_desc, *fd, f->native_payload,
                                              *out_desc, *out_data, *out_size)) {
          last_error[0] = '\0';
          return RULES_FORGE_OK;
        }
      }
    }
    auto field_opt = f->get_field(field_name);
    if (!field_opt) {
      set_error_fmt("Field not found: ", field_name);
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }
    g_tls_cmeta_materializer.clear();
    TypeCatalog::describe_constraint_value(*field_opt, g_tls_cmeta_materializer,
                                           *out_desc, *out_data, *out_size);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (std::exception const &e) {
    set_error_fmt("Failed to read fact field via CMeta: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

const char *ruleforge_fact_get_type_name(ruleforge_fact_t fact) {
  if (!fact) {
    set_error("Fact handle is NULL");
    return nullptr;
  }
  auto const *f = reinterpret_cast<Fact const *>(fact);
  last_error[0] = '\0';
  return f->type.c_str();
}

// --- Session Observability Functions ---

ruleforge_status_t ruleforge_session_enable_tracing(ruleforge_stateful_session_t session,
                                                    int enabled) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    session_wrapper->session->enable_tracing(enabled != 0);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (SessionInconsistentException const &e) {
    return map_session_inconsistent(e);
  } catch (const std::exception &e) {
    set_error_fmt("Failed to enable tracing: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_get_execution_trace(ruleforge_stateful_session_t session,
                                                         int include_network, char *buffer,
                                                         size_t buffer_size,
                                                         size_t *out_actual_length) {
  if (!session || !buffer || !out_actual_length) {
    set_error("Session handle, buffer, or actual length pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    std::string trace = session_wrapper->session->get_execution_trace(include_network != 0);

    *out_actual_length = trace.length();
    if (buffer_size < trace.length() + 1) {
      set_error("Buffer too small for trace");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    memcpy(buffer, trace.c_str(), trace.length() + 1);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get execution trace: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t
ruleforge_session_get_rule_performance_summary(ruleforge_stateful_session_t session, char *buffer,
                                               size_t buffer_size, size_t *out_actual_length) {
  if (!session || !buffer || !out_actual_length) {
    set_error("Session handle, buffer, or actual length pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    std::string summary = session_wrapper->session->get_rule_performance_summary();

    *out_actual_length = summary.length();
    if (buffer_size < summary.length() + 1) {
      set_error("Buffer too small for summary");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    memcpy(buffer, summary.c_str(), summary.length() + 1);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get rule performance summary: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

ruleforge_status_t ruleforge_session_clear_trace(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    session_wrapper->session->get_tracer().clear_trace();
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to clear trace: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}

// --- Session Memory Statistics Functions ---

int64_t ruleforge_session_get_memory_used(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return -1;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return -1;
    last_error[0] = '\0';
    return static_cast<int64_t>(session_wrapper->session->memory_used_bytes());
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get memory used: ", e.what());
    return -1;
  }
}

int64_t ruleforge_session_get_memory_peak(ruleforge_stateful_session_t session) {
  if (!session) {
    set_error("Session handle is NULL");
    return -1;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return -1;
    last_error[0] = '\0';
    return static_cast<int64_t>(session_wrapper->session->memory_peak_bytes());
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get memory peak: ", e.what());
    return -1;
  }
}

ruleforge_status_t ruleforge_session_get_memory_stats(ruleforge_stateful_session_t session,
                                                      char *buffer, size_t buffer_size,
                                                      size_t *out_actual_length) {
  if (!session || !buffer || !out_actual_length) {
    set_error("Session handle, buffer, or actual length pointer is NULL");
    return RULES_FORGE_ERROR_INVALID_ARGUMENT;
  }
  try {
    auto session_wrapper = reinterpret_cast<StatefulSessionWrapper *>(session);
    if (!admit_program_session(session_wrapper))
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    std::string stats = session_wrapper->session->get_memory_stats();

    *out_actual_length = stats.length();
    if (buffer_size < stats.length() + 1) {
      set_error("Buffer too small for stats");
      return RULES_FORGE_ERROR_INVALID_ARGUMENT;
    }

    memcpy(buffer, stats.c_str(), stats.length() + 1);
    last_error[0] = '\0';
    return RULES_FORGE_OK;
  } catch (const std::exception &e) {
    set_error_fmt("Failed to get memory stats: ", e.what());
    return RULES_FORGE_ERROR_GENERIC;
  }
}
