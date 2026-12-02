#pragma once

#include "diagnostics/errors.hpp"
#include "model/rfl_parser_state.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class KnowledgeBase;

namespace rulesforge::detail {

struct RflSource {
    std::string name;
    std::string identity;
    std::string contents;
};

using RflImportResolver =
    std::function<std::vector<RflSource>(std::string_view relative_path, bool wildcard)>;

class RflWorkspace {
public:
    RflWorkspace(std::vector<StructuredError>& errors, RflImportResolver resolve)
        : errors_(errors), resolve_(std::move(resolve)) {}

    void load(std::string_view contents, std::string const& name, std::string const& identity,
              bool primary);
    parser_state state;

private:
    std::vector<StructuredError>& errors_;
    RflImportResolver resolve_;
    std::map<std::string, bool> sources_;
};

bool analyze_rfl_workspace(parser_state& state, std::string const& source,
                           std::vector<StructuredError>& errors);

std::optional<std::string> generate_decision_table_rfl(
    std::string_view csv, std::string const& source, std::vector<StructuredError>& errors);

std::shared_ptr<KnowledgeBase> publish_rfl_workspace(
    parser_state state, std::string const& source, std::vector<StructuredError>& errors);

} // namespace rulesforge::detail
