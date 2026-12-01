#include "rhs_parser.hpp"
#include "diagnostics/logging_control.hpp"
#include "expression_descriptor.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <string_view>
#include "scalar_lexer.hpp"

namespace rulesforge {


// ============================================================================
// Parser Implementation
// ============================================================================

RhsParser::Parser::Parser(std::span<RflToken const> tokens)
    : stream_(tokens) {
  current_ = stream_.next();
}

bool RhsParser::Parser::match(Token::Type type) {
  if (check(type)) {
    advance();
    return true;
  }
  return false;
}

bool RhsParser::Parser::check(Token::Type type) { return current_.type == type; }

RhsParser::Token RhsParser::Parser::advance() {
  Token prev = current_;
  current_ = stream_.next();
  return prev;
}

RhsParser::Token RhsParser::Parser::consume(Token::Type type, std::string const &message) {
  if (check(type))
    return advance();
  error(message);
  return {Token::TOK_ERROR, "", current_.line, current_.column};
}

void RhsParser::Parser::error(std::string const &message) {
  if (!had_error_) {
    error_ = {.line = current_.line, .column = current_.column,
              .message = current_.type == Token::TOK_ERROR ? std::string(current_.text) : message};
    had_error_ = true;
  }
}

std::vector<CompiledAction> RhsParser::Parser::parse() {
  std::vector<CompiledAction> actions;

  while (!check(Token::TOK_END) && !had_error_) {
    actions.push_back(parse_action());
  }

  if (had_error_) {
    return {};
  }
  return actions;
}

CompiledAction RhsParser::Parser::parse_action() {
  switch (current_.type) {
  case Token::TOK_UPDATE:
    return parse_update();
  case Token::TOK_INSERT:
    return parse_insert();
  case Token::TOK_INSERT_LOGICAL:
    return parse_insert_logical();
  case Token::TOK_RETRACT:
    return parse_retract();
  case Token::TOK_HALT:
    return parse_halt();
  case Token::TOK_SET_FOCUS:
    return parse_set_focus();
  case Token::TOK_IF:
    return parse_if();
  case Token::TOK_FOR:
    return parse_for();
  case Token::TOK_WHILE:
    return parse_while();
  case Token::TOK_SWITCH:
    return parse_switch();
  case Token::TOK_BREAK:
    return parse_break();
  case Token::TOK_CONTINUE:
    return parse_continue();
  default:
    if (current_.type == Token::TOK_IDENTIFIER && current_.text == "call") return parse_call();
    error("Expected action keyword (update, insert, retract, halt, setFocus, if, for, "
          "while, switch, break, continue)");
    return {};
  }
}

std::vector<CompiledAction> RhsParser::Parser::parse_scoped_actions() {
  std::vector<CompiledAction> actions;
  while (!check(Token::TOK_RBRACE) && !check(Token::TOK_END) && !had_error_)
    actions.push_back(parse_action());
  return actions;
}

CompiledAction RhsParser::Parser::parse_call() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::CALL;
  advance();
  action.script_binding = consume_string("Expected quoted script binding after call");
  if (action.script_binding.empty()) error("Script binding cannot be empty");
  consume(Token::TOK_LPAREN, "Expected '(' after script binding");
  if (!check(Token::TOK_RPAREN)) {
    do {
      auto value = parse_value();
      if (value.numeric_expr) error("CALL arguments must be literals or typed value references");
      action.script_arguments.push_back(std::move(value));
    } while (!had_error_ && match(Token::TOK_COMMA));
  }
  consume(Token::TOK_RPAREN, "Expected ')' after CALL arguments");
  auto into = consume(Token::TOK_IDENTIFIER, "Expected 'into' after CALL arguments");
  if (into.text != "into") error("Expected 'into' after CALL arguments");
  action.script_result_var = consume(Token::TOK_VARIABLE, "Expected result variable after into").text;
  return action;
}

CompiledAction RhsParser::Parser::parse_update() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::UPDATE;

  advance(); // consume 'update'
  Token var = consume(Token::TOK_VARIABLE, "Expected variable after 'update'");
  action.target_var = var.text;

  consume(Token::TOK_LBRACE, "Expected '{' after variable");
  action.assignments = parse_field_assignments();
  consume(Token::TOK_RBRACE, "Expected '}' after field assignments");

  return action;
}

CompiledAction RhsParser::Parser::parse_insert() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::INSERT;

  advance(); // consume 'insert'
  Token type_name = consume(Token::TOK_IDENTIFIER, "Expected type name after 'insert'");
  action.target_type = type_name.text;

  consume(Token::TOK_LBRACE, "Expected '{' after type name");
  action.assignments = parse_field_assignments();
  consume(Token::TOK_RBRACE, "Expected '}' after field assignments");

  return action;
}

CompiledAction RhsParser::Parser::parse_insert_logical() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::INSERT_LOGICAL;

  advance(); // consume 'insertLogical'
  Token type_name = consume(Token::TOK_IDENTIFIER, "Expected type name after 'insertLogical'");
  action.target_type = type_name.text;

  consume(Token::TOK_LBRACE, "Expected '{' after type name");
  action.assignments = parse_field_assignments();
  consume(Token::TOK_RBRACE, "Expected '}' after field assignments");

  return action;
}

CompiledAction RhsParser::Parser::parse_retract() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::RETRACT;

  advance(); // consume 'retract'
  Token var = consume(Token::TOK_VARIABLE, "Expected variable after 'retract'");
  action.target_var = var.text;


  return action;
}

CompiledAction RhsParser::Parser::parse_halt() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::HALT;
  advance(); // consume 'halt'
  return action;
}

CompiledAction RhsParser::Parser::parse_set_focus() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::SET_FOCUS;

  advance(); // consume 'setFocus'
  consume(Token::TOK_LPAREN, "Expected '(' after 'setFocus'");
  action.focus_group = consume_string("Expected string argument for setFocus");
  consume(Token::TOK_RPAREN, "Expected ')' after group name");

  return action;
}

CompiledAction RhsParser::Parser::parse_if() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::IF;

  advance(); // consume 'if'

  action.condition = compile_expression();
  if (!action.condition) return action;

  consume(Token::TOK_LBRACE, "Expected '{' after if condition");

  // Parse then actions
  action.then_actions = parse_scoped_actions();
  consume(Token::TOK_RBRACE, "Expected '}' after then block");

  // Optional else / else if block
  if (match(Token::TOK_ELSE)) {
    if (check(Token::TOK_IF)) {
      // else if -> nested if in else_actions
      action.else_actions.push_back(parse_if());
    } else {
      consume(Token::TOK_LBRACE, "Expected '{' after 'else'");
      action.else_actions = parse_scoped_actions();
      consume(Token::TOK_RBRACE, "Expected '}' after else block");
    }
  }

  return action;
}

CompiledAction RhsParser::Parser::parse_for() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::FOR;

  advance(); // consume 'for'

  Token iter_var = consume(Token::TOK_VARIABLE, "Expected iteration variable after 'for'");
  action.iter_var = iter_var.text;

  consume(Token::TOK_IN, "Expected 'in' after iteration variable");

  if (check(Token::TOK_LPAREN)) {
    // Value list form: for $item in ($a, $b, $c) { ... }
    advance(); // consume '('
    Token first = consume(Token::TOK_VARIABLE, "Expected variable in list");
    action.iter_source_list.emplace_back(first.text);
    while (match(Token::TOK_COMMA)) {
      Token var = consume(Token::TOK_VARIABLE, "Expected variable in list");
      action.iter_source_list.emplace_back(var.text);
    }
    consume(Token::TOK_RPAREN, "Expected ')' after variable list");
  } else if (check(Token::TOK_VARIABLE)) {
    // Variable/container form: for $item in $var { ... }
    // Or field form: for $item in $var.field { ... }
    Token source_var = advance();
    action.iter_source_var = source_var.text;
    if (match(Token::TOK_DOT)) {
      Token field = consume(Token::TOK_IDENTIFIER, "Expected field name after '.'");
      action.iter_source_field = field.text;
      action.iter_source_path = parse_field_path(action.iter_source_field);
    }
  } else {
    error("Expected variable or '(' after 'in'");
    return action;
  }

  consume(Token::TOK_LBRACE, "Expected '{' after for header");

  // Parse body actions
  action.body_actions = parse_scoped_actions();
  consume(Token::TOK_RBRACE, "Expected '}' after for body");

  return action;
}

CompiledAction RhsParser::Parser::parse_while() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::WHILE;

  advance(); // consume 'while'

  action.condition = compile_expression();
  if (!action.condition) return action;

  consume(Token::TOK_LBRACE, "Expected '{' after while condition");

  // Parse body actions
  action.body_actions = parse_scoped_actions();
  consume(Token::TOK_RBRACE, "Expected '}' after while body");

  return action;
}

CompiledAction RhsParser::Parser::parse_switch() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::SWITCH;

  advance(); // consume 'switch'

  action.switch_expr = compile_expression();
  if (!action.switch_expr) return action;

  consume(Token::TOK_LBRACE, "Expected '{' after switch expression");

  // Parse cases
  while (!check(Token::TOK_RBRACE) && !check(Token::TOK_END) && !had_error_) {
    if (check(Token::TOK_CASE)) {
      advance(); // consume 'case'
      SwitchCase sc;
      sc.is_default = false;

      sc.value = compile_expression();
      if (!sc.value) return action;

      consume(Token::TOK_LBRACE, "Expected '{' after case value");

      // Parse case actions until }
      sc.actions = parse_scoped_actions();
      consume(Token::TOK_RBRACE, "Expected '}' after case block");

      action.switch_cases.push_back(std::move(sc));

    } else if (check(Token::TOK_DEFAULT)) {
      advance(); // consume 'default'
      SwitchCase sc;
      sc.is_default = true;
      sc.value = nullptr;

      consume(Token::TOK_LBRACE, "Expected '{' after default");

      // Parse default actions until }
      sc.actions = parse_scoped_actions();
      consume(Token::TOK_RBRACE, "Expected '}' after default block");

      action.switch_cases.push_back(std::move(sc));

    } else {
      error("Expected 'case' or 'default' in switch block");
      return action;
    }
  }

  consume(Token::TOK_RBRACE, "Expected '}' after switch body");

  return action;
}

CompiledAction RhsParser::Parser::parse_break() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::BREAK;
  advance(); // consume 'break'
  return action;
}

CompiledAction RhsParser::Parser::parse_continue() {
  CompiledAction action;
  action.source_line = current_.line;
  action.source_column = current_.column;
  action.type = RhsActionType::CONTINUE;
  advance(); // consume 'continue'
  return action;
}

std::vector<FieldAssignment> RhsParser::Parser::parse_field_assignments() {
  std::vector<FieldAssignment> assignments;

  if (check(Token::TOK_RBRACE)) {
    return assignments; // Empty assignments
  }

  assignments.push_back(parse_field_assignment());

  while (match(Token::TOK_COMMA)) {
    if (check(Token::TOK_RBRACE))
      break; // Trailing comma
    assignments.push_back(parse_field_assignment());
  }

  return assignments;
}

FieldAssignment RhsParser::Parser::parse_value() {
  FieldAssignment assign;

  // Preserve the currently supported unqualified enum spelling until typed
  // enum resolution replaces it (DSL.4). This is a declaration-level value,
  // not a second expression grammar or a fallback after parse failure.
  if (check(Token::TOK_IDENTIFIER) &&
      std::all_of(current_.text.begin(), current_.text.end(), [](unsigned char ch) {
        return std::isupper(ch) || std::isdigit(ch) || ch == '_';
      })) {
    auto next = stream_.peek().type;
    if (next == Token::TOK_COMMA || next == Token::TOK_RBRACE || next == Token::TOK_RPAREN) {
      assign.type = RhsValueType::STRING;
      assign.string_literal = advance().text;
      assign.has_precomputed_literal = true;
      assign.precomputed_literal = assign.string_literal;
      return assign;
    }
  }

  auto syntax = parse_expression();
  if (!syntax) return assign;
  auto& root = syntax->nodes[syntax->root];
  using Op = ExpressionDescriptor::ScalarOp;
  if (root.operation == Op::Literal) {
    assign.has_precomputed_literal = true;
    assign.precomputed_literal = std::move(root.literal);
    if (auto text = std::get_if<std::string>(&assign.precomputed_literal)) {
      assign.type = RhsValueType::STRING;
      assign.string_literal = *text;
    } else if (auto value = std::get_if<bool>(&assign.precomputed_literal)) {
      assign.type = RhsValueType::BOOLEAN;
      assign.string_literal = *value ? "true" : "false";
    } else {
      assign.type = RhsValueType::NUMERIC;
    }
  } else if (root.operation == Op::Variable) {
    assign.type = RhsValueType::VAR_REF;
    auto& access = syntax->variables[root.argument];
    assign.var_ref = std::move(access.name);
    assign.ref_binding = std::move(access.binding);
    assign.ref_field = std::move(access.field);
    assign.ref_path = std::move(access.path);
  } else {
    assign.type = RhsValueType::NUMERIC;
    assign.numeric_expr = ExpressionDescriptor::compile_syntax(std::move(*syntax));
  }
  return assign;
}

FieldAssignment RhsParser::Parser::parse_field_assignment() {
  FieldAssignment assign;

  Token field = consume(Token::TOK_IDENTIFIER, "Expected field name");
  assign.field_name = field.text;
  assign.field_key = rulesforge::StringInterner::instance().intern_persistent(assign.field_name);

  consume(Token::TOK_ASSIGN, "Expected '=' after field name");

  FieldAssignment value = parse_value();
  assign.type = value.type;
  assign.numeric_expr = std::move(value.numeric_expr);
  assign.string_literal = std::move(value.string_literal);
  assign.var_ref = std::move(value.var_ref);
  assign.ref_binding = std::move(value.ref_binding);
  assign.ref_field = std::move(value.ref_field);
  assign.ref_path = std::move(value.ref_path);
  assign.has_precomputed_literal = value.has_precomputed_literal;
  assign.precomputed_literal = std::move(value.precomputed_literal);

  return assign;
}

std::optional<ExpressionDescriptor::ScalarSyntax> RhsParser::Parser::parse_expression() {
  if (had_error_) return std::nullopt;
  size_t const start = current_.index;
  size_t consumed = 0;
  try {
    auto syntax = ExpressionDescriptor::parse_tokens(stream_.remaining(start), consumed);
    current_ = stream_.seek(start + consumed);
    return syntax;
  } catch (std::logic_error const& failure) {
    current_ = stream_.seek(start + consumed);
    error(failure.what());
    return std::nullopt;
  }
}

std::shared_ptr<ExpressionDescriptor> RhsParser::Parser::compile_expression() {
  auto syntax = parse_expression();
  if (!syntax) return nullptr;
  return ExpressionDescriptor::compile_syntax(std::move(*syntax));
}

std::string RhsParser::Parser::consume_string(std::string const& message) {
  if (!check(Token::TOK_STRING)) {
    error(message);
    return {};
  }
  try {
    auto value = scalar::decode_string(current_.text);
    advance();
    return value;
  } catch (std::logic_error const& failure) {
    error(failure.what());
    return {};
  }
}

// ============================================================================
// RhsParser Static Methods
// ============================================================================

std::vector<CompiledAction> RhsParser::parse(
    std::span<RflToken const> tokens, StructuredError& error) {
  Parser parser(tokens);
  auto actions = parser.parse();
  error = parser.error();
  return actions;
}

} // namespace rulesforge
