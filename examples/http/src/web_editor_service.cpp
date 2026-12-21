#include "rulesforge/web_editor_service.hpp"

#include "rules_forge.h"
#include "rfl_frontend.hpp"
#include "rfl_parser.hpp"
#include "wasm_execution.hpp"

#include <json_parser.h>

#include <exception>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace rulesforge::web_editor {
namespace {

using JsonOwner = std::unique_ptr<json_value_t, decltype(&json_free)>;

HttpApiResponse bad_request(std::string const& source_name, std::string const& message) {
    FrontendCompileResult result;
    result.ok = false;
    result.errors.push_back({.file_name = source_name, .message = message});
    return HttpApiResponse{
        .status_code = 400u,
        .content_type = "application/json; charset=utf-8",
        .body = serialize_frontend_result_json(result),
    };
}

bool read_json_string(json_value_t const* value,
                      char const* field_name,
                      std::string& out,
                      std::string& error) {
    if (!value || json_type(value) != JSON_STRING) {
        error = std::string("Field '") + field_name + "' must be a JSON string.";
        return false;
    }
    char const* raw = json_string(value);
    std::size_t const len = json_string_len(value);
    out.assign(raw ? raw : "", len);
    if (out.find('\0') != std::string::npos) {
        error = std::string("Field '") + field_name + "' must not contain embedded NUL bytes.";
        return false;
    }
    return true;
}

bool read_string_map(json_value_t const* obj,
                     char const* field_name,
                     std::map<std::string, std::string>& target,
                     std::string& error) {
    if (!obj || json_type(obj) != JSON_OBJECT) {
        error = std::string("Field '") + field_name + "' must be a JSON object.";
        return false;
    }

    std::size_t const count = json_object_size(obj);
    for (std::size_t i = 0; i < count; ++i) {
        char const* key = json_object_key(obj, i);
        std::size_t const key_len = json_object_key_len(obj, i);
        std::string key_str(key ? key : "", key_len);
        if (key_str.empty() || key_str.find('\0') != std::string::npos) {
            error = std::string("Field '") + field_name + "' contains an empty or invalid path key.";
            return false;
        }

        json_value_t const* val = json_object_value(obj, i);
        std::string val_str;
        std::string const entry_name = std::string(field_name) + "." + key_str;
        if (!read_json_string(val, entry_name.c_str(), val_str, error)) {
            return false;
        }

        auto [it, inserted] = target.emplace(std::move(key_str), std::move(val_str));
        if (!inserted) {
            error = std::string("Field '") + field_name + "' contains duplicate key '" + it->first +
                    "'.";
            return false;
        }
    }
    return true;
}

struct ParsedValidateRequest {
    std::string primary_text;
    std::string source_name;
    VirtualWorkspace workspace;
    bool verify_knowledge_base = true;
};

bool read_request_object(json_value_t const* root, std::string& error) {
    if (!root) {
        char const* detail = json_get_error();
        error = std::string("Invalid JSON request body: ") +
                (detail && detail[0] != '\0' ? detail : "parse error");
        return false;
    }
    if (json_type(root) != JSON_OBJECT) {
        error = "JSON request body must be an object.";
        return false;
    }
    return true;
}

bool parse_workspace_request(json_value_t const* root,
                             char const* primary_field,
                             char const* default_source_name,
                             ParsedValidateRequest& out,
                             std::string& error,
                             json_value_t const** facts = nullptr) {
    out.source_name = default_source_name;
    bool has_primary = false;
    std::set<std::string> seen_fields;

    std::size_t const count = json_object_size(root);
    for (std::size_t i = 0; i < count; ++i) {
        char const* key = json_object_key(root, i);
        std::size_t const key_len = json_object_key_len(root, i);
        std::string key_str(key ? key : "", key_len);
        if (!seen_fields.insert(key_str).second) {
            error = "Duplicate JSON field '" + key_str + "'.";
            return false;
        }
        json_value_t const* val = json_object_value(root, i);

        if (key_str == primary_field) {
            if (!read_json_string(val, primary_field, out.primary_text, error)) {
                return false;
            }
            has_primary = true;
        } else if (key_str == "source_name") {
            if (!read_json_string(val, "source_name", out.source_name, error)) {
                return false;
            }
            if (out.source_name.empty()) {
                out.source_name = default_source_name;
            }
        } else if (key_str == "rfl_files") {
            if (!read_string_map(val, "rfl_files", out.workspace.rfl_files, error)) {
                return false;
            }
        } else if (key_str == "schemas") {
            if (!read_string_map(val, "schemas", out.workspace.schemas, error)) {
                return false;
            }
        } else if (facts && key_str == "facts") {
            if (!val || json_type(val) != JSON_ARRAY) {
                error = "Field 'facts' must be a JSON array.";
                return false;
            }
            *facts = val;
        } else if (!facts && key_str == "verify_knowledge_base") {
            if (!val || json_type(val) != JSON_BOOL) {
                error = "Field 'verify_knowledge_base' must be a JSON boolean.";
                return false;
            }
            out.verify_knowledge_base = json_bool(val) != 0;
        } else {
            error = "Unknown JSON field '" + key_str + "'.";
            return false;
        }
    }

    if (!has_primary) {
        error = std::string("Missing required JSON field '") + primary_field + "'.";
        return false;
    }
    if (facts && !*facts) {
        error = "Missing required JSON field 'facts'.";
        return false;
    }
    return true;
}

bool parse_validate_request(std::string_view request_json,
                            char const* primary_field,
                            char const* default_source_name,
                            ParsedValidateRequest& out,
                            std::string& error) {
    if (request_json.empty()) {
        error = "Request body must be a JSON object.";
        return false;
    }
    JsonOwner root(json_parse(request_json.data(), request_json.size()), &json_free);
    return read_request_object(root.get(), error) &&
           parse_workspace_request(root.get(), primary_field, default_source_name, out, error);
}

void maybe_verify_knowledge_base(FrontendCompileResult& result,
                                 std::string const& source_name,
                                 bool verify_kb) {
    if (!verify_kb || !result.ok) {
        return;
    }
    result.ok = static_cast<bool>(detail::publish_rfl_workspace(result.state, source_name, result.errors));
}

FrontendCompileResult compile_workspace(ParsedValidateRequest const& req, WorkspaceSource source,
                                        WasmExecutionService const* deployment) {
    auto catalog = deployment ? deployment->script_catalog() : nullptr;
    if (source == WorkspaceSource::Csv)
        return compile_decision_table_frontend(req.primary_text, req.source_name, req.workspace, std::move(catalog));
    return compile_rfl_frontend(req.primary_text, req.source_name, req.workspace, std::move(catalog));
}

} // namespace

HttpApiResponse WebEditorService::health(bool wasm_execution) {
    std::string body = R"({"status":"ok","engine":"RulesForge","version":")" RULESFORGE_VERSION_STRING
                       R"(","endpoints":["GET /api/v1/health","POST /api/v1/rfl/validate","POST /api/v1/decision-table/validate","POST /api/v1/rfl/tokenize","POST /api/v1/rules/try")";
    if (wasm_execution) body += R"(,"POST /api/v1/rules/execute")";
    body += "]}";
    return HttpApiResponse{
        .status_code = 200u,
        .content_type = "application/json; charset=utf-8",
        .body = std::move(body),
    };
}

HttpApiResponse try_draft(std::string_view body, WasmExecutionService* deployment) {
    try {
        if (body.empty()) return bad_request("<request>", "Request body must be a JSON object.");
        JsonOwner root(json_parse(body.data(), body.size()), &json_free);
        std::string parse_error;
        if (!read_request_object(root.get(), parse_error)) return bad_request("<request>", parse_error);
        auto const* source = json_object_get(root.get(), "source");
        auto const* csv = json_object_get(root.get(), "csv");
        if (static_cast<bool>(source) == static_cast<bool>(csv))
            return bad_request("<request>", "Provide exactly one of 'source' or 'csv'.");
        ParsedValidateRequest req;
        json_value_t const* facts = nullptr;
        if (!parse_workspace_request(root.get(), csv ? "csv" : "source",
                                     csv ? "<decision_table.csv>" : "<input>", req, parse_error, &facts))
            return bad_request("<request>", parse_error);

        auto result = compile_workspace(req, csv ? WorkspaceSource::Csv : WorkspaceSource::Rfl, deployment);
        if (result.ok) {
            auto kb = detail::publish_rfl_workspace(std::move(result.state), req.source_name, result.errors);
            if (kb) {
                auto scripts = deployment ? deployment->create_script_session() : nullptr;
                return execute_draft(*kb, facts, scripts.get());
            }
            result.ok = false;
        }
        return {.status_code = 422u, .body = serialize_frontend_result_json(result)};
    } catch (std::bad_alloc const&) {
        return {.status_code = 500u, .body = R"({"error":"Draft allocation failed"})"};
    } catch (std::exception const& e) {
        auto response = bad_request("<draft>", e.what());
        response.status_code = 422u;
        return response;
    }
}

HttpApiResponse validate_workspace(std::string_view body, WorkspaceSource source,
                                   WasmExecutionService const* deployment) {
    ParsedValidateRequest req;
    std::string parse_error;
    bool const csv = source == WorkspaceSource::Csv;
    if (!parse_validate_request(body, csv ? "csv" : "source", csv ? "<decision_table.csv>" : "<input>",
                                req, parse_error)) {
        return bad_request("<request>", parse_error);
    }

    auto result = compile_workspace(req, source, deployment);
    maybe_verify_knowledge_base(result, req.source_name, req.verify_knowledge_base);

    return HttpApiResponse{
        .status_code = 200u,
        .content_type = "application/json; charset=utf-8",
        .body = serialize_frontend_result_json(result),
    };
}

HttpApiResponse WebEditorService::validate_rfl(std::string_view request_json) {
    return validate_workspace(request_json, WorkspaceSource::Rfl, nullptr);
}

HttpApiResponse WebEditorService::validate_decision_table(std::string_view request_json) {
    return validate_workspace(request_json, WorkspaceSource::Csv, nullptr);
}

HttpApiResponse WebEditorService::tokenize_rfl(std::string_view request_json) {
    if (request_json.empty()) {
        return bad_request("<request>", "Request body must be a JSON object.");
    }

    JsonOwner root(json_parse(request_json.data(), request_json.size()), &json_free);
    if (!root) {
        char const* detail = json_get_error();
        return bad_request("<request>",
                           std::string("Invalid JSON request body: ") +
                               (detail && detail[0] != '\0' ? detail : "parse error"));
    }
    if (json_type(root.get()) != JSON_OBJECT) {
        return bad_request("<request>", "JSON request body must be an object.");
    }

    std::string source;
    std::string source_name = "<input>";
    bool has_source = false;
    std::set<std::string> seen_fields;
    std::string error;

    std::size_t const count = json_object_size(root.get());
    for (std::size_t i = 0; i < count; ++i) {
        char const* key = json_object_key(root.get(), i);
        std::size_t const key_len = json_object_key_len(root.get(), i);
        std::string key_str(key ? key : "", key_len);
        if (!seen_fields.insert(key_str).second) {
            return bad_request("<request>", "Duplicate JSON field '" + key_str + "'.");
        }
        json_value_t const* val = json_object_value(root.get(), i);
        if (key_str == "source") {
            if (!read_json_string(val, "source", source, error)) {
                return bad_request("<request>", error);
            }
            has_source = true;
        } else if (key_str == "source_name") {
            if (!read_json_string(val, "source_name", source_name, error)) {
                return bad_request("<request>", error);
            }
            if (source_name.empty()) {
                source_name = "<input>";
            }
        } else {
            return bad_request("<request>", "Unknown JSON field '" + key_str + "'.");
        }
    }

    if (!has_source) {
        return bad_request("<request>", "Missing required JSON field 'source'.");
    }

    auto tokens = tokenize_rfl_frontend(source, source_name);
    return HttpApiResponse{
        .status_code = 200u,
        .content_type = "application/json; charset=utf-8",
        .body = serialize_tokens_json(tokens),
    };
}

} // namespace rulesforge::web_editor
