#pragma once

#include "rulesforge/web_editor_service.hpp"
#include "script/script_program.hpp"
#include "wasm_rhs.hpp"

struct json_value_s;
namespace rulesforge { struct ScriptCatalog; }

namespace rulesforge::web_editor {

class WasmExecutionService {
public:
    WasmExecutionService(std::string const& bundle, std::string const& module);
    HttpApiResponse execute(std::string_view body);
    std::unique_ptr<ScriptProgramSession> create_script_session();
    std::shared_ptr<ScriptCatalog const> script_catalog() const { return catalog_; }

private:
    WasmRhsModule module_;
    ScriptProgram program_;
    std::shared_ptr<ScriptCatalog const> catalog_;
};

enum class WorkspaceSource { Rfl, Csv };
HttpApiResponse validate_workspace(std::string_view body, WorkspaceSource source,
                                   WasmExecutionService const* deployment);
HttpApiResponse try_draft(std::string_view body, WasmExecutionService* deployment);
HttpApiResponse execute_draft(KnowledgeBase& draft, json_value_s const* facts, ScriptProgramSession* scripts);

} // namespace rulesforge::web_editor
