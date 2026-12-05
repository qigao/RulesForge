#include "wasm_execution.hpp"

#include "execution/rhs_wasm_codegen.hpp"
#include "model/data_bind_fact.hpp"
#include "model/parsed_rule.hpp"
#include "runtime/stateful_session.hpp"

#include <core/process.h>
#include <core/uuid.h>
#include <file/fs.h>
#include <json_parser.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>

namespace rulesforge::web_editor {
namespace {

constexpr std::size_t kMaxInputFacts = 256;
constexpr std::size_t kMaxFactNodes = 32768;
constexpr std::size_t kMaxOutputBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxFactDepth = 64;
constexpr int kMaxFiredRules = 1000;
constexpr std::size_t kMaxGeneratedSourceBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxCompilerDiagnostics = 64 * 1024;
constexpr uint64_t kCompilerDeadlineMs = 10000;

using Json = std::unique_ptr<json_value_t, decltype(&json_free)>;
Json json(json_value_t* value) {
    if (!value) throw std::bad_alloc();
    return {value, json_free};
}

void put(Json const& object, std::string_view key, Json value) {
    if (!json_object_add_n(object.get(), key.data(), key.size(), value.get())) throw std::bad_alloc();
    value.release();
}

void append(Json const& array, Json value) {
    if (!json_array_add_checked(array.get(), value.get())) throw std::bad_alloc();
    value.release();
}

std::string serialize(json_value_t const* value, bool pretty = false) {
    std::size_t size = 0;
    auto* raw = pretty ? json_serialize_pretty(value, &size) : json_serialize(value, &size);
    std::unique_ptr<char, decltype(&json_serialize_free)> text(raw, json_serialize_free);
    if (!text) throw std::bad_alloc();
    return std::string(text.get(), size);
}

HttpApiResponse error(unsigned status, char const* message) {
    auto response = json(json_create_object());
    put(response, "error", json(json_create_string(message)));
    return {.status_code = status, .body = serialize(response.get())};
}

class FactOutput {
public:
    explicit FactOutput(std::vector<Fact*> const& facts) {
        if (facts.size() > kMaxFactNodes)
            throw std::length_error("Rule result exceeds the HTTP output budget");
        for (auto const* fact : facts) ids_.emplace(fact, fact->id);
    }

    Json encode(Fact const& fact) {
        charge(fact.type.size());
        auto fields = json(json_create_object());
        for (auto const& [name, value] : fact.fields) {
            charge(name.size());
            put(fields, name, encode_value(value, 1));
        }
        auto object = json(json_create_object());
        put(object, "id", json(json_create_int64(fact.id)));
        put(object, "type", json(json_create_string_n(fact.type.data(), fact.type.size())));
        put(object, "fields", std::move(fields));
        return object;
    }

private:
    void charge(std::size_t bytes = 0) {
        if (nodes_ == kMaxFactNodes || bytes > kMaxOutputBytes - bytes_)
            throw std::length_error("Rule result exceeds the HTTP output budget");
        ++nodes_;
        bytes_ += bytes;
    }

    Json string(std::string const& text) {
        charge(text.size());
        return json(json_create_string_n(text.data(), text.size()));
    }

    Json encode_value(ConstraintValue const& value, std::size_t depth) {
        if (depth > kMaxFactDepth) throw std::length_error("Rule result nesting exceeds the HTTP output budget");
        charge();
        return std::visit([&](auto const& item) -> Json {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, NilValue>) {
                return json(json_create_null());
            } else if constexpr (std::is_same_v<T, bool>) {
                return json(json_create_bool(item));
            } else if constexpr (std::is_same_v<T, int64_t>) {
                return json(json_create_int64(item));
            } else if constexpr (std::is_same_v<T, uint64_t>) {
                return json(json_create_uint64(item));
            } else if constexpr (std::is_same_v<T, double>) {
                if (!std::isfinite(item)) throw std::runtime_error("Non-finite rule result");
                return json(json_create_number(item));
            } else if constexpr (std::is_same_v<T, std::string>) {
                return string(item);
            } else if constexpr (std::is_same_v<T, std::shared_ptr<TypedList>> ||
                                 std::is_same_v<T, std::shared_ptr<ValueSet>>) {
                auto array = json(json_create_array());
                if (item) for (auto const& child : item->values) append(array, encode_value(child, depth + 1));
                return array;
            } else if constexpr (std::is_same_v<T, std::shared_ptr<ValueMap>>) {
                auto array = json(json_create_array());
                if (item) for (auto const& [key, child] : item->entries) {
                    auto entry = json(json_create_object());
                    put(entry, "key", encode_value(key, depth + 1));
                    put(entry, "value", encode_value(child, depth + 1));
                    append(array, std::move(entry));
                }
                return array;
            } else if constexpr (std::is_same_v<T, FactList>) {
                auto array = json(json_create_array());
                for (auto const* fact : item.facts) {
                    charge();
                    auto found = ids_.find(fact);
                    append(array, found != ids_.end() ? json(json_create_int64(found->second)) : json(json_create_null()));
                }
                return array;
            } else if constexpr (std::is_same_v<T, DurationValue>) {
                return json(json_create_int64(item.milliseconds));
            } else {
                return string(to_string(value));
            }
        }, value);
    }

    std::size_t nodes_ = 0;
    std::size_t bytes_ = 0;
    std::unordered_map<Fact const*, int64_t> ids_;
};

ConstraintValue declared_value(json_value_t const* value, std::size_t depth, std::size_t& nodes) {
    if (depth > kMaxFactDepth || ++nodes > kMaxFactNodes)
        throw std::invalid_argument("Draft fact values exceed the input budget");
    switch (json_type(value)) {
    case JSON_NULL: return NilValue{};
    case JSON_BOOL: return json_bool(value);
    case JSON_STRING: return std::string(json_string(value), json_string_len(value));
    case JSON_NUMBER: {
        std::size_t size = 0;
        auto const* begin = json_number_text(value, &size);
        auto const* end = begin + size;
        if (std::string_view(begin, size).find_first_of(".eE") != std::string_view::npos) {
            double number = json_number(value);
            if (std::isfinite(number)) return number;
        } else {
            int64_t signed_value = 0;
            auto signed_parse = std::from_chars(begin, end, signed_value);
            if (signed_parse.ec == std::errc{} && signed_parse.ptr == end) return signed_value;
            uint64_t unsigned_value = 0;
            auto unsigned_parse = std::from_chars(begin, end, unsigned_value);
            if (unsigned_parse.ec == std::errc{} && unsigned_parse.ptr == end) return unsigned_value;
        }
        throw std::invalid_argument("Draft fact contains a number outside the supported range");
    }
    case JSON_ARRAY: {
        auto list = std::make_shared<TypedList>();
        for (std::size_t i = 0; i < json_array_size(value); ++i)
            list->values.push_back(declared_value(json_array_get(value, i), depth + 1, nodes));
        return list;
    }
    case JSON_OBJECT: {
        auto map = std::make_shared<ValueMap>();
        for (std::size_t i = 0; i < json_object_size(value); ++i) {
            std::string key(json_object_key(value, i), json_object_key_len(value, i));
            auto item = declared_value(json_object_value(value, i), depth + 1, nodes);
            if (!map->entries.emplace(std::move(key), std::move(item)).second)
                throw std::invalid_argument("Draft fact contains a duplicate map key");
        }
        return map;
    }
    }
    throw std::invalid_argument("Unsupported draft fact value");
}

void bind_schema_fact(Fact& fact, json_value_t const* fields, DataBind* codec) {
    auto text = serialize(fields);
    DataBindObjectOptions options = DATA_BIND_OBJECT_OPTIONS_INIT;
    DataBindError diagnostic = DATA_BIND_ERROR_INIT;
    DataBindObject* raw = nullptr;
    auto status = data_bind_object_from(codec, fact.type.c_str(), DATA_BIND_FORMAT_JSON, text.data(), text.size(),
                                        &options, &raw, &diagnostic);
    std::unique_ptr<DataBindObject, decltype(&data_bind_object_free)> object(raw, data_bind_object_free);
    if (status != DATA_BIND_OK) {
        if (status == DATA_BIND_ERR_OOM) throw std::bad_alloc();
        throw std::invalid_argument(diagnostic.message[0] ? diagnostic.message : data_bind_status_name(status));
    }
    if (!populate_fact_from_data_bind_value(fact, data_bind_object_value(object.get()), codec, fact.type.c_str()))
        throw std::invalid_argument("Fact fields could not be bound to " + fact.type);
}

struct DraftFactRoute {
    std::string entry_point;
    std::optional<int64_t> event_time_ms;
};

void load_input(StatefulSession& state, json_value_t const* facts, SchemaValidator const* declarations = nullptr) {
    auto const kb = state.get_knowledge_base();
    auto const count = json_array_size(facts);
    std::size_t nodes = 0;
    std::vector<std::shared_ptr<Fact>> loaded;
    loaded.reserve(count);
    std::vector<DraftFactRoute> routes;
    std::optional<int64_t> watermark;
    for (std::size_t i = 0; i < count; ++i) {
        auto const* entry = json_array_get(facts, i);
        auto const* type_json = json_object_get(entry, "type");
        auto const* fields = json_object_get(entry, "fields");
        auto const* stream_json = declarations ? json_object_get(entry, "entry_point") : nullptr;
        auto const* time_json = declarations ? json_object_get(entry, "event_time_ms") : nullptr;
        std::size_t const expected_fields = 2 + (stream_json != nullptr) + (time_json != nullptr);
        if (json_object_size(entry) != expected_fields || !type_json || json_type(type_json) != JSON_STRING ||
            !fields || json_type(fields) != JSON_OBJECT) {
            throw std::invalid_argument("Each input fact requires a type string and a fields object");
        }
        auto fact = std::make_shared<Fact>();
        fact->type.assign(json_string(type_json), json_string_len(type_json));
        if (fact->type.empty() || fact->type.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid input fact type");
        if (auto* codec = kb->find_data_bind_codec(fact->type)) {
            bind_schema_fact(*fact, fields, codec);
        } else if (declarations) {
            for (std::size_t field = 0; field < json_object_size(fields); ++field) {
                std::string key(json_object_key(fields, field), json_object_key_len(fields, field));
                if (fact->fields.find(key) != fact->fields.end())
                    throw std::invalid_argument("Draft fact contains a duplicate field");
                fact->fields[key] = declared_value(json_object_value(fields, field), 1, nodes);
            }
            if (!declarations->prepare_rhs_insert(*fact)) {
                auto errors = declarations->validate(*fact);
                throw SchemaValidationException(std::move(errors));
            }
        } else {
            throw std::invalid_argument("Unknown schema fact type: " + fact->type);
        }

        if (declarations) {
            DraftFactRoute route;
            if (stream_json) {
                if (json_type(stream_json) != JSON_STRING || json_string_len(stream_json) == 0)
                    throw std::invalid_argument("entry_point must be a nonempty string");
                route.entry_point.assign(json_string(stream_json), json_string_len(stream_json));
            }
            if (time_json) {
                auto value = declared_value(time_json, 1, nodes);
                auto const* time = std::get_if<int64_t>(&value);
                if (!time || !stream_json)
                    throw std::invalid_argument("event_time_ms requires an integer timestamp and an entry_point");
                route.event_time_ms = *time;
                if (!watermark || *time > *watermark) watermark = *time;
            }
            routes.push_back(std::move(route));
        }
        loaded.push_back(std::move(fact));
    }
    if (!declarations) {
        state.add_facts(loaded);
        return;
    }
    if (watermark) state.enable_event_time_mode();
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        auto const& route = routes[i];
        if (route.event_time_ms) {
            state.insert_event_into(route.entry_point, loaded[i], *route.event_time_ms);
        } else if (!route.entry_point.empty()) {
            state.insert_into(route.entry_point, loaded[i]);
        } else {
            state.add_fact(loaded[i]);
        }
    }
    if (watermark) state.advance_event_time(*watermark);
}

HttpApiResponse snapshot_result(StatefulSession& session, bool pretty = false) {
    auto const fired = session.fire_all_rules(kMaxFiredRules);
    if (fired == kMaxFiredRules && session.pending_activation_count() != 0)
        return error(422, "Rule execution limit exceeded");

    auto snapshot = session.facts_snapshot();
    FactOutput encoder(snapshot);
    auto output_facts = json(json_create_array());
    for (auto const* fact : snapshot) append(output_facts, encoder.encode(*fact));
    auto response = json(json_create_object());
    put(response, "fired", json(json_create_int64(fired)));
    put(response, "facts", std::move(output_facts));
    auto payload = serialize(response.get(), pretty);
    if (payload.size() > kMaxOutputBytes) return error(422, "Rule result exceeds the HTTP output budget");
    return {.body = std::move(payload)};
}

class CompilerFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class CompilerOutput {
public:
    CompilerOutput() {
        uuid_t id;
        char identifier[SALTS_UUID_STRING_SIZE];
        if (uuid_v4_generate(id) != SALTS_OK || uuid_format(id, identifier, sizeof(identifier)) != SALTS_OK)
            throw CompilerFailure("Could not generate an identifier for the draft compiler output");
        auto dir = std::filesystem::temp_directory_path().u8string();
        directory_ = std::string(dir.begin(), dir.end()) + "/rulesforge-" + identifier;
        wasm_ = directory_ + "/rhs.wasm";
        int const status = fs_mkdir(directory_.c_str(), 0700);
        if (status != SALTS_OK)
            throw CompilerFailure("Create draft compiler directory failed (" + std::to_string(status) + ")");
    }

    ~CompilerOutput() {
        fs_unlink(wasm_.c_str());
        fs_rmdir(directory_.c_str());
    }

    CompilerOutput(CompilerOutput const&) = delete;
    CompilerOutput& operator=(CompilerOutput const&) = delete;
    std::string const& wasm_path() const { return wasm_; }

private:
    std::string directory_;
    std::string wasm_;
};

std::unique_ptr<WasmRhsModule> compile_wasm(std::string_view source) {
    if (source.size() > kMaxGeneratedSourceBytes)
        throw std::length_error("Generated RHS C exceeds the draft compiler budget");
    // wasm-ld needs a seekable output when writing Wasm sections.
    CompilerOutput output;
    char const* const args[] = {
        "--target=wasm32-unknown-unknown", "-x", "c", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-ffreestanding", "-nostdlib", "-Wl,--no-entry", "-o", output.wasm_path().c_str(), "-", nullptr,
    };
    process_options_t options;
    process_options_init(&options);
    options.program = "clang";
    options.args = args;
    options.flags = SALTS_PROCESS_PIPE_STDIN | SALTS_PROCESS_CAPTURE_STDOUT | SALTS_PROCESS_CAPTURE_STDERR;
    options.timeout_ms = kCompilerDeadlineMs;
    options.max_output_bytes = kMaxCompilerDiagnostics;
    process_t* child = nullptr;
    int const spawn_status = process_spawn(&options, &child);
    if (spawn_status != SALTS_OK)
        throw CompilerFailure("Start Wasm compiler failed (" + std::to_string(spawn_status) +
                              "). Put Wasm-capable clang and wasm-ld on the server PATH.");
    std::unique_ptr<process_t, decltype(&process_destroy)> proc(child, process_destroy);

    int write_status = SALTS_OK;
    while (!source.empty()) {
        std::size_t written = 0;
        write_status = process_write_stdin(proc.get(), source.data(), source.size(), &written);
        if (write_status != SALTS_OK || written == 0) break;
        source.remove_prefix(written);
    }
    int const close_status = process_close_stdin(proc.get());
    process_result_t result{};
    int const wait_status = process_wait(proc.get(), &result);
    if (wait_status != SALTS_OK)
        throw CompilerFailure("Wait for Wasm compiler failed (" + std::to_string(wait_status) + ")");
    if (result.state != SALTS_PROCESS_EXITED || result.exit_code != 0) {
        std::array<char, 4096> diagnostic;
        std::size_t count = 0;
        process_read_stderr(proc.get(), diagnostic.data(), diagnostic.size(), &count);
        throw CompilerFailure("Wasm compiler " + std::string(process_state_name(result.state)) +
                              " (exit " + std::to_string(result.exit_code) + "): " +
                              std::string(diagnostic.data(), count));
    }
    if (!source.empty() || close_status != SALTS_OK)
        throw CompilerFailure("Send RHS C to Wasm compiler failed (write " + std::to_string(write_status) +
                              ", close " + std::to_string(close_status) + ")");

    return std::make_unique<WasmRhsModule>(output.wasm_path());
}

} // namespace

WasmExecutionService::WasmExecutionService(std::string const& bundle, std::string const& module)
    : module_(module), program_(bundle, ScriptProgram::NativeModules::Disallowed) {
    auto admission = program_.create_session();
    catalog_ = admission->knowledge_base()->get_parser_state().script_catalog;
    std::ostringstream source;
    module_.verify(write_rhs_wasm_c(source, admission->knowledge_base()->get_rules()));
}

HttpApiResponse WasmExecutionService::execute(std::string_view body) {
    try {
        Json document(json_parse(body.data(), body.size()), json_free);
        auto const* facts = json_object_get(document.get(), "facts");
        if (json_object_size(document.get()) != 1 || !facts || json_type(facts) != JSON_ARRAY)
            return error(400, "Expected a JSON object with a facts array");
        if (json_array_size(facts) > kMaxInputFacts) return error(413, "Too many input facts");

        auto runner = module_.create_runner();
        auto scripts = program_.create_session();
        auto session = scripts->create_engine();
        session->set_rhs_runner(*runner);
        load_input(*session, facts);
        return snapshot_result(*session);
    } catch (std::invalid_argument const& e) {
        return error(400, e.what());
    } catch (std::bad_alloc const&) {
        return {.status_code = 500, .body = R"({"error":"Rule execution allocation failed"})"};
    } catch (std::exception const& e) {
        return error(422, e.what());
    }
}

std::unique_ptr<ScriptProgramSession> WasmExecutionService::create_script_session() {
    return program_.create_session();
}

HttpApiResponse execute_draft(KnowledgeBase& draft, json_value_t const* facts, ScriptProgramSession* scripts) {
    if (json_array_size(facts) > kMaxInputFacts) return error(413, "Too many input facts");
    try {
        auto const& parser = draft.get_parser_state();
        SchemaValidator declarations(parser.parsed_declarations, parser.parsed_enums);
        std::unique_ptr<WasmRhsModule> module;
        std::unique_ptr<RhsRunner> runner;
        auto session = draft.create_session();
        if (scripts) session->set_script_invoker(scripts);
        load_input(*session, facts, &declarations);
        auto const& rules = draft.get_rules();
        if (std::ranges::any_of(rules, [](ParsedRule const& rule) { return !rule.compiled_actions.empty(); })) {
            std::ostringstream source;
            auto const fingerprint = write_rhs_wasm_c(source, rules);
            module = compile_wasm(source.view());
            module->verify(fingerprint);
            runner = module->create_runner();
            session->set_rhs_runner(*runner);
        }
        return snapshot_result(*session, true);
    } catch (CompilerFailure const& e) {
        return error(503, e.what());
    } catch (SchemaValidationException const& e) {
        return error(400, e.what());
    } catch (std::invalid_argument const& e) {
        return error(400, e.what());
    } catch (std::bad_alloc const&) {
        return {.status_code = 500, .body = R"({"error":"Rule execution allocation failed"})"};
    } catch (std::exception const& e) {
        return error(422, e.what());
    }
}

} // namespace rulesforge::web_editor
