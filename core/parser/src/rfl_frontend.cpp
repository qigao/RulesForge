#include "rfl_frontend.hpp"
#include "rfl_compile_workspace.hpp"

#include "ast_transformer.hpp"
#include "databind_schema_importer.hpp"
#include "decision_table_converter.hpp"
#include "decision_table_parser.hpp"
#include "expression_descriptor.hpp"
#include "rfl_lexer.hpp"
#include "rfl_parser_impl.hpp"
#include "semantic_analyzer.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <regex>
#include <stdexcept>
#include <utility>

namespace rulesforge {
namespace {

bool is_whitespace_only(std::string_view text) {
    return text.find_first_not_of(" \t\r\n") == std::string_view::npos;
}

bool normalize_virtual_path(std::string_view raw, std::string& normalized) {
    normalized.clear();
    if (raw.empty() || raw.find('\0') != std::string_view::npos) {
        return false;
    }

    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && (raw[i] == '/' || raw[i] == '\\')) {
            ++i;
        }
        if (i >= raw.size()) {
            break;
        }
        std::size_t start = i;
        while (i < raw.size() && raw[i] != '/' && raw[i] != '\\') {
            ++i;
        }
        std::string_view part = raw.substr(start, i - start);
        if (part == ".") {
            continue;
        }
        if (part == "..") {
            if (parts.empty()) {
                return false;
            }
            parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }

    for (std::size_t idx = 0; idx < parts.size(); ++idx) {
        if (idx > 0) {
            normalized.push_back('/');
        }
        normalized.append(parts[idx]);
    }
    return !normalized.empty();
}

std::string logical_parent_dir(std::string_view logical_path) {
    std::string norm;
    if (!normalize_virtual_path(logical_path, norm)) {
        return {};
    }
    auto const slash = norm.find_last_of('/');
    if (slash == std::string::npos) {
        return {};
    }
    return norm.substr(0, slash);
}

std::string join_logical_dir(std::string const& base_dir, std::string const& rel) {
    if (base_dir.empty()) {
        return rel;
    }
    return base_dir + "/" + rel;
}

void merge_parser_state(parser_state& dst, parser_state&& src) {
    dst.parsed_rules.insert(dst.parsed_rules.end(),
                            std::make_move_iterator(src.parsed_rules.begin()),
                            std::make_move_iterator(src.parsed_rules.end()));
    dst.parsed_declarations.insert(dst.parsed_declarations.end(),
                                   std::make_move_iterator(src.parsed_declarations.begin()),
                                   std::make_move_iterator(src.parsed_declarations.end()));
    dst.parsed_enums.insert(dst.parsed_enums.end(),
                            std::make_move_iterator(src.parsed_enums.begin()),
                            std::make_move_iterator(src.parsed_enums.end()));
    dst.schema_imports.insert(dst.schema_imports.end(),
                              std::make_move_iterator(src.schema_imports.begin()),
                              std::make_move_iterator(src.schema_imports.end()));
    dst.parsed_queries.insert(dst.parsed_queries.end(),
                              std::make_move_iterator(src.parsed_queries.begin()),
                              std::make_move_iterator(src.parsed_queries.end()));

}

std::vector<detail::RflSource> resolve_virtual_import(
    std::map<std::string, std::string> const& files, std::string const& root_dir,
    std::string_view relative, bool wildcard) {
    for (auto const& base : {root_dir, std::string{}}) {
        std::string key;
        if (!normalize_virtual_path(join_logical_dir(base, std::string(relative)), key)) continue;
        if (!wildcard) {
            auto found = files.find(key);
            if (found != files.end()) return {{found->first, found->first, found->second}};
            continue;
        }

        std::vector<detail::RflSource> matched;
        key += '/';
        for (auto it = files.lower_bound(key); it != files.end() && it->first.starts_with(key); ++it) {
            std::string_view child = std::string_view(it->first).substr(key.size());
            if (child.find('/') == std::string_view::npos && child.ends_with(".rfl")) {
                matched.push_back({it->first, it->first, it->second});
            }
        }
        if (!matched.empty()) return matched;
    }
    return {};
}

void validate_constraint_tree(ConstraintNode* node,
                              SourcePosition const& pos,
                              std::string const& fallback_source,
                              std::vector<StructuredError>& errors) {
    if (!node) {
        return;
    }

    auto const& file_name = pos.source.empty() ? fallback_source : pos.source;
    auto const& c = node->constraint;

    if ((c.op == CompareOp::Matches || c.op == CompareOp::NotMatches) &&
        c.right_literal.has_value()) {
        if (auto const* pattern = std::get_if<std::string>(&*c.right_literal)) {
            try {
                std::regex compiled(*pattern);
                (void)compiled;
            } catch (std::regex_error const& err) {
                errors.push_back({.file_name = file_name,
                                  .line = pos.line,
                                  .column = pos.column,
                                  .message = "Invalid regular expression '" + *pattern +
                                             "': " + err.what()});
            }
        }
    }

    for (auto const& child : node->children) {
        validate_constraint_tree(child.get(), pos, fallback_source, errors);
    }
}

void validate_pattern_lowering(ParsedPattern& pattern,
                               std::string const& fallback_source,
                               std::vector<StructuredError>& errors) {
    validate_constraint_tree(pattern.constraint_root.get(), pattern.pos, fallback_source, errors);

    if (auto* accumulate = std::get_if<ParsedAccumulate>(&pattern.source)) {
        if (accumulate->source_pattern) {
            validate_pattern_lowering(*accumulate->source_pattern, fallback_source, errors);
        }
    }

    for (auto& nested : pattern.nested_patterns) {
        validate_pattern_lowering(nested, fallback_source, errors);
    }
    if (pattern.forall_info) {
        for (auto& nested : pattern.forall_info->patterns) {
            validate_pattern_lowering(nested, fallback_source, errors);
        }
    }
}

void validate_state_lowering(parser_state& state,
                             std::string const& fallback_source,
                             std::vector<StructuredError>& errors) {
    for (auto& rule : state.parsed_rules) {
        for (auto& group : rule.condition_groups) {
            for (auto& pattern : group) {
                validate_pattern_lowering(pattern, fallback_source, errors);
            }
        }
    }
    for (auto& query : state.parsed_queries) {
        for (auto& pattern : query.patterns) {
            validate_pattern_lowering(pattern, fallback_source, errors);
        }
    }
}

char const* field_type_name(FieldType type) {
    switch (type) {
        case FT_String:   return "String";
        case FT_Int:      return "int";
        case FT_Long:     return "long";
        case FT_Double:   return "double";
        case FT_Float:    return "float";
        case FT_Number:   return "Number";
        case FT_Boolean:  return "boolean";
        case FT_List:     return "List";
        case FT_Object:   return "Object";
        case FT_Set:      return "Set";
        case FT_Map:      return "Map";
        case FT_Uuid:     return "UUID";
        case FT_UInt64:   return "uint64";
        case FT_Bytes:    return "bytes";
        case FT_Enum:     return "enum";
        case FT_DateTime: return "datetime";
        case FT_Date:     return "date";
        case FT_Time:     return "time";
        case FT_Duration: return "duration";
        case FT_Decimal:  return "decimal";
        case FT_BigInt:   return "bigint";
        case FT_Money:    return "money";
        case FT_Unknown:  return "Unknown";
    }
    return "Unknown";
}

std::string format_parameterized_type(FieldType type, std::vector<TypeParameter> const& arguments) {
    std::string out = field_type_name(type);
    if (!arguments.empty()) {
        out.push_back('<');
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i > 0) {
                out.append(", ");
            }
            auto const& argument = arguments[i];
            if (argument.custom_type.empty()) {
                out.append(format_parameterized_type(argument.base_type, argument.arguments));
            } else {
                out.append(argument.custom_type);
            }
        }
        out.push_back('>');
    }
    return out;
}

std::string format_field_type(ParsedField const& field) {
    if ((field.type == FT_Object || field.type == FT_Enum) && field.type_params.size() == 1 &&
        !field.type_params.front().custom_type.empty()) {
        return field.type_params.front().custom_type;
    }
    return format_parameterized_type(field.type, field.type_params);
}

void append_json_string(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (ch < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

void append_json_bool(std::string& out, bool value) {
    out.append(value ? "true" : "false");
}

} // namespace

void detail::RflWorkspace::load(std::string_view contents, std::string const& name,
                                std::string const& identity, bool primary) {
    if (!errors_.empty()) return;
    auto [entry, added] = sources_.try_emplace(identity, true);
    if (!added) {
        if (entry->second) errors_.push_back({.file_name = name, .message = "Cyclic RFL import"});
        return;
    }
    struct SourceScope {
        bool& loading;
        ~SourceScope() { loading = false; }
    } scope{entry->second};

    if (contents.find('\0') != std::string_view::npos) {
        errors_.push_back({.file_name = name, .message = "RFL source contains an embedded NUL byte."});
        return;
    }
    if (is_whitespace_only(contents)) return;

    auto local = rfl_parse_lemon(contents, name, errors_);
    if (!errors_.empty()) return;

    auto imports = std::move(local.parsed_imports);
    if (primary) {
        state.package_name = local.package_name;
        state.parsed_imports = imports;
    }
    merge_parser_state(state, std::move(local));

    for (auto const& import : imports) {
        bool const wildcard = import.ends_with(".*");
        auto relative = wildcard ? import.substr(0, import.size() - 2) : import;
        std::replace(relative.begin(), relative.end(), '.', '/');
        if (!wildcard) relative += ".rfl";
        auto sources = resolve_(relative, wildcard);
        if (sources.empty()) {
            errors_.push_back({.file_name = name, .message = "Could not resolve import: " + import});
            return;
        }
        for (auto const& file : sources) {
            load(file.contents, file.name, file.identity, false);
            if (!errors_.empty()) return;
        }
    }
}

bool detail::analyze_rfl_workspace(parser_state& state, std::string const& source,
                                   std::vector<StructuredError>& errors) {
    if (!validate_schema_internal_type_names(state, errors, source)) return false;

    AstTransformer transformer(state);
    transformer.transform();
    SemanticAnalyzer analyzer(state, source);
    if (!analyzer.build_and_analyze_declarations() || !analyzer.analyze_rules_and_queries()) {
        auto const& semantic_errors = analyzer.get_errors();
        errors.insert(errors.end(), semantic_errors.begin(), semantic_errors.end());
        return false;
    }

    validate_state_lowering(state, source, errors);
    return errors.empty();
}

std::optional<std::string> detail::generate_decision_table_rfl(
    std::string_view csv, std::string const& source, std::vector<StructuredError>& errors) {
    if (csv.find('\0') != std::string_view::npos) {
        errors.push_back({.file_name = source,
                          .message = "Decision table CSV contains an embedded NUL byte."});
        return std::nullopt;
    }
    ParsingResult result;
    auto table = DecisionTableParser::parse_string(std::string(csv), source, result);
    if (!result.success || !result.errors.empty()) {
        errors = std::move(result.errors);
        return std::nullopt;
    }
    try {
        return DecisionTableConverter(table).generate_drl();
    } catch (std::invalid_argument const& error) {
        errors.push_back({.file_name = source, .message = error.what()});
        return std::nullopt;
    }
}

FrontendCompileResult compile_rfl_frontend(std::string_view source,
                                           std::string const& source_name,
                                           VirtualWorkspace const& workspace,
                                           std::shared_ptr<ScriptCatalog const> scripts) {
    FrontendCompileResult result;
    std::string const effective_source = source_name.empty() ? "<input>" : source_name;
    std::map<std::string, std::string> files;
    for (auto const& [raw, content] : workspace.rfl_files) {
        std::string key;
        if (!normalize_virtual_path(raw, key)) {
            result.errors.push_back({.file_name = raw, .message = "Invalid virtual RFL path: '" + raw + "'."});
            return result;
        }
        if (!files.emplace(std::move(key), content).second) {
            result.errors.push_back({.file_name = raw, .message = "Duplicate virtual RFL path"});
            return result;
        }
    }

    auto root_dir = logical_parent_dir(effective_source);
    detail::RflWorkspace compiler(result.errors, [&](std::string_view relative, bool wildcard) {
        return resolve_virtual_import(files, root_dir, relative, wildcard);
    });
    std::string identity;
    if (!normalize_virtual_path(effective_source, identity)) identity = effective_source;
    compiler.load(source, effective_source, identity, true);
    if (!result.errors.empty()) return result;

    compiler.state.script_catalog = std::move(scripts);
    result.package_name = compiler.state.package_name;
    if (!import_databind_schemas_from_memory(compiler.state, workspace.schemas, result.errors, effective_source)
        || !detail::analyze_rfl_workspace(compiler.state, effective_source, result.errors)) {
        return result;
    }
    result.state = std::move(compiler.state);
    result.ok = true;
    return result;
}

FrontendCompileResult compile_decision_table_frontend(std::string_view csv_source,
                                                      std::string const& source_name,
                                                      VirtualWorkspace const& workspace,
                                                      std::shared_ptr<ScriptCatalog const> scripts) {
    FrontendCompileResult result;
    auto const effective_source = source_name.empty() ? std::string("<decision_table.csv>") : source_name;
    auto generated = detail::generate_decision_table_rfl(csv_source, effective_source, result.errors);
    if (!generated) return result;
    result = compile_rfl_frontend(*generated, effective_source, workspace, std::move(scripts));
    result.generated_rfl = std::move(*generated);
    return result;
}

std::vector<FrontendToken> tokenize_rfl_frontend(std::string_view source,
                                                 std::string const& source_name) {
    std::vector<FrontendToken> tokens;
    std::string const effective_source = source_name.empty() ? "<input>" : source_name;

    RflLexer lexer(source, effective_source);
    for (;;) {
        RflToken tok = lexer.next_token();
        if (tok.type == TokenType::TK_EOF) {
            break;
        }
        tokens.push_back(FrontendToken{
            .kind = token_type_name(tok.type),
            .text = std::string(tok.text),
            .line = tok.line,
            .column = tok.column,
        });
    }
    return tokens;
}

std::string serialize_frontend_result_json(FrontendCompileResult const& result) {
    std::string out;
    out.reserve(512);
    out.append("{\"ok\":");
    append_json_bool(out, result.ok);

    out.append(",\"package\":");
    append_json_string(out, result.package_name);

    out.append(",\"errors\":[");
    for (std::size_t i = 0; i < result.errors.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& err = result.errors[i];
        out.append("{\"file\":");
        append_json_string(out, err.file_name);
        out.append(",\"line\":");
        out.append(std::to_string(err.line));
        out.append(",\"column\":");
        out.append(std::to_string(err.column));
        out.append(",\"message\":");
        append_json_string(out, err.message);
        out.push_back('}');
    }
    out.push_back(']');

    out.append(",\"declarations\":[");
    for (std::size_t i = 0; i < result.state.parsed_declarations.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& decl = result.state.parsed_declarations[i];
        auto const schema_it = decl.annotations.find("schema_source");
        out.append("{\"name\":");
        append_json_string(out, decl.type_name);
        out.append(",\"package\":");
        append_json_string(out, decl.source_package);
        out.append(",\"from_schema\":");
        append_json_bool(out, schema_it != decl.annotations.end());
        if (schema_it != decl.annotations.end()) {
            out.append(",\"schema_source\":");
            append_json_string(out, schema_it->second);
        }
        out.append(",\"fields\":[");
        for (std::size_t f = 0; f < decl.fields.size(); ++f) {
            if (f > 0) {
                out.push_back(',');
            }
            out.append("{\"name\":");
            append_json_string(out, decl.fields[f].name);
            out.append(",\"type\":");
            append_json_string(out, format_field_type(decl.fields[f]));
            out.push_back('}');
        }
        out.append("]}");
    }
    out.push_back(']');

    out.append(",\"enums\":[");
    for (std::size_t i = 0; i < result.state.parsed_enums.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& en = result.state.parsed_enums[i];
        auto const schema_it = en.annotations.find("schema_source");
        out.append("{\"name\":");
        append_json_string(out, en.enum_name);
        out.append(",\"underlying_type\":");
        append_json_string(out, en.underlying_type);
        out.append(",\"from_schema\":");
        append_json_bool(out, schema_it != en.annotations.end());
        out.append(",\"values\":[");
        for (std::size_t v = 0; v < en.values.size(); ++v) {
            if (v > 0) {
                out.push_back(',');
            }
            append_json_string(out, en.values[v].name);
        }
        out.append("]}");
    }
    out.push_back(']');

    out.append(",\"rules\":[");
    for (std::size_t i = 0; i < result.state.parsed_rules.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& rule = result.state.parsed_rules[i];
        out.append("{\"name\":");
        append_json_string(out, rule.name);
        out.append(",\"line\":");
        out.append(std::to_string(rule.pos.line));
        out.append(",\"salience\":");
        out.append(std::to_string(rule.salience));
        out.append(",\"enabled\":");
        append_json_bool(out, rule.enabled);
        out.append(",\"no_loop\":");
        append_json_bool(out, rule.no_loop);
        out.append(",\"lock_on_active\":");
        append_json_bool(out, rule.lock_on_active);
        out.append(",\"agenda_group\":");
        if (rule.agenda_group.has_value()) {
            append_json_string(out, *rule.agenda_group);
        } else {
            out.append("null");
        }
        out.push_back('}');
    }
    out.push_back(']');

    out.append(",\"queries\":[");
    for (std::size_t i = 0; i < result.state.parsed_queries.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& q = result.state.parsed_queries[i];
        out.append("{\"name\":");
        append_json_string(out, q.name);
        out.append(",\"line\":");
        out.append(std::to_string(q.pos.line));
        out.append(",\"parameter_count\":");
        out.append(std::to_string(q.parameters.size()));
        auto append_columns = [&](std::string_view key, std::vector<ParsedQueryField> const& fields) {
            out.append(",\"");
            out.append(key);
            out.append("\":[");
            bool first = true;
            for (auto const& field : fields) {
                if (!std::exchange(first, false)) out.push_back(',');
                out.append("{\"name\":");
                append_json_string(out, field.name);
                out.append(",\"type\":");
                append_json_string(out, field.type.custom_type.empty()
                    ? format_parameterized_type(field.type.base_type, field.type.arguments)
                    : field.type.custom_type);
                out.push_back('}');
            }
            out.push_back(']');
        };
        append_columns("parameters", q.parameters);
        append_columns("returns", q.returns);
        out.push_back('}');
    }
    out.push_back(']');

    out.append(",\"generated_rfl\":");
    append_json_string(out, result.generated_rfl);
    out.push_back('}');
    return out;
}

std::string serialize_tokens_json(std::vector<FrontendToken> const& tokens) {
    std::string out;
    out.reserve(64 + tokens.size() * 48);
    out.append("{\"tokens\":[");
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& tok = tokens[i];
        out.append("{\"kind\":");
        append_json_string(out, tok.kind);
        out.append(",\"text\":");
        append_json_string(out, tok.text);
        out.append(",\"line\":");
        out.append(std::to_string(tok.line));
        out.append(",\"column\":");
        out.append(std::to_string(tok.column));
        out.push_back('}');
    }
    out.append("]}");
    return out;
}

} // namespace rulesforge
