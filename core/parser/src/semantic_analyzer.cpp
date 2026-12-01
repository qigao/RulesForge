#include <algorithm>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_set>
#include <variant>

#include "semantic_analyzer.hpp"

#include "expression_descriptor.hpp"
#include "rhs_parser.hpp"
#include "script/script_catalog.hpp"
#include "diagnostics/logging_control.hpp"

using namespace rulesforge;

namespace
{
int calculate_levenshtein_distance(std::string const& s1, std::string const& s2)
{
  logd("Calculating Levenshtein distance between '{}' and '{}'", s1, s2);
  size_t const n = s1.length();
  size_t const m = s2.length();
  std::vector<int> p(m + 1);
  std::vector<int> d(m + 1);
  for (size_t i = 0; i <= m; i++) {
    p[i] = static_cast<int>(i);
  }
  for (size_t j = 1; j <= n; j++) {
    d[0] = static_cast<int>(j);
    for (size_t i = 1; i <= m; i++) {
      int const cost = (s1[j - 1] == s2[i - 1]) ? 0 : 1;
      d[i] = std::min({p[i] + 1, d[i - 1] + 1, p[i - 1] + cost});
    }
    std::swap(p, d);
  }
  return p[m];
}

bool pattern_adds_fact_to_token(ParsedPattern const& pattern)
{
  return (pattern.type == PatternType::STANDARD
          && (std::holds_alternative<std::monostate>(pattern.source)
              || std::holds_alternative<std::string>(pattern.source)))
         || std::holds_alternative<ParsedAccumulate>(pattern.source)
         || std::holds_alternative<ParsedUnnest>(pattern.source);
}

ParsedQuery const* find_query_by_name(std::vector<ParsedQuery> const& queries,
                                      std::string const& name)
{
  auto it = std::find_if(
      queries.begin(),
      queries.end(),
      [&](ParsedQuery const& query) { return query.name == name; });
  return it == queries.end() ? nullptr : &*it;
}

bool is_accumulate_expression_text(std::string const& text)
{
  return text.find_first_of("+-*/(") != std::string::npos;
}

std::string short_type_name(std::string const& type_name)
{
  auto const dot_pos = type_name.find_last_of('.');
  return dot_pos == std::string::npos ? type_name : type_name.substr(dot_pos + 1);
}
}  // anonymous namespace

void analyze_constraint_node_recursive(ConstraintNode* node,
                                       ParsedPattern const& pattern,
                                       int depth,
                                       SymbolTable const& existing_symbols,
                                       SymbolTable& new_symbols,
                                       SemanticAnalyzer& analyzer,
                                       ParsedRule const& rule)
{
  if (!node) {
    return;
  }
  logd(
      "Analyzing constraint node type {} for pattern '{}' in rule '{}' at "
      "depth {}",
      ENUM_NAME(node->type),
      pattern.binding,
      rule.name,
      depth);

  // Get context from the pattern object directly
  SourcePosition const& pos = pattern.pos;
  std::string const& fact_type = pattern.fact_type;
  std::string const& fact_binding = pattern.binding;

  if (node->type == NodeType::LEAF) {
    auto& constraint = node->constraint;
    if (constraint.field_binding) {
      if (existing_symbols.count(*constraint.field_binding)
          || new_symbols.count(*constraint.field_binding))
      {
        analyzer.add_error(pos,
                           "In rule '" + rule.name
                               + "', duplicate inline binding '"
                               + *constraint.field_binding + "' is declared.");
      } else {
        logd("  -> Found new inline binding: '{}' for field '{}'",
                  *constraint.field_binding,
                  constraint.left_field);
        // This is the critical fix: use the provided pattern and depth
        new_symbols[*constraint.field_binding] = SymbolInfo {
            &pattern, depth, {{fact_binding, constraint.left_field}}};
      }
    }
    if (!fact_type.empty() && !constraint.left_field.empty()
        && constraint.left_field != "this")
    {
      if (analyzer.get_type_schemas().count(fact_type)) {
        auto const& fields = analyzer.get_type_schemas().at(fact_type);
        bool field_exists = fields.count(constraint.left_field) != 0;
        if (!field_exists) {
          auto const dot_pos = constraint.left_field.find('.');
          field_exists = dot_pos != std::string::npos
              && fields.count(constraint.left_field.substr(0, dot_pos)) != 0;
        }
        if (!field_exists) {
          analyzer.add_error(pos,
                             "In rule '" + rule.name + "', constraint field '"
                                 + constraint.left_field
                                 + "' not found on fact type '" + fact_type
                                 + "'.");
        }
      }
    }
    if (constraint.right_bound_field) {
      auto const& binding_name = constraint.right_bound_field->first;
      auto it = existing_symbols.find(binding_name);
      if (it == existing_symbols.end()) {
        it = new_symbols.find(binding_name);
        if (it == new_symbols.end()) {
          analyzer.add_error(pos,
                             "In rule '" + rule.name
                                 + "', constraint uses undeclared binding '"
                                 + binding_name + "'.");
        } else {
          // Handle symbols found in new_symbols
          SymbolInfo const& info = it->second;
          if (info.source_field_of_binding) {
            logd(
                "  -> Rewriting bound field from alias '{}' to source '{}.{}'",
                binding_name,
                info.source_field_of_binding->first,
                info.source_field_of_binding->second);
            constraint.right_bound_field = *info.source_field_of_binding;
          }
        }
      } else {
        // Handle symbols found in existing_symbols
        SymbolInfo const& info = it->second;
        if (info.source_field_of_binding) {
          logd(
              "  -> Rewriting bound field from alias '{}' to source '{}.{}'",
              binding_name,
              info.source_field_of_binding->first,
              info.source_field_of_binding->second);
          constraint.right_bound_field = *info.source_field_of_binding;
        }
      }
    } else if (constraint.right_literal
               && std::holds_alternative<std::string>(
                   *constraint.right_literal))
    {
      // This handles cases where a binding was parsed as a literal string,
      // e.g., "field == $p"
      auto const& potential_binding =
          std::get<std::string>(*constraint.right_literal);
      if (potential_binding.rfind('$', 0) == 0) {
        auto it = existing_symbols.find(potential_binding);
        bool found_in_existing = (it != existing_symbols.end());

        if (!found_in_existing) {
          it = new_symbols.find(potential_binding);
        }

        if (found_in_existing || it != new_symbols.end()) {
          constraint.right_bound_field = {{potential_binding, "this"}};
          constraint.right_literal = std::nullopt;

          // Now that we've converted it, run the alias-check logic again.
          SymbolInfo const& info = it->second;
          if (info.source_field_of_binding) {
            constraint.right_bound_field = *info.source_field_of_binding;
          }
        } else {
           analyzer.add_error(pos,
                             "In rule '" + rule.name
                                 + "', constraint uses undeclared binding '"
                                 + potential_binding + "'.");
        }
      }
    }

    // LHS arithmetic constraints are lowered by the runtime evaluator; semantic analysis
    // preserves the source expression and lets backend lowering decide support.
    if (constraint.right_arith_expr.has_value() && !constraint.right_arith_expr->empty()) {
      logd("  -> Preserved runtime constraint expression: {}", *constraint.right_arith_expr);
    }
  } else {
    for (auto const& child : node->children) {
      analyze_constraint_node_recursive(child.get(),
                                        pattern,
                                        depth,
                                        existing_symbols,
                                        new_symbols,
                                        analyzer,
                                        rule);
    }
  }
}

SemanticAnalyzer::SemanticAnalyzer(parser_state& st,
                                   std::string const& source_name)
    : state_(st)
    , source_name_(source_name)
{
}

void SemanticAnalyzer::build_schema()
{
  logd("Building schema from {} declarations. Current package: '{}'",
            state_.parsed_declarations.size(),
            state_.package_name);
  type_schemas_.clear();

  // Add built-in Number type schema for accumulate results
  // Number supports intValue, doubleValue, longValue, floatValue accessors
  type_schemas_["Number"] = {"intValue", "doubleValue", "longValue", "floatValue", "value"};

  std::unordered_set<std::string> enum_type_names;
  enum_type_names.reserve(state_.parsed_enums.size() * 2);
  for (auto const& enum_decl : state_.parsed_enums) {
    enum_type_names.insert(enum_decl.enum_name);
    enum_type_names.insert(short_type_name(enum_decl.enum_name));
    if (!enum_decl.source_package.empty()
        && enum_decl.enum_name.find('.') == std::string::npos)
    {
      enum_type_names.insert(enum_decl.source_package + "." + enum_decl.enum_name);
    }
  }

  for (auto& decl : state_.parsed_declarations) {
    std::set<std::string> fields;
    for (auto& field : decl.fields) {
      if (field.type == FT_Object && field.type_params.size() == 1) {
        auto const& custom_type = field.type_params.front().custom_type;
        if (enum_type_names.count(custom_type) != 0
            || enum_type_names.count(short_type_name(custom_type)) != 0)
        {
          field.type = FT_String;
          field.type_params.clear();
        }
      }
      fields.insert(field.name);
    }

    if (!decl.source_package.empty()
        && decl.type_name.find('.') == std::string::npos)
    {
      decl.type_name = decl.source_package + "." + decl.type_name;
    }

    logd("  -> Schema for '{}': {} fields", decl.type_name, fields.size());
    type_schemas_[decl.type_name] = std::move(fields);
  }

  // Register enum types (enums have no fields, just symbolic values)
  for (auto& enum_decl : state_.parsed_enums) {
    if (!enum_decl.source_package.empty()
        && enum_decl.enum_name.find('.') == std::string::npos)
    {
      enum_decl.enum_name = enum_decl.source_package + "." + enum_decl.enum_name;
    }
    logd("  -> Enum '{}': {} values", enum_decl.enum_name, enum_decl.values.size());
    type_schemas_[enum_decl.enum_name] = {};  // Empty field set for enums
  }
}

std::optional<std::string> SemanticAnalyzer::resolve_type(
    std::string const& type_name,
    std::string const& package_ctx,
    std::vector<std::string> const& imports_ctx)
{
  if (type_schemas_.count(type_name)) {
    return type_name;
  }

  // Built-in types that don't need declaration
  // Number is used for accumulate results (count, sum, etc.)
  if (type_name == "String" || type_name == "int" || type_name == "long"
      || type_name == "double" || type_name == "boolean"
      || type_name == "List" || type_name == "Number")
  {
    return type_name;
  }

  if (type_name.find('.') == std::string::npos) {
    // 1. Check against specific imports from the rule's file
    for (auto const& import_path : imports_ctx) {
      if (import_path.ends_with("." + type_name)) {
        // This is a direct import, like `import com.example.model.Customer;`
        // The import_path IS the FQN. We must check if it exists in our schema.
        if (type_schemas_.count(import_path)) {
          return import_path;
        }
      }
    }

    // 2. Check relative to the current rule's package
    if (!package_ctx.empty()) {
      std::string fqn = package_ctx + "." + type_name;
      if (type_schemas_.count(fqn)) {
        return fqn;
      }
    }

    // 3. Check against wildcard imports
    for (auto const& import_path : imports_ctx) {
      if (import_path.ends_with(".*")) {
        std::string base_path = import_path.substr(0, import_path.length() - 1);
        std::string full_name = base_path + type_name;
        if (type_schemas_.count(full_name)) {
          return full_name;  // Found via wildcard
        }
      }
    }
  }
  return std::nullopt;  // It was a FQN but not found in the schema
}

void SemanticAnalyzer::analyze_rule(ParsedRule& rule, std::unordered_set<std::string> const& rule_names)
{
  logd("Analyzing rule: {}", rule.name);
  if (rule.parent_rule_name) {
    if (rule_names.find(*rule.parent_rule_name) == rule_names.end()) {
      add_error(rule.pos,
                "Rule '" + rule.name + "' extends non-existent rule '"
                    + *rule.parent_rule_name + "'.");
    }
  }
  // Analyze each branch, then validate the already parsed action tree against
  // their common visible names. The action plan is resolved exactly once.
  std::unordered_set<std::string> common_bindings;
  bool first = true;
  for (auto& group : rule.condition_groups) {
    SymbolTable symbols;
    int depth = 0;
    analyze_pattern_list(group, symbols, depth, rule);
    if (first) {
      for (auto const& [name, info] : symbols) {
        if (!name.empty() && name.front() == '

void SemanticAnalyzer::analyze_query(ParsedQuery& query)
{
  logd("Analyzing query: {}", query.name);

  // First, resolve all type names within the query's patterns.
  // This is the missing piece.
  for (auto& pattern : query.patterns) {
    if (!pattern.fact_type.empty()) {
      if (auto resolved_type = resolve_type(
              pattern.fact_type, query.source_package, query.source_imports))
      {
        pattern.fact_type = *resolved_type;
      } else {
        add_error(pattern.pos,
                  "In query '" + query.name
                      + "', pattern uses undeclared or unresolvable fact type '"
                      + pattern.fact_type + "'.");
      }
    }
  }

  SymbolTable symbols;
  int depth = 0;
  ParsedRule dummy_context;
  dummy_context.name = "query \"" + query.name + "\"";
  dummy_context.pos = query.pos;
  analyze_pattern_list(query.patterns, symbols, depth, dummy_context);
}

void SemanticAnalyzer::analyze_pattern_list(
    std::vector<ParsedPattern>& patterns,
    SymbolTable& symbols,
    int& depth,
    ParsedRule const& rule)
{
  for (auto& pattern : patterns) {
    // A pattern adds a fact to the token if it's:
    // - A standard pattern with no source (monostate)
    // - A standard pattern with entry-point source (std::string)
    // - A pattern with accumulate source
    // - A pattern with unnest source
    bool adds_fact_to_token = pattern_adds_fact_to_token(pattern);

    if (adds_fact_to_token && !pattern.binding.empty()) {
      if (symbols.count(pattern.binding)) {
        add_error(pattern.pos,
                  "In rule '" + rule.name + "', duplicate binding '"
                      + pattern.binding + "' is declared.");
      } else {
        logd(
            "  -> Found new binding '{}' at depth {}", pattern.binding, depth);
        symbols[pattern.binding] = SymbolInfo {&pattern, depth, std::nullopt};
      }
    } else if (!pattern.binding.empty()
               && !std::holds_alternative<ParsedQueryCall>(pattern.source)) {
      add_error(pattern.pos,
                "In rule '" + rule.name
                    + "', pattern binding is only supported for fact-producing patterns.");
    }
    analyze_pattern(pattern, symbols, rule, pattern.pos, depth);
    if (auto const* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
      if (auto const* query = find_query_by_name(state_.parsed_queries, query_call->query_name)) {
        for (std::size_t index = static_cast<std::size_t>(query->parameter_count);
             index < query->patterns.size();
             ++index) {
          auto const& query_pattern = query->patterns[index];
          if (!pattern_adds_fact_to_token(query_pattern)
              || query_pattern.binding.empty())
          {
            continue;
          }
          if (symbols.count(query_pattern.binding)) {
            add_error(pattern.pos,
                      "In rule '" + rule.name + "', query call '"
                          + query_call->query_name
                          + "' projects duplicate binding '"
                          + query_pattern.binding + "'.");
            continue;
          }
          logd("  -> Query call '{}' projects binding '{}' at depth {}",
               query_call->query_name,
               query_pattern.binding,
               depth);
          symbols[query_pattern.binding] =
              SymbolInfo {&query_pattern, depth, std::nullopt};
          depth++;
        }
      }
    }
    if (adds_fact_to_token) {
      depth++;
    }
  }
}

void SemanticAnalyzer::analyze_pattern(ParsedPattern& pattern,
                                       SymbolTable& symbols,
                                       ParsedRule const& rule,
                                       SourcePosition const& pattern_pos,
                                       int depth)
{
  logd("Analyzing pattern in rule '{}': type={}, fact_type={}, binding={}",
            rule.name,
            ENUM_NAME(pattern.type),
            pattern.fact_type,
            pattern.binding);
  if (pattern.type == PatternType::NOT || pattern.type == PatternType::EXISTS) {
    SymbolTable nested_symbols = symbols;
    if (!pattern.nested_patterns.empty()) {
      int nested_depth = 0;
      logd("  -> Analyzing nested patterns for NOT/EXISTS");
      analyze_pattern_list(
          pattern.nested_patterns, nested_symbols, nested_depth, rule);
    }
    return;
  }

  if (!pattern.fact_type.empty()) {
    if (auto resolved_type_opt = resolve_type(
            pattern.fact_type, rule.source_package, rule.source_imports))
    {
      pattern.fact_type = *resolved_type_opt;
    } else {
      add_error(pattern_pos,
                "In rule '" + rule.name
                    + "', pattern uses undeclared or unresolvable fact type '"
                    + pattern.fact_type + "'.");
    }
  }

  std::visit(
      [&](auto&& arg)
      {
        using T = std::decay_t<decltype(arg)>;

        if constexpr (std::is_same_v<T, ParsedAccumulate>) {
          logd("  -> Analyzing 'accumulate' source pattern");
          if (!arg.source_pattern) {
            return;
          }

          // Resolve the source pattern's fact type
          if (!arg.source_pattern->fact_type.empty()) {
            if (auto resolved = resolve_type(arg.source_pattern->fact_type,
                                             rule.source_package,
                                             rule.source_imports)) {
              arg.source_pattern->fact_type = *resolved;
            }
          }

          SymbolTable source_symbols = symbols;
          if (!arg.source_pattern->binding.empty()) {
            source_symbols[arg.source_pattern->binding] =
                SymbolInfo {arg.source_pattern.get(), 0, std::nullopt};
          }

          SymbolTable source_new_symbols;
          if (arg.source_pattern->constraint_root) {
            analyze_constraint_node_recursive(
                arg.source_pattern->constraint_root.get(),
                *arg.source_pattern,
                0,
                source_symbols,
                source_new_symbols,
                *this,
                rule);
          }
          SymbolTable combined_source_scope = source_symbols;
          combined_source_scope.insert(source_new_symbols.begin(),
                                       source_new_symbols.end());

          if (arg.field.empty()) {
            return;
          }

          std::string field_to_accumulate;
          std::string type_to_check_against = arg.source_pattern->fact_type;
          bool is_accumulate_expr = is_accumulate_expression_text(arg.field);

          if (is_accumulate_expr) {
            // runtime evaluator owns expression support. Semantic analysis only checks
            // that referenced bindings exist and preserves unsupported shapes for
            // build-time lowering diagnostics.
            arg.uses_runtime_value_expression = true;
            std::regex binding_regex(R"(\$[a-zA-Z_][a-zA-Z0-9_]*)");
            std::sregex_iterator iter(arg.field.begin(), arg.field.end(), binding_regex);
            std::sregex_iterator end;

            bool all_bindings_valid = true;
            while (iter != end) {
              std::string binding_name = iter->str();
              auto it = combined_source_scope.find(binding_name);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate expression uses undeclared binding '"
                              + binding_name + "'.");
                all_bindings_valid = false;
              } else {
                auto const& symbol_info = it->second;
                if (symbol_info.source_field_of_binding) {
                  arg.inline_binding_to_field[binding_name] = symbol_info.source_field_of_binding->second;
                }
              }
              ++iter;
            }
            if (!all_bindings_valid) {
              return;
            }

            logd("    -> Preserved accumulate expression for runtime evaluation: {}", arg.field);

            field_to_accumulate = arg.field;
            type_to_check_against = arg.source_pattern->fact_type;

          } else {
            size_t dot_pos = arg.field.find('.');

            if (dot_pos != std::string::npos && arg.field[0] == '$') {
              std::string binding_name = arg.field.substr(0, dot_pos);
              field_to_accumulate = arg.field.substr(dot_pos + 1);
              auto it = combined_source_scope.find(binding_name);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate uses undeclared binding '"
                              + binding_name + "'.");
                return;
              }
              type_to_check_against = it->second.pattern->fact_type;

            } else if (arg.field[0] == '$') {
              auto it = combined_source_scope.find(arg.field);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate function uses undeclared binding '"
                              + arg.field + "'.");
                return;
              }

              auto const& symbol_info = it->second;
              if (symbol_info.source_field_of_binding) {
                field_to_accumulate = symbol_info.source_field_of_binding->second;
              } else {
                field_to_accumulate = "this";
              }
              type_to_check_against = arg.source_pattern->fact_type;

            } else {
              // Check if it's a numeric literal like "1" in count(1)
              // In this case, treat it as counting all matches (field = "this")
              bool is_numeric = !arg.field.empty() &&
                  std::all_of(arg.field.begin(), arg.field.end(), ::isdigit);
              if (is_numeric) {
                field_to_accumulate = "this";
              } else {
                field_to_accumulate = arg.field;
              }
              type_to_check_against = arg.source_pattern->fact_type;
            }
          }

          if (field_to_accumulate != "this" && !is_accumulate_expr) {
            auto schema_it = get_type_schemas().find(type_to_check_against);
            if (schema_it == get_type_schemas().end()
                || !schema_it->second.count(field_to_accumulate))
            {
              add_error(pattern_pos,
                        "In rule '" + rule.name + "', accumulate field '"
                            + field_to_accumulate + "' not found on type '"
                            + type_to_check_against + "'.");
            }
          }
          logd("    -> Accumulate field resolved to '{}'",
                    field_to_accumulate);
          arg.accumulate_field_name = field_to_accumulate;
        }

        if constexpr (std::is_same_v<T, ParsedQueryCall>) {
          if (!pattern.binding.empty()) {
            add_error(pattern_pos,
                      "In rule '" + rule.name
                          + "', query call row binding is not supported; use the query result pattern bindings.");
            return;
          }
          auto const* query = find_query_by_name(state_.parsed_queries, arg.query_name);
          if (query == nullptr) {
            add_error(pattern_pos,
                      "In rule '" + rule.name + "', query call references unknown query '"
                          + arg.query_name + "'.");
            return;
          }
          if (arg.arguments.size() != static_cast<std::size_t>(query->parameter_count)) {
            add_error(pattern_pos,
                      "In rule '" + rule.name + "', query call '" + arg.query_name
                          + "' expects " + std::to_string(query->parameter_count)
                          + " argument(s) but got " + std::to_string(arg.arguments.size()) + ".");
            return;
          }
          for (auto const& argument : arg.arguments) {
            if (symbols.find(argument) == symbols.end()) {
              add_error(pattern_pos,
                        "In rule '" + rule.name + "', query call '" + arg.query_name
                            + "' uses undeclared binding '" + argument + "'.");
            }
          }
        }

      },
      pattern.source);

  if (pattern.constraint_root) {
    SymbolTable newly_declared_in_this_pattern;
    analyze_constraint_node_recursive(pattern.constraint_root.get(),
                                      pattern,
                                      depth,
                                      symbols,
                                      newly_declared_in_this_pattern,
                                      *this,
                                      rule);
    symbols.insert(newly_declared_in_this_pattern.begin(),
                   newly_declared_in_this_pattern.end());
  }
  if (pattern.type == PatternType::EVAL && pattern.eval_expression.has_value())
  {
    std::string& code = *pattern.eval_expression;
    if (code.empty()) {
      return;
    }
    logd("  -> Analyzing 'eval' expression: {}", code);

    // Validate variable references in eval expression.
    std::regex var_regex(R"(\$([a-zA-Z_][a-zA-Z0-9_]*(?:\.[a-zA-Z_][a-zA-Z0-9_]*)*))");
    std::vector<std::string> unbound_variables;

    auto words_begin = std::sregex_iterator(code.begin(), code.end(), var_regex);
    auto words_end = std::sregex_iterator();

    for (std::sregex_iterator i = words_begin; i != words_end; ++i) {
      std::smatch match = *i;
      std::string captured = match[1].str();  // e.g., "profile.avgTransactionAmount"

      // Extract just the base binding (before the first dot)
      size_t dot_pos = captured.find('.');
      std::string base_binding = "$" + (dot_pos != std::string::npos ? captured.substr(0, dot_pos) : captured);

      if (symbols.find(base_binding) == symbols.end()) {
        unbound_variables.push_back(base_binding);
      }
    }

    if (!unbound_variables.empty()) {
      std::set<std::string> unique_unbound(unbound_variables.begin(), unbound_variables.end());
      for (auto const& binding : unique_unbound) {
        std::string suggestion;
        int min_distance = 4;
        for (auto const& [valid_binding, info] : symbols) {
          int distance = calculate_levenshtein_distance(binding, valid_binding);
          if (distance < min_distance) {
            min_distance = distance;
            suggestion = valid_binding;
          }
        }
        std::string error_message = "In " + rule.name
            + ", eval() uses undeclared variable '" + binding + "'.";
        if (!suggestion.empty()) {
          error_message += " Did you mean '" + suggestion + "'?";
        }

        add_error(pattern_pos, error_message);
      }
    }
  }
}

void SemanticAnalyzer::analyze_rhs(ParsedRule& rule, std::unordered_set<std::string> const& bindings)
{
  if (rule.compiled_actions.empty()) return;

  std::unordered_set<std::string> globals;
  for (auto const& global : state_.parsed_globals) {
    if (!global.name.empty()) globals.insert("$" + global.name);
  }

  if (auto error = rulesforge::RhsParser::validate_bindings(rule.compiled_actions, bindings, globals)) {
    add_error({rule.pos.source, error->line, error->column},
              "In rule '" + rule.name + "', " + error->message);
    return;
  }

  try {
    if (state_.script_catalog) state_.script_catalog->bind(rule.compiled_actions);
    else {
      auto reject_calls = [&](auto const& self, std::vector<CompiledAction> const& actions) -> void {
        for (auto const& action : actions) {
          if (action.type == RhsActionType::CALL) throw std::runtime_error("CALL requires a Program script binding");
          self(self, action.then_actions); self(self, action.else_actions); self(self, action.body_actions);
          for (auto const& c : action.switch_cases) self(self, c.actions);
        }
      };
      reject_calls(reject_calls, rule.compiled_actions);
    }
  } catch (std::exception const& e) { add_error(rule.pos, e.what()); return; }

  // Recursively resolve type names in all INSERT / INSERT_LOGICAL actions (including nested control flow)
  auto resolve_inserts = [&](auto const& self, std::vector<CompiledAction>& actions) -> bool {
    for (auto& action : actions) {
      if (action.type == RhsActionType::INSERT || action.type == RhsActionType::INSERT_LOGICAL) {
        if (auto resolved = resolve_type(action.target_type, rule.source_package, rule.source_imports)) {
          action.target_type = *resolved;
        } else {
          add_error(rule.pos, "In rule '" + rule.name + "', INSERT uses undeclared type '" + action.target_type + "'");
          return false;
        }
      }
      if (!self(self, action.then_actions) || !self(self, action.else_actions) || !self(self, action.body_actions)) {
        return false;
      }
      for (auto& switch_case : action.switch_cases) {
        if (!self(self, switch_case.actions)) {
          return false;
        }
      }
    }
    return true;
  };
  if (!resolve_inserts(resolve_inserts, rule.compiled_actions)) {
    return;
  }

  logd("Native RHS analysis completed successfully for rule '{}' with {} actions",
       rule.name, rule.compiled_actions.size());
}

void SemanticAnalyzer::add_error(SourcePosition const& pos,
                                 std::string const& message)
{
  logd("Semantic Error Added: file={}, line={}, col={}, message='{}'",
           source_name_,
           pos.line,
           pos.column,
           message);
  errors_.push_back({.file_name = source_name_,
                     .line = pos.line,
                     .column = pos.column,
                     .message = message});
}

bool SemanticAnalyzer::build_and_analyze_declarations()
{
  logd("Semantic Analysis - Phase 1: Building schema...");
  errors_.clear();
  build_schema();
  // In the future, you could add validation for declarations here.
  logd("Semantic Analysis - Phase 1 finished. Found {} errors.",
            errors_.size());
  return errors_.empty();
}

bool SemanticAnalyzer::analyze_rules_and_queries()
{
  logd("Semantic Analysis - Phase 2: Analyzing rules and queries...");

  // Build rule name set once for O(1) parent lookup
  std::unordered_set<std::string> rule_names;
  rule_names.reserve(state_.parsed_rules.size());
  for (auto const& rule : state_.parsed_rules) {
    rule_names.insert(rule.name);
  }

  // Note: errors_ is NOT cleared here, to accumulate errors from both phases.
  for (auto& query : state_.parsed_queries) {
    analyze_query(query);
  }
  for (auto& rule : state_.parsed_rules) {
    analyze_rule(rule, rule_names);
  }
  logd("Semantic Analysis - Phase 2 finished. Total errors: {}.",
            errors_.size());
  return errors_.empty();
}
) common_bindings.insert(name);
      }
      first = false;
    } else {
      std::erase_if(common_bindings, [&](auto const& name) { return !symbols.contains(name); });
    }
  }
  analyze_rhs(rule, common_bindings);
}

void SemanticAnalyzer::analyze_query(ParsedQuery& query)
{
  logd("Analyzing query: {}", query.name);

  // First, resolve all type names within the query's patterns.
  // This is the missing piece.
  for (auto& pattern : query.patterns) {
    if (!pattern.fact_type.empty()) {
      if (auto resolved_type = resolve_type(
              pattern.fact_type, query.source_package, query.source_imports))
      {
        pattern.fact_type = *resolved_type;
      } else {
        add_error(pattern.pos,
                  "In query '" + query.name
                      + "', pattern uses undeclared or unresolvable fact type '"
                      + pattern.fact_type + "'.");
      }
    }
  }

  SymbolTable symbols;
  int depth = 0;
  ParsedRule dummy_context;
  dummy_context.name = "query \"" + query.name + "\"";
  dummy_context.pos = query.pos;
  analyze_pattern_list(query.patterns, symbols, depth, dummy_context);
}

void SemanticAnalyzer::analyze_pattern_list(
    std::vector<ParsedPattern>& patterns,
    SymbolTable& symbols,
    int& depth,
    ParsedRule const& rule)
{
  for (auto& pattern : patterns) {
    // A pattern adds a fact to the token if it's:
    // - A standard pattern with no source (monostate)
    // - A standard pattern with entry-point source (std::string)
    // - A pattern with accumulate source
    // - A pattern with unnest source
    bool adds_fact_to_token = pattern_adds_fact_to_token(pattern);

    if (adds_fact_to_token && !pattern.binding.empty()) {
      if (symbols.count(pattern.binding)) {
        add_error(pattern.pos,
                  "In rule '" + rule.name + "', duplicate binding '"
                      + pattern.binding + "' is declared.");
      } else {
        logd(
            "  -> Found new binding '{}' at depth {}", pattern.binding, depth);
        symbols[pattern.binding] = SymbolInfo {&pattern, depth, std::nullopt};
      }
    } else if (!pattern.binding.empty()
               && !std::holds_alternative<ParsedQueryCall>(pattern.source)) {
      add_error(pattern.pos,
                "In rule '" + rule.name
                    + "', pattern binding is only supported for fact-producing patterns.");
    }
    analyze_pattern(pattern, symbols, rule, pattern.pos, depth);
    if (auto const* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
      if (auto const* query = find_query_by_name(state_.parsed_queries, query_call->query_name)) {
        for (std::size_t index = static_cast<std::size_t>(query->parameter_count);
             index < query->patterns.size();
             ++index) {
          auto const& query_pattern = query->patterns[index];
          if (!pattern_adds_fact_to_token(query_pattern)
              || query_pattern.binding.empty())
          {
            continue;
          }
          if (symbols.count(query_pattern.binding)) {
            add_error(pattern.pos,
                      "In rule '" + rule.name + "', query call '"
                          + query_call->query_name
                          + "' projects duplicate binding '"
                          + query_pattern.binding + "'.");
            continue;
          }
          logd("  -> Query call '{}' projects binding '{}' at depth {}",
               query_call->query_name,
               query_pattern.binding,
               depth);
          symbols[query_pattern.binding] =
              SymbolInfo {&query_pattern, depth, std::nullopt};
          depth++;
        }
      }
    }
    if (adds_fact_to_token) {
      depth++;
    }
  }
}

void SemanticAnalyzer::analyze_pattern(ParsedPattern& pattern,
                                       SymbolTable& symbols,
                                       ParsedRule const& rule,
                                       SourcePosition const& pattern_pos,
                                       int depth)
{
  logd("Analyzing pattern in rule '{}': type={}, fact_type={}, binding={}",
            rule.name,
            ENUM_NAME(pattern.type),
            pattern.fact_type,
            pattern.binding);
  if (pattern.type == PatternType::NOT || pattern.type == PatternType::EXISTS) {
    SymbolTable nested_symbols = symbols;
    if (!pattern.nested_patterns.empty()) {
      int nested_depth = 0;
      logd("  -> Analyzing nested patterns for NOT/EXISTS");
      analyze_pattern_list(
          pattern.nested_patterns, nested_symbols, nested_depth, rule);
    }
    return;
  }

  if (!pattern.fact_type.empty()) {
    if (auto resolved_type_opt = resolve_type(
            pattern.fact_type, rule.source_package, rule.source_imports))
    {
      pattern.fact_type = *resolved_type_opt;
    } else {
      add_error(pattern_pos,
                "In rule '" + rule.name
                    + "', pattern uses undeclared or unresolvable fact type '"
                    + pattern.fact_type + "'.");
    }
  }

  std::visit(
      [&](auto&& arg)
      {
        using T = std::decay_t<decltype(arg)>;

        if constexpr (std::is_same_v<T, ParsedAccumulate>) {
          logd("  -> Analyzing 'accumulate' source pattern");
          if (!arg.source_pattern) {
            return;
          }

          // Resolve the source pattern's fact type
          if (!arg.source_pattern->fact_type.empty()) {
            if (auto resolved = resolve_type(arg.source_pattern->fact_type,
                                             rule.source_package,
                                             rule.source_imports)) {
              arg.source_pattern->fact_type = *resolved;
            }
          }

          SymbolTable source_symbols = symbols;
          if (!arg.source_pattern->binding.empty()) {
            source_symbols[arg.source_pattern->binding] =
                SymbolInfo {arg.source_pattern.get(), 0, std::nullopt};
          }

          SymbolTable source_new_symbols;
          if (arg.source_pattern->constraint_root) {
            analyze_constraint_node_recursive(
                arg.source_pattern->constraint_root.get(),
                *arg.source_pattern,
                0,
                source_symbols,
                source_new_symbols,
                *this,
                rule);
          }
          SymbolTable combined_source_scope = source_symbols;
          combined_source_scope.insert(source_new_symbols.begin(),
                                       source_new_symbols.end());

          if (arg.field.empty()) {
            return;
          }

          std::string field_to_accumulate;
          std::string type_to_check_against = arg.source_pattern->fact_type;
          bool is_accumulate_expr = is_accumulate_expression_text(arg.field);

          if (is_accumulate_expr) {
            // runtime evaluator owns expression support. Semantic analysis only checks
            // that referenced bindings exist and preserves unsupported shapes for
            // build-time lowering diagnostics.
            arg.uses_runtime_value_expression = true;
            std::regex binding_regex(R"(\$[a-zA-Z_][a-zA-Z0-9_]*)");
            std::sregex_iterator iter(arg.field.begin(), arg.field.end(), binding_regex);
            std::sregex_iterator end;

            bool all_bindings_valid = true;
            while (iter != end) {
              std::string binding_name = iter->str();
              auto it = combined_source_scope.find(binding_name);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate expression uses undeclared binding '"
                              + binding_name + "'.");
                all_bindings_valid = false;
              } else {
                auto const& symbol_info = it->second;
                if (symbol_info.source_field_of_binding) {
                  arg.inline_binding_to_field[binding_name] = symbol_info.source_field_of_binding->second;
                }
              }
              ++iter;
            }
            if (!all_bindings_valid) {
              return;
            }

            logd("    -> Preserved accumulate expression for runtime evaluation: {}", arg.field);

            field_to_accumulate = arg.field;
            type_to_check_against = arg.source_pattern->fact_type;

          } else {
            size_t dot_pos = arg.field.find('.');

            if (dot_pos != std::string::npos && arg.field[0] == '$') {
              std::string binding_name = arg.field.substr(0, dot_pos);
              field_to_accumulate = arg.field.substr(dot_pos + 1);
              auto it = combined_source_scope.find(binding_name);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate uses undeclared binding '"
                              + binding_name + "'.");
                return;
              }
              type_to_check_against = it->second.pattern->fact_type;

            } else if (arg.field[0] == '$') {
              auto it = combined_source_scope.find(arg.field);
              if (it == combined_source_scope.end()) {
                add_error(pattern_pos,
                          "In rule '" + rule.name
                              + "', accumulate function uses undeclared binding '"
                              + arg.field + "'.");
                return;
              }

              auto const& symbol_info = it->second;
              if (symbol_info.source_field_of_binding) {
                field_to_accumulate = symbol_info.source_field_of_binding->second;
              } else {
                field_to_accumulate = "this";
              }
              type_to_check_against = arg.source_pattern->fact_type;

            } else {
              // Check if it's a numeric literal like "1" in count(1)
              // In this case, treat it as counting all matches (field = "this")
              bool is_numeric = !arg.field.empty() &&
                  std::all_of(arg.field.begin(), arg.field.end(), ::isdigit);
              if (is_numeric) {
                field_to_accumulate = "this";
              } else {
                field_to_accumulate = arg.field;
              }
              type_to_check_against = arg.source_pattern->fact_type;
            }
          }

          if (field_to_accumulate != "this" && !is_accumulate_expr) {
            auto schema_it = get_type_schemas().find(type_to_check_against);
            if (schema_it == get_type_schemas().end()
                || !schema_it->second.count(field_to_accumulate))
            {
              add_error(pattern_pos,
                        "In rule '" + rule.name + "', accumulate field '"
                            + field_to_accumulate + "' not found on type '"
                            + type_to_check_against + "'.");
            }
          }
          logd("    -> Accumulate field resolved to '{}'",
                    field_to_accumulate);
          arg.accumulate_field_name = field_to_accumulate;
        }

        if constexpr (std::is_same_v<T, ParsedQueryCall>) {
          if (!pattern.binding.empty()) {
            add_error(pattern_pos,
                      "In rule '" + rule.name
                          + "', query call row binding is not supported; use the query result pattern bindings.");
            return;
          }
          auto const* query = find_query_by_name(state_.parsed_queries, arg.query_name);
          if (query == nullptr) {
            add_error(pattern_pos,
                      "In rule '" + rule.name + "', query call references unknown query '"
                          + arg.query_name + "'.");
            return;
          }
          if (arg.arguments.size() != static_cast<std::size_t>(query->parameter_count)) {
            add_error(pattern_pos,
                      "In rule '" + rule.name + "', query call '" + arg.query_name
                          + "' expects " + std::to_string(query->parameter_count)
                          + " argument(s) but got " + std::to_string(arg.arguments.size()) + ".");
            return;
          }
          for (auto const& argument : arg.arguments) {
            if (symbols.find(argument) == symbols.end()) {
              add_error(pattern_pos,
                        "In rule '" + rule.name + "', query call '" + arg.query_name
                            + "' uses undeclared binding '" + argument + "'.");
            }
          }
        }

      },
      pattern.source);

  if (pattern.constraint_root) {
    SymbolTable newly_declared_in_this_pattern;
    analyze_constraint_node_recursive(pattern.constraint_root.get(),
                                      pattern,
                                      depth,
                                      symbols,
                                      newly_declared_in_this_pattern,
                                      *this,
                                      rule);
    symbols.insert(newly_declared_in_this_pattern.begin(),
                   newly_declared_in_this_pattern.end());
  }
  if (pattern.type == PatternType::EVAL && pattern.eval_expression.has_value())
  {
    std::string& code = *pattern.eval_expression;
    if (code.empty()) {
      return;
    }
    logd("  -> Analyzing 'eval' expression: {}", code);

    // Validate variable references in eval expression.
    std::regex var_regex(R"(\$([a-zA-Z_][a-zA-Z0-9_]*(?:\.[a-zA-Z_][a-zA-Z0-9_]*)*))");
    std::vector<std::string> unbound_variables;

    auto words_begin = std::sregex_iterator(code.begin(), code.end(), var_regex);
    auto words_end = std::sregex_iterator();

    for (std::sregex_iterator i = words_begin; i != words_end; ++i) {
      std::smatch match = *i;
      std::string captured = match[1].str();  // e.g., "profile.avgTransactionAmount"

      // Extract just the base binding (before the first dot)
      size_t dot_pos = captured.find('.');
      std::string base_binding = "$" + (dot_pos != std::string::npos ? captured.substr(0, dot_pos) : captured);

      if (symbols.find(base_binding) == symbols.end()) {
        unbound_variables.push_back(base_binding);
      }
    }

    if (!unbound_variables.empty()) {
      std::set<std::string> unique_unbound(unbound_variables.begin(), unbound_variables.end());
      for (auto const& binding : unique_unbound) {
        std::string suggestion;
        int min_distance = 4;
        for (auto const& [valid_binding, info] : symbols) {
          int distance = calculate_levenshtein_distance(binding, valid_binding);
          if (distance < min_distance) {
            min_distance = distance;
            suggestion = valid_binding;
          }
        }
        std::string error_message = "In " + rule.name
            + ", eval() uses undeclared variable '" + binding + "'.";
        if (!suggestion.empty()) {
          error_message += " Did you mean '" + suggestion + "'?";
        }

        add_error(pattern_pos, error_message);
      }
    }
  }
}

void SemanticAnalyzer::analyze_rhs(ParsedRule& rule, SymbolTable const& symbols)
{
  if (rule.rhs_code.empty()) {
    return;
  }

  logd("Analyzing RHS of rule '{}' with native RHS rulesforge/parser", rule.name);

  // Build bindings map from symbols
  std::map<std::string, int> bindings;
  for (auto const& [name, info] : symbols) {
    if (!name.empty() && name[0] == '$') {
      bindings[name] = info.depth;
    }
  }

  std::unordered_set<std::string> globals;
  for (auto const& global : state_.parsed_globals) {
    if (!global.name.empty()) {
      globals.insert("$" + global.name);
    }
  }

  std::string parse_error;
  rule.compiled_actions = rulesforge::RhsParser::parse(rule.rhs_code, bindings, &parse_error, globals);

  if (rule.compiled_actions.empty() && !parse_error.empty()) {
    add_error(rule.pos, "In rule '" + rule.name + "', RHS parse error: " + parse_error);
    return;
  }

  try {
    if (state_.script_catalog) state_.script_catalog->bind(rule.compiled_actions);
    else {
      auto reject_calls = [&](auto const& self, std::vector<CompiledAction> const& actions) -> void {
        for (auto const& action : actions) {
          if (action.type == RhsActionType::CALL) throw std::runtime_error("CALL requires a Program script binding");
          self(self, action.then_actions); self(self, action.else_actions); self(self, action.body_actions);
          for (auto const& c : action.switch_cases) self(self, c.actions);
        }
      };
      reject_calls(reject_calls, rule.compiled_actions);
    }
  } catch (std::exception const& e) { add_error(rule.pos, e.what()); return; }

  // Recursively resolve type names in all INSERT / INSERT_LOGICAL actions (including nested control flow)
  auto resolve_inserts = [&](auto const& self, std::vector<CompiledAction>& actions) -> bool {
    for (auto& action : actions) {
      if (action.type == RhsActionType::INSERT || action.type == RhsActionType::INSERT_LOGICAL) {
        if (auto resolved = resolve_type(action.target_type, rule.source_package, rule.source_imports)) {
          action.target_type = *resolved;
        } else {
          add_error(rule.pos, "In rule '" + rule.name + "', INSERT uses undeclared type '" + action.target_type + "'");
          return false;
        }
      }
      if (!self(self, action.then_actions) || !self(self, action.else_actions) || !self(self, action.body_actions)) {
        return false;
      }
      for (auto& switch_case : action.switch_cases) {
        if (!self(self, switch_case.actions)) {
          return false;
        }
      }
    }
    return true;
  };
  if (!resolve_inserts(resolve_inserts, rule.compiled_actions)) {
    return;
  }

  logd("Native RHS analysis completed successfully for rule '{}' with {} actions",
       rule.name, rule.compiled_actions.size());
}

void SemanticAnalyzer::add_error(SourcePosition const& pos,
                                 std::string const& message)
{
  logd("Semantic Error Added: file={}, line={}, col={}, message='{}'",
           source_name_,
           pos.line,
           pos.column,
           message);
  errors_.push_back({.file_name = source_name_,
                     .line = pos.line,
                     .column = pos.column,
                     .message = message});
}

bool SemanticAnalyzer::build_and_analyze_declarations()
{
  logd("Semantic Analysis - Phase 1: Building schema...");
  errors_.clear();
  build_schema();
  // In the future, you could add validation for declarations here.
  logd("Semantic Analysis - Phase 1 finished. Found {} errors.",
            errors_.size());
  return errors_.empty();
}

bool SemanticAnalyzer::analyze_rules_and_queries()
{
  logd("Semantic Analysis - Phase 2: Analyzing rules and queries...");

  // Build rule name set once for O(1) parent lookup
  std::unordered_set<std::string> rule_names;
  rule_names.reserve(state_.parsed_rules.size());
  for (auto const& rule : state_.parsed_rules) {
    rule_names.insert(rule.name);
  }

  // Note: errors_ is NOT cleared here, to accumulate errors from both phases.
  for (auto& query : state_.parsed_queries) {
    analyze_query(query);
  }
  for (auto& rule : state_.parsed_rules) {
    analyze_rule(rule, rule_names);
  }
  logd("Semantic Analysis - Phase 2 finished. Total errors: {}.",
            errors_.size());
  return errors_.empty();
}
