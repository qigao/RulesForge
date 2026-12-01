// ===================================================================
// RFL Lemon Grammar — Combined
// ===================================================================

%name RflParse
%token_prefix TOK_
%extra_context { RflParserContext* ctx }
%default_destructor { (void)ctx; }

%include {
#include "rfl_parser_impl.hpp"
#include "rfl_token.hpp"
#include "execution/scalar_function.hpp"
#include "scalar_lexer.hpp"
#include <stdexcept>
#include <cassert>
#include <limits>
#include <string>
#include <vector>
#include <memory>
#include <optional>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <charconv>

// Helper: strip surrounding quotes from a string_view
static std::string strip_quotes(std::string_view sv) {
    if (sv.size() >= 2 && (sv.front() == '"' || sv.front() == '\'')) {
        return std::string(sv.substr(1, sv.size() - 2));
    }
    return std::string(sv);
}

static bool has_schema_extension(std::string const& path) {
    std::string lower;
    lower.reserve(path.size());
    for (char ch : path) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lower.size() >= 7 && lower.compare(lower.size() - 7, 7, ".schema") == 0;
}

static bool is_schema_import_qualifier(std::string const& qualifier) {
    std::string lower;
    lower.reserve(qualifier.size());
    for (char ch : qualifier) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lower == "schema";
}

static void append_schema_import(RflParserContext* ctx, RflLemonToken const& path_token) {
    std::string path = strip_quotes(path_token.as_sv());
    if (has_schema_extension(path)) {
        ctx->state.schema_imports.push_back(
            {.path = std::move(path),
             .source_name = ctx->source_name,
             .line = path_token.line,
             .column = path_token.column});
    } else {
        ctx->add_error(path_token.line, path_token.column,
            "Unsupported schema import '" + path + "'. Expected a .schema file.");
    }
}

static std::unique_ptr<TypeParameter> make_type_parameter(std::string const& name) {
    auto const kind = parse_field_type(name);
    if (kind == FT_Unknown || kind == FT_Object) {
        return std::make_unique<TypeParameter>(FT_Object, name);
    }
    return std::make_unique<TypeParameter>(kind);
}

static bool validate_type_arguments(RflParserContext* ctx, RflLemonToken const& start,
                                    std::string const& name, FieldType kind, std::size_t count) {
    std::size_t expected = 0;
    if (kind == FT_List || kind == FT_Set) expected = 1;
    if (kind == FT_Map) expected = 2;
    if (count == expected) return true;

    std::string message = "Type '" + name + "' ";
    if (expected == 0) {
        message += "does not accept type arguments.";
    } else {
        message += "requires " + std::to_string(expected) + (expected == 1 ? " type argument." : " type arguments.");
    }
    ctx->add_error(start.line, start.column, message);
    ctx->failed = true;
    return false;
}

// Helper: fail-fast integer parser with overflow checking
static long long parse_int(RflParserContext* ctx, RflLemonToken const& tok) {
    std::string_view sv = tok.as_sv();
    long long value = 0;
    auto const [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        ctx->add_error(tok.line, tok.column, "Invalid or out-of-range integer literal: '" + std::string(sv) + "'");
        return 0;
    }
    return value;
}

// Helper: fail-fast double parser using locale-independent scalar double parser
static double parse_dbl(RflParserContext* ctx, RflLemonToken const& tok) {
    std::string_view sv = tok.as_sv();
    double value = 0.0;
    auto const [ptr, ec] = rulesforge::parse_scalar_double(sv, value);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        ctx->add_error(tok.line, tok.column, "Invalid or out-of-range floating-point literal: '" + std::string(sv) + "'");
        return 0.0;
    }
    return value;
}

// Helper: fail-fast duration parser to milliseconds with overflow checking
static long long parse_duration_ms(RflParserContext* ctx, RflLemonToken const& tok) {
    std::string_view sv = tok.as_sv();
    size_t split = sv.find_first_not_of("0123456789-");
    if (split == std::string_view::npos) {
        return parse_int(ctx, tok);
    }
    std::string_view num_sv = sv.substr(0, split);
    std::string_view unit = sv.substr(split);
    long long val = 0;
    auto const [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), val);
    if (ec != std::errc{} || ptr != num_sv.data() + num_sv.size()) {
        ctx->add_error(tok.line, tok.column, "Invalid or out-of-range duration literal: '" + std::string(sv) + "'");
        return 0;
    }
    long long mult = 1;
    if (unit == "h") mult = 3600000;
    else if (unit == "m") mult = 60000;
    else if (unit == "s") mult = 1000;
    else if (unit == "ms") mult = 1;
    else {
        ctx->add_error(tok.line, tok.column, "Invalid duration unit in literal: '" + std::string(sv) + "'");
        return 0;
    }
    if (val > std::numeric_limits<long long>::max() / mult
        || val < std::numeric_limits<long long>::min() / mult) {
        ctx->add_error(tok.line, tok.column, "Duration literal overflows 64-bit milliseconds: '" + std::string(sv) + "'");
        return 0;
    }
    return val * mult;
}

static void set_value_list(ParsedConstraint& c, std::vector<ParsedConstraint::LiteralSyntax>&& list) {
    if (std::any_of(list.begin(), list.end(), [](auto const& value) {
            return std::holds_alternative<rulesforge::EnumMemberReference>(value);
        })) {
        c.unresolved_value_list = std::move(list);
        return;
    }
    auto& values = c.right_value_list.emplace();
    values.reserve(list.size());
    for (auto& value : list)
        values.push_back(std::get<ConstraintValue>(std::move(value)));
}

static ConstraintValue decode_literal(RflParserContext* ctx, RflLemonToken const& token) {
    try {
        return rulesforge::scalar::decode_string(token.as_sv());
    } catch (std::logic_error const& error) {
        ctx->add_error(token.line, token.column, error.what());
        return NilValue{};
    }
}
} // end %include

// Lemon token type — must be trivially constructible for C union compatibility
// We pass a plain-old-data struct; the text pointer is valid for the lifetime of the input.
%token_type { RflLemonToken }

// Non-terminal types
%type qualified_name     { std::string* }
%type qualified_name_part { std::string* }
%type pattern            { ParsedPattern* }
%type pattern_list       { std::vector<ParsedPattern>* }
%type and_block          { std::vector<ParsedPattern>* }
%type constraint_expr    { ConstraintNode* }
%type or_expr            { ConstraintNode* }
%type and_expr           { ConstraintNode* }
%type constraint_item    { ConstraintNode* }
%type primary_expr_val   { ConstraintValue* }
%type value_list         { std::vector<ParsedConstraint::LiteralSyntax>* }
%type list_value         { ParsedConstraint::LiteralSyntax* }
%type opt_binding        { std::string* }
%type accumulate_src_pat { ParsedPattern* }
%type generic_type       { TypeParameter* }

// Destructors for heap-allocated non-terminals
%destructor qualified_name     { delete $$; }
%destructor qualified_name_part { delete $$; }
%destructor pattern            { delete $$; }
%destructor pattern_list       { delete $$; }
%destructor and_block          { delete $$; }
%destructor constraint_expr    { delete $$; }
%destructor or_expr            { delete $$; }
%destructor and_expr           { delete $$; }
%destructor constraint_item    { delete $$; }
%destructor primary_expr_val   { delete $$; }
%destructor value_list         { delete $$; }
%destructor list_value         { delete $$; }
%destructor opt_binding        { delete $$; }
%destructor accumulate_src_pat { delete $$; }
%destructor generic_type       { delete $$; }

// Error handling
%syntax_error {
    if (TOKEN.text_len > 0) {
        ctx->add_error(TOKEN.line, TOKEN.column,
            std::string("Syntax error near '") + TOKEN.as_string() + "'");
    } else {
        ctx->add_error(TOKEN.line, TOKEN.column, "Unexpected end of input");
    }
}

%parse_failure {
    ctx->failed = true;
    if (ctx->errors.empty()) {
        ctx->add_error(0, 0, "Parse failed");
    }
}

%stack_overflow {
    ctx->add_error(0, 0, "RFL nesting exceeds the parser stack limit");
    ctx->failed = true;
}

// Operator precedence (lowest to highest)
%left OR_OR OR.
%left AND_AND COMMA.
%left EQ NE.
%left LT GT LE GE.
%right BANG.

program ::= stmt_list.

stmt_list ::= .
stmt_list ::= stmt_list stmt.
stmt_list ::= stmt_list error. // Error recovery: skip bad statement

// --- Statements ---
stmt ::= package_stmt.
stmt ::= import_stmt.
stmt ::= global_stmt.
stmt ::= declare_stmt.
stmt ::= enum_stmt.
stmt ::= query_stmt.
stmt ::= rule_stmt.

// --- Package ---
package_stmt ::= PACKAGE qualified_name(N) opt_semi. {
    ctx->state.package_name = *N;
    delete N;
}

// --- Import ---
import_stmt ::= IMPORT qualified_name(N) opt_semi. {
    ctx->state.parsed_imports.push_back(*N);
    delete N;
}
import_stmt ::= IMPORT qualified_name(N) DOTSTAR opt_semi. {
    ctx->state.parsed_imports.push_back(*N + ".*");
    delete N;
}
import_stmt ::= IMPORT IDENTIFIER(K) STRING(P) opt_semi. {
    std::string qualifier = K.as_string();
    if (is_schema_import_qualifier(qualifier)) {
        append_schema_import(ctx, P);
    } else {
        ctx->add_error(K.line, K.column,
            "Unsupported import qualifier '" + qualifier + "'. Expected 'schema'.");
    }
}
import_stmt ::= IMPORT STRING(P) opt_semi. {
    append_schema_import(ctx, P);
}

opt_semi ::= .
opt_semi ::= SEMICOLON.

// --- Global ---
global_stmt ::= GLOBAL qualified_name(T) IDENTIFIER(N) opt_semi. {
    ParsedGlobal g;
    g.type = *T;
    g.name = N.as_string();
    ctx->state.parsed_globals.push_back(std::move(g));
    delete T;
}

// --- Qualified name ---
qualified_name(A) ::= qualified_name_part(N). {
    A = N;
}
qualified_name(A) ::= qualified_name(B) DOT qualified_name_part(N). {
    A = B;
    A->append(".");
    A->append(*N);
    delete N;
}

qualified_name_part(A) ::= IDENTIFIER(N). { A = new std::string(N.as_string()); }
qualified_name_part(A) ::= TIME(T). { A = new std::string(T.as_string()); }
qualified_name_part(A) ::= LENGTH(T). { A = new std::string(T.as_string()); }
qualified_name_part(A) ::= WINDOW(T). { A = new std::string(T.as_string()); }

// --- Declare ---
declare_stmt ::= DECLARE IDENTIFIER(N) decl_opt_annotations decl_body END. {
    ctx->current_decl.type_name = N.as_string();
    ctx->current_decl.source_package = ctx->state.package_name;
    ctx->current_decl.source_imports = ctx->state.parsed_imports;
    ctx->current_decl.annotations = std::move(ctx->pending_annotations);
    ctx->pending_annotations.clear();
    ctx->state.parsed_declarations.push_back(std::move(ctx->current_decl));
    ctx->current_decl = ParsedDeclaration{};
}

decl_opt_annotations ::= .
decl_opt_annotations ::= annotation_list.

decl_body ::= .
decl_body ::= decl_body field_def.
decl_body ::= decl_body field_def COMMA.

// Field definition with generic type support: name: Type or name: List<T> or name: Map<K,V>
field_def ::= IDENTIFIER(N) COLON generic_type(T). {
    auto type = std::unique_ptr<TypeParameter>(T);
    ParsedField field{N.as_string(), type->base_type, std::move(type->arguments)};
    if (field.type == FT_Object && parse_field_type(type->custom_type) == FT_Unknown) {
        field.type_params.emplace_back(FT_Object, std::move(type->custom_type));
    }
    ctx->current_decl.fields.push_back(std::move(field));
}

// --- Generic type rules ---
// Base type: String, int, Item, etc.
generic_type(A) ::= qualified_name(N). {
    auto name = std::unique_ptr<std::string>(N);
    A = make_type_parameter(*name).release();
}

// Single parameter generic: List<T>, Set<T>
generic_type(A) ::= qualified_name(N) LT(L) generic_type(T) GT. {
    auto name = std::unique_ptr<std::string>(N);
    auto element = std::unique_ptr<TypeParameter>(T);
    auto type = make_type_parameter(*name);
    if (validate_type_arguments(ctx, L, *name, type->base_type, 1)) {
        type->arguments.push_back(std::move(*element));
    }
    A = type.release();
}

// Two parameter generic: Map<K, V>
generic_type(A) ::= qualified_name(N) LT(L) generic_type(K) COMMA generic_type(V) GT. {
    auto name = std::unique_ptr<std::string>(N);
    auto key = std::unique_ptr<TypeParameter>(K);
    auto value = std::unique_ptr<TypeParameter>(V);
    auto type = make_type_parameter(*name);
    if (validate_type_arguments(ctx, L, *name, type->base_type, 2)) {
        type->arguments.reserve(2);
        type->arguments.push_back(std::move(*key));
        type->arguments.push_back(std::move(*value));
    }
    A = type.release();
}

// --- Enum ---
enum_stmt ::= ENUM IDENTIFIER(N) enum_body END. {
    ctx->current_enum.enum_name = N.as_string();
    ctx->current_enum.pos = {ctx->source_name, N.line, N.column};
    ctx->current_enum.source_package = ctx->state.package_name;
    ctx->state.parsed_enums.push_back(std::move(ctx->current_enum));
    ctx->current_enum = ParsedEnum{};
}
enum_stmt ::= ENUM IDENTIFIER(N) LT IDENTIFIER(T) GT enum_body END. {
    ctx->current_enum.enum_name = N.as_string();
    ctx->current_enum.pos = {ctx->source_name, N.line, N.column};
    ctx->current_enum.underlying_type = T.as_string();
    ctx->current_enum.source_package = ctx->state.package_name;
    ctx->state.parsed_enums.push_back(std::move(ctx->current_enum));
    ctx->current_enum = ParsedEnum{};
}

enum_body ::= .
enum_body ::= enum_body IDENTIFIER(V). {
    ctx->current_enum.values.push_back({V.as_string()});
}
enum_body ::= enum_body IDENTIFIER(V) COMMA. {
    ctx->current_enum.values.push_back({V.as_string()});
}

rule_stmt ::= opt_annotations RULE STRING(N) opt_attrs when_block THEN END. {
    ctx->current_rule.name = strip_quotes(N.as_sv());
    ctx->current_rule.pos = {ctx->source_name, N.line, N.column};
    ctx->current_rule.annotations = std::move(ctx->pending_annotations);
    ctx->pending_annotations.clear();
    ctx->current_rule.condition_groups = std::move(ctx->current_condition_groups);
    if (ctx->current_rule.condition_groups.empty()) {
        ctx->current_rule.condition_groups.emplace_back();
    }
    ctx->current_rule.source_package = ctx->state.package_name;
    ctx->current_rule.source_imports = ctx->state.parsed_imports;
    ctx->state.parsed_rules.push_back(std::move(ctx->current_rule));
    ctx->current_rule = ParsedRule{};
    ctx->current_condition_groups.clear();
}

// --- Annotations ---
opt_annotations ::= .
opt_annotations ::= annotation_list.

annotation_list ::= annotation.
annotation_list ::= annotation_list annotation.

annotation ::= AT IDENTIFIER(N). {
    ctx->pending_annotations[N.as_string()] = "true";
}
annotation ::= AT IDENTIFIER(N) LPAREN STRING(V) RPAREN. {
    ctx->pending_annotations[N.as_string()] = strip_quotes(V.as_sv());
}
annotation ::= AT IDENTIFIER(N) LPAREN IDENTIFIER(V) RPAREN. {
    ctx->pending_annotations[N.as_string()] = V.as_string();
}

// --- Attributes ---
opt_attrs ::= .
opt_attrs ::= opt_attrs attribute.

attribute ::= SALIENCE INTEGER(V). {
    long long parsed = parse_int(ctx, V);
    if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max()) {
        ctx->add_error(V.line, V.column, "Salience out of 32-bit int range: '" + V.as_string() + "'");
    } else {
        ctx->current_rule.salience = static_cast<int>(parsed);
    }
    ctx->current_rule.salience_explicitly_set = true;
}
attribute ::= EXTENDS STRING(V). {
    ctx->current_rule.parent_rule_name = strip_quotes(V.as_sv());
}
attribute ::= AGENDA_GROUP STRING(V). {
    ctx->current_rule.agenda_group = strip_quotes(V.as_sv());
}
attribute ::= ACTIVATION_GROUP STRING(V). {
    ctx->current_rule.activation_group = strip_quotes(V.as_sv());
}
attribute ::= TIMER INTEGER(V1). {
    ctx->current_rule.timer.emplace();
    ctx->current_rule.timer->initial_delay = parse_int(ctx, V1);
}
attribute ::= TIMER INTEGER(V1) COMMA INTEGER(V2). {
    ctx->current_rule.timer.emplace();
    ctx->current_rule.timer->initial_delay = parse_int(ctx, V1);
    ctx->current_rule.timer->repeat_interval = parse_int(ctx, V2);
}
attribute ::= NO_LOOP. {
    ctx->current_rule.no_loop = true;
}
attribute ::= LOCK_ON_ACTIVE. {
    ctx->current_rule.lock_on_active = true;
}
attribute ::= ENABLED TRUE. {
    ctx->current_rule.enabled = true;
}
attribute ::= ENABLED FALSE. {
    ctx->current_rule.enabled = false;
}
attribute ::= AUTO_FOCUS TRUE. {
    ctx->current_rule.auto_focus = true;
}
attribute ::= AUTO_FOCUS FALSE. {
    ctx->current_rule.auto_focus = false;
}
attribute ::= DURATION_KW INTEGER(V). {
    ctx->current_rule.duration = parse_int(ctx, V);
}

// --- When block ---
when_block ::= WHEN.
when_block ::= WHEN lhs.

// --- LHS ---
lhs ::= and_block(B). {
    ctx->current_condition_groups.push_back(std::move(*B));
    delete B;
}
lhs ::= lhs OR and_block(B). {
    ctx->current_condition_groups.push_back(std::move(*B));
    delete B;
}

// --- And block ---
and_block(A) ::= pattern(P). {
    A = new std::vector<ParsedPattern>();
    A->push_back(std::move(*P));
    delete P;
}
and_block(A) ::= and_block(B) pattern(P). {
    A = B;
    A->push_back(std::move(*P));
    delete P;
}
// Parenthesized and block
and_block(A) ::= LPAREN and_block(B) RPAREN. {
    A = B;
}

// --- Pattern with optional binding ---
pattern(A) ::= opt_binding(B) pattern_body(P). {
    A = P;
    if (B) { A->binding = *B; delete B; }
}

opt_binding(A) ::= . { A = nullptr; }
opt_binding(A) ::= VARIABLE(V) COLON. {
    A = new std::string(V.as_string());
}

// --- Pattern body ---
%type pattern_body { ParsedPattern* }
%destructor pattern_body { delete $$; }

pattern_body(A) ::= standard_pattern(P). { A = P; }
pattern_body(A) ::= not_pattern(P). { A = P; }
pattern_body(A) ::= exists_pattern(P). { A = P; }
pattern_body(A) ::= forall_pattern(P). { A = P; }
pattern_body(A) ::= eval_pattern(P). { A = P; }
pattern_body(A) ::= query_call_pattern(P). { A = P; }

// --- Standard pattern: FactType(constraints) opt_window opt_from ---
%type standard_pattern { ParsedPattern* }
%destructor standard_pattern { delete $$; }

standard_pattern(A) ::= qualified_name(N) opt_pattern_constraints(C) opt_window_decl(W) opt_from_clause(F). {
    A = new ParsedPattern();
    A->type = PatternType::STANDARD;
    A->fact_type = *N;
    if (C) { A->constraint_root.reset(C); }
    if (W) { A->window_info = *W; delete W; }
    if (F) { A->source = std::move(*F); delete F; }
    delete N;
}

// --- Optional Sliding Window ---
%type opt_window_decl { ParsedWindow* }
%destructor opt_window_decl { delete $$; }

opt_window_decl(A) ::= . { A = nullptr; }
opt_window_decl(A) ::= OVER WINDOW COLON TIME LPAREN DURATION(D) RPAREN. {
    A = new ParsedWindow{WindowType::TIME, parse_duration_ms(ctx, D)};
}
opt_window_decl(A) ::= OVER WINDOW COLON TIME LPAREN INTEGER(I) RPAREN. {
    A = new ParsedWindow{WindowType::TIME, parse_int(ctx, I)};
}
opt_window_decl(A) ::= OVER WINDOW COLON LENGTH LPAREN INTEGER(L) RPAREN. {
    A = new ParsedWindow{WindowType::LENGTH, parse_int(ctx, L)};
}

// --- Optional pattern constraints ---
%type opt_pattern_constraints { ConstraintNode* }
%destructor opt_pattern_constraints { delete $$; }

opt_pattern_constraints(A) ::= . { A = nullptr; }
opt_pattern_constraints(A) ::= LPAREN RPAREN. { A = nullptr; }
opt_pattern_constraints(A) ::= LPAREN constraint_expr(E) RPAREN. { A = E; }

// --- Not pattern ---
%type not_pattern { ParsedPattern* }
%destructor not_pattern { delete $$; }

not_pattern(A) ::= NOT LPAREN pattern(P) RPAREN. {
    A = new ParsedPattern();
    A->type = PatternType::NOT;
    A->nested_patterns.push_back(std::move(*P));
    delete P;
}
not_pattern(A) ::= NOT standard_pattern(P). {
    A = new ParsedPattern();
    A->type = PatternType::NOT;
    A->nested_patterns.push_back(std::move(*P));
    delete P;
}

// --- Exists pattern ---
%type exists_pattern { ParsedPattern* }
%destructor exists_pattern { delete $$; }

exists_pattern(A) ::= EXISTS LPAREN pattern(P) RPAREN. {
    A = new ParsedPattern();
    A->type = PatternType::EXISTS;
    A->nested_patterns.push_back(std::move(*P));
    delete P;
}
exists_pattern(A) ::= EXISTS standard_pattern(P). {
    A = new ParsedPattern();
    A->type = PatternType::EXISTS;
    A->nested_patterns.push_back(std::move(*P));
    delete P;
}

// --- Forall pattern ---
%type forall_pattern { ParsedPattern* }
%destructor forall_pattern { delete $$; }

forall_pattern(A) ::= FORALL LPAREN pattern_list(L) RPAREN. {
    A = new ParsedPattern();
    A->type = PatternType::FORALL;
    A->forall_info.emplace();
    A->forall_info->patterns = std::move(*L);
    delete L;
}

pattern_list(A) ::= pattern(P). {
    A = new std::vector<ParsedPattern>();
    A->push_back(std::move(*P));
    delete P;
}
pattern_list(A) ::= pattern_list(B) pattern(P). {
    A = B;
    A->push_back(std::move(*P));
    delete P;
}
pattern_list(A) ::= pattern_list(B) COMMA pattern(P). {
    A = B;
    A->push_back(std::move(*P));
    delete P;
}

// --- Eval pattern ---
%type eval_pattern { ParsedPattern* }
%destructor eval_pattern { delete $$; }

// EVAL_BODY carries a parsed expression owned by the parser context.
eval_pattern(A) ::= EVAL(E) EVAL_BODY(B). {
    A = new ParsedPattern();
    A->type = PatternType::EVAL;
    A->pos = {ctx->source_name, E.line, E.column};
    A->eval = std::move(ctx->eval_bodies[B.payload_index]);
}

// --- Query call pattern ---
%type query_call_pattern { ParsedPattern* }
%destructor query_call_pattern { delete $$; }

query_call_pattern(A) ::= STRING(N) LPAREN query_call_args(ARGS) RPAREN. {
    A = new ParsedPattern();
    A->type = PatternType::QUERY_CALL;
    ParsedQueryCall call;
    call.query_name = strip_quotes(N.as_sv());
    call.arguments = std::move(*ARGS);
    A->source = std::move(call);
    delete ARGS;
}

%type query_call_args { std::vector<std::string>* }
%destructor query_call_args { delete $$; }

query_call_args(A) ::= . { A = new std::vector<std::string>(); }
query_call_args(A) ::= query_call_args_inner(B). { A = B; }
query_call_args(A) ::= query_call_args_inner(B) SEMICOLON. { A = B; }

%type query_call_args_inner { std::vector<std::string>* }
%destructor query_call_args_inner { delete $$; }

query_call_args_inner(A) ::= VARIABLE(V). {
    A = new std::vector<std::string>();
    A->push_back(V.as_string());
}
query_call_args_inner(A) ::= query_call_args_inner(B) COMMA VARIABLE(V). {
    A = B;
    A->push_back(V.as_string());
}

// constraint_expr = or_expr
constraint_expr(A) ::= or_expr(E). { A = E; }

// or_expr = and_expr (|| and_expr)*
or_expr(A) ::= and_expr(E). { A = E; }
or_expr(A) ::= or_expr(L) OR_OR and_expr(R). {
    if (L->type == NodeType::OR) {
        A = L;
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    } else {
        A = new ConstraintNode(NodeType::OR);
        A->children.push_back(std::unique_ptr<ConstraintNode>(L));
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    }
}
or_expr(A) ::= or_expr(L) OR and_expr(R). {
    if (L->type == NodeType::OR) { A = L; A->children.emplace_back(R); }
    else { A = new ConstraintNode(NodeType::OR); A->children.emplace_back(L); A->children.emplace_back(R); }
}

// and_expr = constraint_item ((&&|,) constraint_item)*
and_expr(A) ::= constraint_item(E). { A = E; }
and_expr(A) ::= and_expr(L) AND_AND constraint_item(R). {
    if (L->type == NodeType::AND) {
        A = L;
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    } else {
        A = new ConstraintNode(NodeType::AND);
        A->children.push_back(std::unique_ptr<ConstraintNode>(L));
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    }
}
and_expr(A) ::= and_expr(L) COMMA constraint_item(R). {
    if (L->type == NodeType::AND) {
        A = L;
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    } else {
        A = new ConstraintNode(NodeType::AND);
        A->children.push_back(std::unique_ptr<ConstraintNode>(L));
        A->children.push_back(std::unique_ptr<ConstraintNode>(R));
    }
}

// --- Constraint items ---
constraint_item(A) ::= LPAREN or_expr(E) RPAREN. { A = E; }
constraint_item(A) ::= BANG field_ref(F). {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = std::move(*F);
    A->constraint.op = CompareOp::EQ;
    A->constraint.right_literal = false;
    delete F;
}

// Temporal window: within 60s of $e1
constraint_item(A) ::= WITHIN DURATION(D) OF VARIABLE(V). {
    A = new ConstraintNode(NodeType::LEAF);
    ParsedTemporalConstraint tc;
    tc.op = TemporalOp::Within;
    tc.lhs_field = "timestamp";
    tc.rhs = {V.as_string(), "timestamp"};
    tc.window_ms = parse_duration_ms(ctx, D);
    A->constraint.temporal_constraint = tc;
}

// Temporal sequence: field after/before/coincides/during $binding.field
constraint_item(A) ::= field_ref(F) temporal_op(OP) field_ref(R). {
    A = new ConstraintNode(NodeType::LEAF);
    ParsedTemporalConstraint tc;
    tc.op = *OP;
    tc.lhs_field = *F;
    std::string rhs = *R;
    size_t dot_pos = rhs.find('.');
    if (!rhs.empty() && rhs.front() == '$') {
        tc.rhs = {rhs.substr(0, dot_pos),
            dot_pos == std::string::npos ? "this" : rhs.substr(dot_pos + 1)};
    }
    A->constraint.temporal_constraint = tc;
    delete F; delete R; delete OP;
}

%type temporal_op { TemporalOp* }
%destructor temporal_op { delete $$; }

temporal_op(A) ::= AFTER. { A = new TemporalOp(TemporalOp::After); }
temporal_op(A) ::= BEFORE. { A = new TemporalOp(TemporalOp::Before); }
temporal_op(A) ::= COINCIDES. { A = new TemporalOp(TemporalOp::Coincides); }
temporal_op(A) ::= DURING. { A = new TemporalOp(TemporalOp::During); }

// Exact non-negative integer bit-mask predicate.
constraint_item(A) ::= HAS_FLAG LPAREN field_ref(F) COMMA primary_expr_val(V) RPAREN. {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = *F;
    A->constraint.op = CompareOp::HasFlag;
    A->constraint.right_literal = std::move(*V);
    delete F; delete V;
}
constraint_item(A) ::= HAS_FLAG(H) LPAREN field_ref(F) COMMA field_ref(V) RPAREN. {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = *F;
    A->constraint.op = CompareOp::HasFlag;
    if (V->starts_with('$')) {
        auto const dot = V->find('.');
        A->constraint.right_bound_field = rulesforge::ScalarReference{V->substr(0, dot),
            dot == std::string::npos ? "this" : V->substr(dot + 1)};
    } else {
        ctx->add_error(H.line, H.column, "has_flag requires an integer literal or a bound field");
    }
    delete F; delete V;
}

// Comparison operands have already been parsed from the original token stream.
// Simple literals and references retain their direct RETE representation.
constraint_item(A) ::= VARIABLE(VB) COLON field_ref(F) cmp_op(OP) COMPARISON_OPERAND(V). {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint = std::move(ctx->comparison_operands[V.payload_index]);
    A->constraint.field_binding = VB.as_string();
    A->constraint.left_field = std::move(*F);
    A->constraint.op = *OP;
    delete F; delete OP;
}
constraint_item(A) ::= field_ref(F) cmp_op(OP) COMPARISON_OPERAND(V). {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint = std::move(ctx->comparison_operands[V.payload_index]);
    A->constraint.left_field = std::move(*F);
    A->constraint.op = *OP;
    delete F; delete OP;
}

constraint_item(A) ::= field_ref(F) IN LPAREN value_list(VL) RPAREN. {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = *F;
    A->constraint.op = CompareOp::In;
    set_value_list(A->constraint, std::move(*VL));
    delete F; delete VL;
}
constraint_item(A) ::= field_ref(F) NOT IN LPAREN value_list(VL) RPAREN. {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = *F;
    A->constraint.op = CompareOp::NotIn;
    set_value_list(A->constraint, std::move(*VL));
    delete F; delete VL;
}

// Bare field (boolean check): field  →  field == true
constraint_item(A) ::= field_ref(F). {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.left_field = *F;
    A->constraint.op = CompareOp::EQ;
    A->constraint.right_literal = true;
    delete F;
}

// Inline binding only: $v : field (pure binding, no filter)
constraint_item(A) ::= VARIABLE(VB) COLON field_ref(F). {
    A = new ConstraintNode(NodeType::LEAF);
    A->constraint.field_binding = VB.as_string();
    A->constraint.left_field = *F;
    delete F;
}

// Inline binding with cmp: $v : field cmp_op value
// (already covered above)

// --- Comparison operators ---
%type cmp_op { CompareOp* }
%destructor cmp_op { delete $$; }

cmp_op(A) ::= EQ. { A = new CompareOp(CompareOp::EQ); }
cmp_op(A) ::= NE. { A = new CompareOp(CompareOp::NE); }
cmp_op(A) ::= GT. { A = new CompareOp(CompareOp::GT); }
cmp_op(A) ::= LT. { A = new CompareOp(CompareOp::LT); }
cmp_op(A) ::= GE. { A = new CompareOp(CompareOp::GE); }
cmp_op(A) ::= LE. { A = new CompareOp(CompareOp::LE); }
cmp_op(A) ::= CONTAINS. { A = new CompareOp(CompareOp::Contains); }
cmp_op(A) ::= NOT CONTAINS. { A = new CompareOp(CompareOp::NotContains); }
cmp_op(A) ::= CONTAINS_KEY. { A = new CompareOp(CompareOp::ContainsKey); }
cmp_op(A) ::= NOT CONTAINS_KEY. { A = new CompareOp(CompareOp::NotContainsKey); }
cmp_op(A) ::= MATCHES. { A = new CompareOp(CompareOp::Matches); }
cmp_op(A) ::= NOT MATCHES. { A = new CompareOp(CompareOp::NotMatches); }
cmp_op(A) ::= STARTS_WITH. { A = new CompareOp(CompareOp::StartsWith); }
cmp_op(A) ::= ENDS_WITH. { A = new CompareOp(CompareOp::EndsWith); }
cmp_op(A) ::= LENGTH_IS. { A = new CompareOp(CompareOp::LengthIs); }
cmp_op(A) ::= MEMBER_OF. { A = new CompareOp(CompareOp::MemberOf); }
cmp_op(A) ::= NOT MEMBER_OF. { A = new CompareOp(CompareOp::NotMemberOf); }

// --- Field reference (dotted path with optional $var prefix, null-safe, index) ---
%type field_ref { std::string* }
%destructor field_ref { delete $$; }

field_ref(A) ::= IDENTIFIER(N). { A = new std::string(N.as_string()); }
field_ref(A) ::= VARIABLE(V). { A = new std::string(V.as_string()); }
field_ref(A) ::= THIS. { A = new std::string("this"); }
field_ref(A) ::= field_ref(B) DOT IDENTIFIER(N). {
    A = B; A->append("."); A->append(N.as_sv());
}
field_ref(A) ::= field_ref(B) OPTIONAL_DOT IDENTIFIER(N). {
    A = B; A->append("?."); A->append(N.as_sv());
}
field_ref(A) ::= field_ref(B) LBRACKET INTEGER(I) RBRACKET. {
    A = B; A->append("["); A->append(I.as_sv()); A->append("]");
}
field_ref(A) ::= field_ref(B) LBRACKET STRING(S) RBRACKET. {
    A = B; A->append("["); A->append(S.as_sv()); A->append("]");
}

// --- Primary expression value ---
primary_expr_val(A) ::= INTEGER(T). { A = new ConstraintValue(parse_int(ctx, T)); }
primary_expr_val(A) ::= DOUBLE(T). { A = new ConstraintValue(parse_dbl(ctx, T)); }
primary_expr_val(A) ::= STRING(T). { A = new ConstraintValue(decode_literal(ctx, T)); }
primary_expr_val(A) ::= TRUE. { A = new ConstraintValue(true); }
primary_expr_val(A) ::= FALSE. { A = new ConstraintValue(false); }
primary_expr_val(A) ::= NIL. { A = new ConstraintValue(NilValue{}); }
// --- Value list for IN clause ---
list_value(A) ::= primary_expr_val(V). {
    A = new ParsedConstraint::LiteralSyntax(std::move(*V));
    delete V;
}
list_value(A) ::= IDENTIFIER(N) DOT qualified_name(Q). {
    A = new ParsedConstraint::LiteralSyntax(rulesforge::EnumMemberReference{
        N.as_string() + "." + *Q, N.line, N.column});
    delete Q;
}
value_list(A) ::= list_value(V). {
    A = new std::vector<ParsedConstraint::LiteralSyntax>();
    A->push_back(std::move(*V));
    delete V;
}
value_list(A) ::= value_list(B) COMMA list_value(V). {
    A = B;
    A->push_back(std::move(*V));
    delete V;
}

// --- Optional from clause ---
%type opt_from_clause { PatternSource* }
%destructor opt_from_clause { delete $$; }

opt_from_clause(A) ::= . { A = nullptr; }
opt_from_clause(A) ::= from_clause(F). { A = F; }

%type from_clause { PatternSource* }
%destructor from_clause { delete $$; }

// Aggregate function and optional argument are parsed from original tokens.
from_clause(A) ::= FROM ACCUMULATE LPAREN accumulate_src_pat(SP) COMMA
                    AGGREGATE_CALL(C) RPAREN. {
    auto acc = std::move(ctx->aggregate_calls[C.payload_index]);
    acc.source_pattern = std::unique_ptr<ParsedPattern>(SP);
    A = new PatternSource(std::move(acc));
}

// from collect(pattern)
from_clause(A) ::= FROM COLLECT LPAREN pattern(P) RPAREN. {
    auto* acc = new ParsedAccumulate();
    acc->function = "collect";
    acc->source_pattern = std::unique_ptr<ParsedPattern>(P);
    A = new PatternSource(std::move(*acc));
    delete acc;
}

// from unnest($binding.field)
from_clause(A) ::= FROM UNNEST LPAREN field_ref(F) RPAREN. {
    ParsedUnnest u;
    std::string const& src = *F;
    size_t dot_pos = src.find('.');
    if (!src.empty() && src.front() == '$') {
        u.source_binding = src.substr(0, dot_pos);
        u.source_field = dot_pos == std::string::npos ? "this" : src.substr(dot_pos + 1);
    }
    A = new PatternSource(std::move(u));
    delete F;
}


// from entry-point "name"
from_clause(A) ::= FROM ENTRY_POINT STRING(N). {
    A = new PatternSource(strip_quotes(N.as_sv()));
}

// --- Accumulate source pattern ---
accumulate_src_pat(A) ::= opt_binding(B) qualified_name(N) opt_pattern_constraints(C) opt_window_decl(W) opt_accum_source_clause(S). {
    A = new ParsedPattern();
    A->type = PatternType::STANDARD;
    A->fact_type = *N;
    if (B) { A->binding = *B; delete B; }
    if (C) { A->constraint_root.reset(C); }
    if (W) { A->window_info = *W; delete W; }
    if (S) { A->source = std::move(*S); delete S; }
    delete N;
}

%type opt_accum_source_clause { PatternSource* }
%destructor opt_accum_source_clause { delete $$; }

opt_accum_source_clause(A) ::= . { A = nullptr; }
opt_accum_source_clause(A) ::= accum_source_clause(F). { A = F; }

%type accum_source_clause { PatternSource* }
%destructor accum_source_clause { delete $$; }

// Allowed source clauses for accumulate input pattern.
accum_source_clause(A) ::= FROM ENTRY_POINT STRING(N). {
    A = new PatternSource(strip_quotes(N.as_sv()));
}

// ===================================================================
// Query statement
// ===================================================================

query_stmt ::= QUERY(Q) query_name(N) opt_query_params query_lhs END. {
    ctx->current_query.name = *N;
    ctx->current_query.pos = {ctx->source_name, Q.line, Q.column};
    ctx->current_query.source_package = ctx->state.package_name;
    ctx->current_query.source_imports = ctx->state.parsed_imports;
    ctx->state.parsed_queries.push_back(std::move(ctx->current_query));
    ctx->current_query = ParsedQuery{};
    delete N;
}

%type query_name { std::string* }
%destructor query_name { delete $$; }

query_name(A) ::= STRING(T). { A = new std::string(strip_quotes(T.as_sv())); }
query_name(A) ::= IDENTIFIER(T). { A = new std::string(T.as_string()); }

// --- Query parameters ---
opt_query_params ::= .
opt_query_params ::= LPAREN query_param_list RPAREN.

query_param_list ::= .
query_param_list ::= query_param.
query_param_list ::= query_param_list COMMA query_param.

query_param ::= qualified_name(T) VARIABLE(V). {
    ParsedPattern p;
    p.type = PatternType::STANDARD;
    p.fact_type = *T;
    p.binding = V.as_string();
    ctx->current_query.parameter_types.push_back(*T);
    ctx->current_query.parameter_count++;
    ctx->current_query.patterns.push_back(std::move(p));
    delete T;
}

// --- Query LHS (optional patterns before END) ---
query_lhs ::= .
query_lhs ::= query_lhs_patterns.

query_lhs_patterns ::= pattern(P). {
    ctx->current_query.patterns.push_back(std::move(*P));
    delete P;
}
query_lhs_patterns ::= query_lhs_patterns pattern(P). {
    ctx->current_query.patterns.push_back(std::move(*P));
    delete P;
}
