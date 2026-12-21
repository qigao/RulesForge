#pragma once

#include <string>
#include <string_view>

namespace rulesforge::web_editor {

struct HttpApiResponse {
    unsigned int status_code = 200u;
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
};

// Stateless HTTP JSON service layer backed by RulesForge's real parser,
// DataBind schema importer, semantic analyzer, and KnowledgeBase compiler.
class WebEditorService {
public:
    static HttpApiResponse health(bool wasm_execution = false);

    // POST /api/v1/rfl/validate
    // JSON request:
    // {
    //   "source": "<rfl text>",                 (required string)
    //   "source_name": "main.rfl",              (optional string)
    //   "rfl_files": { "a/b.rfl": "..." },      (optional object<string, string>)
    //   "schemas":   { "order.schema": "..." }, (optional object<string, string>)
    //   "verify_knowledge_base": true           (optional bool, default true)
    // }
    static HttpApiResponse validate_rfl(std::string_view request_json);

    // POST /api/v1/decision-table/validate
    // JSON request:
    // {
    //   "csv": "<decision table csv>",          (required string)
    //   "source_name": "rules.csv",             (optional string)
    //   "rfl_files": { ... },                   (optional object<string, string>)
    //   "schemas":   { ... },                   (optional object<string, string>)
    //   "verify_knowledge_base": true           (optional bool, default true)
    // }
    static HttpApiResponse validate_decision_table(std::string_view request_json);

    // POST /api/v1/rfl/tokenize
    // JSON request:
    // {
    //   "source": "<rfl text>",                 (required string)
    //   "source_name": "main.rfl"               (optional string)
    // }
    static HttpApiResponse tokenize_rfl(std::string_view request_json);
};

} // namespace rulesforge::web_editor
