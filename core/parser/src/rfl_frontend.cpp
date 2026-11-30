#include "rfl_frontend.hpp"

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
#include <set>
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
    dst.parsed_globals.insert(dst.parsed_globals.end(),
                              std::make_move_iterator(src.parsed_globals.begin()),
                              std::make_move_iterator(src.parsed_globals.end()));
}

struct VirtualImportContext {
    parser_state state;
    std::vector<StructuredError>& errors;
    std::map<std::string, std::string> normalized_rfl_files;
    std::set<std::string> visited_files;
    std::string root_parent_dir;
};

void parse_and_resolve_virtual_rfl(std::string_view source,
                                   std::string const& source_name,
                                   bool is_root,
                                   VirtualImportContext& ctx) {
    if (source.find('\0') != std::string_view::npos) {
        ctx.errors.push_back({.file_name = source_name,
                              .message = "RFL source contains an embedded NUL byte."});
        return;
    }

    if (is_whitespace_only(source)) {
        return;
    }

    std::vector<StructuredError> local_errors;
    parser_state local_state = rfl_parse_lemon(source, source_name, local_errors);
    if (!local_errors.empty()) {
        ctx.errors.insert(ctx.errors.end(),
                          std::make_move_iterator(local_errors.begin()),
                          std::make_move_iterator(local_errors.end()));
        return;
    }

    for (auto& schema_import : local_state.schema_imports) {
        if (schema_import.source_name.empty()) {
            schema_import.source_name = source_name;
        }
    }

    std::vector<std::string> imports = local_state.parsed_imports;
    if (is_root) {
        ctx.state.package_name = local_state.package_name;
        ctx.state.parsed_imports = local_state.parsed_imports;
    }
    merge_parser_state(ctx.state, std::move(local_state));

    for (auto const& import_str : imports) {
        if (!ctx.errors.empty()) {
            return;
        }

        bool is_wildcard = false;
        std::string path_to_find = import_str;
        if (import_str.ends_with(".*")) {
            is_wildcard = true;
            path_to_find = import_str.substr(0, import_str.size() - 2);
        }

        std::string relative_path = path_to_find;
        for (char& c : relative_path) {
            if (c == '.') {
                c = '/';
            }
        }

        std::vector<std::string> base_dirs;
        if (!ctx.root_parent_dir.empty()) {
            base_dirs.push_back(ctx.root_parent_dir);
        }
        base_dirs.emplace_back();

        bool found = false;
        for (auto const& base_dir : base_dirs) {
            if (is_wildcard) {
                std::string dir_key;
                if (!normalize_virtual_path(join_logical_dir(base_dir, relative_path), dir_key)) {
                    continue;
                }
                std::string const prefix = dir_key + "/";
                std::vector<std::string> matched_paths;
                for (auto const& [path, content] : ctx.normalized_rfl_files) {
                    (void)content;
                    if (!path.starts_with(prefix)) {
                        continue;
                    }
                    std::string_view remainder(path.data() + prefix.size(),
                                               path.size() - prefix.size());
                    if (remainder.find('/') != std::string_view::npos) {
                        continue;
                    }
                    if (remainder.ends_with(".rfl")) {
                        matched_paths.push_back(path);
                    }
                }
                if (!matched_paths.empty()) {
                    found = true;
                    for (auto const& matched : matched_paths) {
                        if (!ctx.visited_files.insert(matched).second) {
                            continue;
                        }
                        auto const it = ctx.normalized_rfl_files.find(matched);
                        parse_and_resolve_virtual_rfl(it->second, matched, false, ctx);
                        if (!ctx.errors.empty()) {
                            return;
                        }
                    }
                    break;
                }
            } else {
                std::string file_key;
                if (!normalize_virtual_path(join_logical_dir(base_dir, relative_path + ".rfl"),
                                            file_key)) {
                    continue;
                }
                auto const it = ctx.normalized_rfl_files.find(file_key);
                if (it != ctx.normalized_rfl_files.end()) {
                    found = true;
                    if (ctx.visited_files.insert(file_key).second) {
                        parse_and_resolve_virtual_rfl(it->second, file_key, false, ctx);
                    }
                    break;
                }
            }
        }

        if (!found) {
            ctx.errors.push_back({.file_name = source_name,
                                  .message = "Could not resolve import: " + import_str});
            return;
        }
    }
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

    if (c.right_arith_expr.has_value() && !c.right_arith_expr->empty()) {
        std::string expr_error;
        node->constraint.right_arith_program =
            ExpressionDescriptor::compile(*c.right_arith_expr, &expr_error);
        if (!node->constraint.right_arith_program) {
            errors.push_back({.file_name = file_name,
                              .line = pos.line,
                              .column = pos.column,
                              .message = "Invalid scalar constraint expression '" +
                                         *c.right_arith_expr + "': " + expr_error});
        }
    }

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
        if (accumulate->uses_runtime_value_expression) {
            std::string expr_error;
            accumulate->value_program =
                ExpressionDescriptor::compile(accumulate->field, &expr_error);
            if (!accumulate->value_program) {
                auto const& file_name =
                    pattern.pos.source.empty() ? fallback_source : pattern.pos.source;
                errors.push_back({.file_name = file_name,
                                  .line = pattern.pos.line,
                                  .column = pattern.pos.column,
                                  .message = "Invalid accumulate expression '" +
                                             accumulate->field + "': " + expr_error});
            }
        }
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

std::string format_type_param(TypeParameter const& param) {
    if (!param.custom_type.empty()) {
        return param.custom_type;
    }
    std::string name = field_type_name(param.base_type);
    if (param.nested) {
        name.push_back('<');
        name.append(format_type_param(*param.nested));
        name.push_back('>');
    }
    return name;
}

std::string format_field_type(ParsedField const& field) {
    if (field.type == FT_Object && field.type_params.size() == 1 &&
        !field.type_params[0].custom_type.empty()) {
        return field.type_params[0].custom_type;
    }
    if (field.type == FT_Enum && field.type_params.size() == 1 &&
        !field.type_params[0].custom_type.empty()) {
        return field.type_params[0].custom_type;
    }
    std::string out = field_type_name(field.type);
    if (!field.type_params.empty()) {
        out.push_back('<');
        for (std::size_t i = 0; i < field.type_params.size(); ++i) {
            if (i > 0) {
                out.append(", ");
            }
            out.append(format_type_param(field.type_params[i]));
        }
        out.push_back('>');
    }
    return out;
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

FrontendCompileResult compile_rfl_frontend(std::string_view source,
                                           std::string const& source_name,
                                           VirtualWorkspace const& workspace) {
    FrontendCompileResult result;
    std::string const effective_source = source_name.empty() ? "<input>" : source_name;

    if (source.find('\0') != std::string_view::npos) {
        result.errors.push_back({.file_name = effective_source,
                                 .message = "RFL source contains an embedded NUL byte."});
        return result;
    }

    if (is_whitespace_only(source)) {
        result.ok = true;
        return result;
    }

    VirtualImportContext import_ctx{
        .state = {},
        .errors = result.errors,
        .normalized_rfl_files = {},
        .visited_files = {},
        .root_parent_dir = logical_parent_dir(effective_source),
    };

    for (auto const& [raw_path, content] : workspace.rfl_files) {
        std::string norm;
        if (!normalize_virtual_path(raw_path, norm)) {
            result.errors.push_back({.file_name = raw_path,
                                     .message = "Invalid virtual RFL path: '" + raw_path + "'."});
            return result;
        }
        import_ctx.normalized_rfl_files[norm] = content;
    }

    std::string normalized_root;
    if (normalize_virtual_path(effective_source, normalized_root)) {
        import_ctx.visited_files.insert(normalized_root);
    }

    parse_and_resolve_virtual_rfl(source, effective_source, true, import_ctx);
    if (!result.errors.empty()) {
        return result;
    }

    parser_state state = std::move(import_ctx.state);
    result.package_name = state.package_name;

    if (!import_databind_schemas_from_memory(state, workspace.schemas, result.errors,
                                             effective_source)) {
        return result;
    }
    if (!validate_schema_internal_type_names(state, result.errors, effective_source)) {
        return result;
    }

    AstTransformer transformer(state);
    transformer.transform();

    SemanticAnalyzer analyzer(state, effective_source);
    if (!analyzer.build_and_analyze_declarations() || !analyzer.analyze_rules_and_queries()) {
        auto const& sem_errors = analyzer.get_errors();
        result.errors.insert(result.errors.end(), sem_errors.begin(), sem_errors.end());
        return result;
    }

    validate_state_lowering(state, effective_source, result.errors);
    if (!result.errors.empty()) {
        return result;
    }

    result.state = std::move(state);
    result.ok = true;
    return result;
}

FrontendCompileResult compile_decision_table_frontend(std::string_view csv_source,
                                                      std::string const& source_name,
                                                      VirtualWorkspace const& workspace) {
    FrontendCompileResult result;
    std::string const effective_source =
        source_name.empty() ? "<decision_table.csv>" : source_name;

    if (csv_source.find('\0') != std::string_view::npos) {
        result.errors.push_back({.file_name = effective_source,
                                 .message = "Decision table CSV contains an embedded NUL byte."});
        return result;
    }

    ParsingResult parse_result;
    DecisionTable table =
        DecisionTableParser::parse_string(std::string(csv_source), effective_source, parse_result);
    if (!parse_result.success || !parse_result.errors.empty()) {
        result.errors = std::move(parse_result.errors);
        return result;
    }

    std::string generated;
    try {
        DecisionTableConverter converter(table);
        generated = converter.generate_drl();
    } catch (std::invalid_argument const& error) {
        result.errors.push_back({.file_name = effective_source, .message = error.what()});
        return result;
    }

    result = compile_rfl_frontend(generated, effective_source, workspace);
    result.generated_rfl = std::move(generated);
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
        if (tok.type == TokenType::TK_THEN) {
            lexer.enter_rhs_mode();
        }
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
            append_json_string(out, en.values[v]);
        }
        out.append("]}");
    }
    out.push_back(']');

    out.append(",\"globals\":[");
    for (std::size_t i = 0; i < result.state.parsed_globals.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        auto const& g = result.state.parsed_globals[i];
        out.append("{\"type\":");
        append_json_string(out, g.type);
        out.append(",\"name\":");
        append_json_string(out, g.name);
        out.push_back('}');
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
        out.append(std::to_string(q.parameter_count));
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
