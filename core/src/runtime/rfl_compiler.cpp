#include "rfl_parser.hpp"

#include "databind_schema_importer.hpp"
#include "diagnostics/logging_control.hpp"
#include "rfl_compile_workspace.hpp"
#include "runtime/rfl_source.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace {
using rulesforge::detail::RflSource;
using rulesforge::detail::RflWorkspace;

void log_parsing_errors(ParsingResult const& result) {
  if (result.errors.empty()) return;
  loge("Rule parsing failed with {} error(s):", result.errors.size());
  for (auto const& error : result.errors) loge("  {}", error.to_string());
}

RflSource read_source(std::filesystem::path const& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) throw std::runtime_error("Could not open file '" + path.generic_string() + "'.");
  return {path.generic_string(), std::filesystem::canonical(path).generic_string(),
          {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()}};
}

std::vector<RflSource> resolve_disk_import(std::vector<std::string> const& roots,
                                          std::string_view relative, bool wildcard) {
  for (auto const& root : roots) {
    auto path = std::filesystem::path(root) / relative;
    if (!wildcard) {
      if (std::filesystem::is_regular_file(path)) return {read_source(path)};
      continue;
    }

    if (!std::filesystem::is_directory(path)) continue;
    std::vector<std::filesystem::path> matches;
    for (auto const& entry : std::filesystem::directory_iterator(path)) {
      if (entry.path().extension() == ".rfl" && entry.is_regular_file()) {
        matches.push_back(entry.path());
      }
    }
    if (matches.empty()) continue;
    std::sort(matches.begin(), matches.end());
    std::vector<RflSource> resolved;
    resolved.reserve(matches.size());
    for (auto const& match : matches) resolved.push_back(read_source(match));
    return resolved;
  }
  return {};
}

bool validate_workspace(RflWorkspace& workspace, std::vector<std::string> const& roots,
                        std::vector<StructuredError>& errors, std::string const& source) {
  return errors.empty() &&
         rulesforge::import_databind_schemas(workspace.state, roots, errors, source) &&
         rulesforge::detail::analyze_rfl_workspace(workspace.state, source, errors);
}

std::shared_ptr<KnowledgeBase> finish_workspace(RflWorkspace& workspace,
                                               std::vector<std::string> const& roots,
                                               ParsingResult& result, std::string const& source,
                                               bool log_errors) {
  result.success = false;
  if (validate_workspace(workspace, roots, result.errors, source)) {
    auto program = rulesforge::detail::publish_rfl_workspace(std::move(workspace.state), source,
                                                              result.errors);
    result.success = static_cast<bool>(program);
    if (result.success) return program;
  }
  if (log_errors) log_parsing_errors(result);
  return nullptr;
}
} // namespace

std::shared_ptr<KnowledgeBase> rulesforge::detail::publish_rfl_workspace(
    parser_state state, std::string const& source, std::vector<StructuredError>& errors) {
  try {
    return KnowledgeBase::create(std::move(state));
  } catch (std::exception const& error) {
    errors.push_back({.file_name = source,
                      .message = "KnowledgeBase build failed: " + std::string(error.what())});
    return nullptr;
  }
}

std::optional<parser_state> rulesforge::detail::prepare_rfl_source(
    std::string const& input, std::string const& source, std::vector<StructuredError>& errors,
    std::shared_ptr<ScriptCatalog const> scripts) {
  std::filesystem::path path(source);
  std::vector<std::string> roots{path.parent_path().string()};
  RflWorkspace workspace(errors, [&](std::string_view relative, bool wildcard) {
    return resolve_disk_import(roots, relative, wildcard);
  });
  workspace.state.script_catalog = std::move(scripts);
  try {
    workspace.load(input, source, std::filesystem::weakly_canonical(path).generic_string(), true);
  } catch (std::runtime_error const& error) {
    errors.push_back({.file_name = source, .message = error.what()});
  }
  if (!validate_workspace(workspace, roots, errors, source)) return std::nullopt;
  return std::move(workspace.state);
}

std::shared_ptr<KnowledgeBase> build_knowledge_base(std::string const& input, ParsingResult& result,
                                                   std::string const& source_name, bool log_errors,
                                                   std::shared_ptr<rulesforge::ScriptCatalog const> scripts) {
  result = {.success = false, .errors = {}};
  auto const source = source_name.empty() ? std::string("<input>") : source_name;
  auto state = rulesforge::detail::prepare_rfl_source(input, source, result.errors, std::move(scripts));
  if (state) {
    auto program = rulesforge::detail::publish_rfl_workspace(std::move(*state), source, result.errors);
    result.success = static_cast<bool>(program);
    if (result.success) return program;
  }
  if (log_errors) log_parsing_errors(result);
  return nullptr;
}

std::shared_ptr<KnowledgeBase> build_knowledge_base(ParsingResult& result, std::string const& file_path) {
  return build_knowledge_base(file_path, {std::filesystem::path(file_path).parent_path().string()}, result);
}

std::shared_ptr<KnowledgeBase> build_knowledge_base(std::string const& file_path,
                                                   std::vector<std::string> const& base_dirs,
                                                   ParsingResult& result) {
  return build_knowledge_base(std::vector<std::string>{file_path}, base_dirs, result);
}

std::shared_ptr<KnowledgeBase> build_knowledge_base(std::vector<std::string> const& file_paths,
                                                   std::vector<std::string> const& base_dirs,
                                                   ParsingResult& result) {
  result = {};
  auto const primary = file_paths.empty() ? std::string("<input>") : file_paths.front();
  RflWorkspace workspace(result.errors, [&](std::string_view relative, bool wildcard) {
    return resolve_disk_import(base_dirs, relative, wildcard);
  });
  for (std::size_t i = 0; i < file_paths.size() && result.errors.empty(); ++i) {
    try {
      auto source = read_source(file_paths[i]);
      workspace.load(source.contents, source.name, source.identity, i == 0);
    } catch (std::runtime_error const& error) {
      result.errors.push_back({.file_name = file_paths[i], .message = error.what()});
    }
  }
  return finish_workspace(workspace, base_dirs, result, primary, true);
}

std::shared_ptr<KnowledgeBase> build_knowledge_base_from_csv(std::string const& path,
                                                            ParsingResult& result) {
  RflSource file;
  try {
    file = read_source(path);
  } catch (std::runtime_error const& error) {
    result = {.success = false, .errors = {{.file_name = path, .message = error.what()}}};
    log_parsing_errors(result);
    return nullptr;
  }
  return build_knowledge_base_from_csv_string(file.contents, result, file.name);
}

std::shared_ptr<KnowledgeBase> build_knowledge_base_from_csv_string(
    std::string const& csv, ParsingResult& result, std::string const& source_name) {
  result = {};
  auto const source = source_name.empty() ? std::string("<decision_table.csv>") : source_name;
  auto generated = rulesforge::detail::generate_decision_table_rfl(csv, source, result.errors);
  if (generated) return build_knowledge_base(*generated, result, source);
  result.success = false;
  log_parsing_errors(result);
  return nullptr;
}
