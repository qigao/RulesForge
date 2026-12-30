# RFL 2.0 — language contract and compiler convergence (DSL.1)

Status: **approved direction; target specification, not the syntax accepted by the current release.**
Tracking: [#37](https://github.com/qigao/RulesForge/issues/37).
Review baseline: `1d4c38bae4a3dbb220d6d710e22c3037034e4f36`.
The existing [implementation-aligned guide](dsl.md) remains the current-release reference until the migration is completed. This document is the sole target language contract; update it when an implementation gate exposes a necessary design change.

## 1. Scope and ownership

RFL is a typed declarative rule and event-processing language, not a general-purpose scripting language. DataBind owns external schemas and binding; RFL declarations own internal derived facts. CMeta/Salts own underlying value/type contracts. RETE owns incremental matches, the agenda owns rule activations, MIR consumes expression IR, and Toad executes explicitly bound, bounded computations. The host owns scheduling, clocks, external I/O, delivery and persistence. Neither rules nor Toad exports obtain implicit host capabilities.

One language, one lexer/token contract, one AST and semantic frontend, one expression implementation, one action plan. Delete replaced syntax and runtime paths as callers migrate; no legacy parser, mode flag, aliases, speculative recovery, duplicated validation or fallback interpreter. Necessary boundary checks, overflow checks, quotas, ownership and transaction recovery are production contracts. No independent installed-consumer projects or probe-only CI.

## 2. Lexical contract

* UTF-8 source; identifiers and variable names initially ASCII: `[A-Za-z_][A-Za-z0-9_]*`, variables have exactly one leading dollar sign. Unicode is permitted in strings and comments.
* All keywords and identifiers are case-sensitive. Whitespace, including newlines, is not syntactically significant. Use only `//` line comments and `/* ... */` nonnested block comments; both work everywhere outside strings. Unterminated strings/comments are errors.
* Double-quoted strings only. Decode escapes exactly once: backslash, quote, n/r/t; reject unknown escapes. A quoted dollar-prefixed string is never a binding. Source spans retain original byte offsets, line and column across both LHS and RHS.
* Integer tokens contain digits only; the sign is a unary operator. Check signed int64 bounds including the INT64_MIN magnitude case. Finite double literals use decimal digits with a fractional part or scientific exponent; exponent signs are internal to that token. Reject overflow and non-finite values.
* Duration literals are unsigned integral magnitudes followed immediately by `ms`, `s`, `m`, or `h`; checked conversion to int64 milliseconds. Window sizes/durations are strictly positive. No implicit milliseconds.
* Canonical boolean literals are `true`, `false`; canonical null literal is `nil`. Field/index access is typed; use `?.` for explicit optional propagation, not historical `!.`. Indexes are signed integer or string literals (including negative list indexes as specified below).
* No optional semicolon aliases: simple actions end at their grammar boundary, declarations at their next field or end; commas separate items, not Boolean conjunctions. Formatting is independent of parsing. Reserved words used as external member names require an explicitly quoted string index; do not silently reinterpret tokens.

## 3. Target surface grammar

EBNF conventions: quoted text is terminal syntax, braces are repetition and brackets are optional parts; lexical tokens are uppercase. A quoted brace is a literal brace. The grammar below is a language contract, not generated Lemon input; implementation may left-factor without changing accepted forms.

```ebnf
file           = [ "package" qname ] { import } { declaration | enumeration | rule | query } ;
import         = "import" ( "schema" STRING | qname [ "." "*" ] ) ;
qname          = IDENT { "." IDENT } ;
type           = qname [ "<" type { "," type } ">" ] ;
declaration    = "declare" IDENT { field } "end" ;
field          = IDENT ":" type ;
enumeration    = "enum" IDENT IDENT { "," IDENT } "end" ;

rule           = "rule" STRING { attribute } "when" [ condition ] "then" actions "end" ;
attribute      = "salience" [ "-" ] INTEGER
               | "enabled" boolean | "no-loop" | "lock-on-active"
               | "agenda-group" STRING | "activation-group" STRING
               | "auto-focus" boolean ;
condition      = conjunction { "or" conjunction } ;
conjunction    = element { element } ;
element        = pattern | "not" pattern | "exists" pattern
               | "forall" "(" pattern "," pattern { "," pattern } ")"
               | "eval" "(" expr ")" | query_call ;
pattern        = [ VARIABLE ":" ] type "(" [ constraints ] ")" [ source ] ;
constraints    = binding_constraint { "&&" binding_constraint } [ "&&" expr ] | expr ;
binding_constraint = VARIABLE ":" path ;
source         = window [ entry ] | entry | "from" ( aggregate | collection | unnest ) ;
window         = "over" "window" ":" ( "time" "(" DURATION ")" | "length" "(" INTEGER ")" ) ;
entry          = "from" "entry-point" STRING ;
source_pattern = [ VARIABLE ":" ] qname "(" [ constraints ] ")" [ window ] [ entry ] ;
aggregate      = "accumulate" "(" source_pattern "," agg_fn "(" [ expr ] ")" ")" ;
agg_fn         = "count" | "sum" | "avg" | "min" | "max" ;
collection     = "collect" "(" source_pattern ")" ;
unnest         = "unnest" "(" expr ")" ;

query          = "query" IDENT "(" [ parameters ] ")" "returns" "(" parameters ")" conjunction "end" ;
parameters     = parameter { "," parameter } ;
parameter      = VARIABLE ":" type ;
query_call     = "query" qname "(" [ arguments ] ")" "into" "(" VARIABLE { "," VARIABLE } ")" ;

actions        = { action } ;
action         = "insert" qname assignments | "insertLogical" qname assignments
               | "update" VARIABLE assignments | "retract" VARIABLE
               | "call" STRING "(" [ arguments ] ")" "into" VARIABLE
               | if_action
               | "halt" | "setFocus" "(" STRING ")" ;
if_action      = "if" expr "{" actions "}" [ "else" ( "{" actions "}" | if_action ) ] ;
assignments    = "{" [ assignment { "," assignment } ] "}" ;
assignment     = IDENT "=" expr ;
arguments      = expr { "," expr } ;
boolean        = "true" | "false" ;

expr           = disjunction ;
disjunction    = conjunction_expr { "||" conjunction_expr } ;
conjunction_expr = comparison { "&&" comparison } ;
comparison     = additive [ compare_op additive | "in" "(" arguments ")"
                         | temporal_op additive ] ;
compare_op     = "==" | "!=" | "<" | "<=" | ">" | ">="
               | "contains" | "containsKey" | "matches" | "startsWith"
               | "endsWith" | "lengthIs" ;
temporal_op    = "after" | "before" | "coincides" ;
additive       = multiplicative { ( "+" | "-" ) multiplicative } ;
multiplicative = unary { ( "*" | "/" ) unary } ;
unary          = ( "!" | "-" | "+" ) unary | primary ;
primary        = literal | path | IDENT "(" [ arguments ] ")" | "(" expr ")"
               | "within" DURATION "of" VARIABLE ;
path           = ( IDENT | VARIABLE | "this" )
                 { "." IDENT | "?." IDENT | "[" ( [ "-" ] INTEGER | STRING ) "]" } ;
literal        = INTEGER | DOUBLE | STRING | boolean | "nil" ;
```

Implementation note: source suffix is optional only at its call site; source itself is nonempty. A pattern may start with one or more inline field bindings, joined by &&, followed by one optional Boolean expression. Binding declarations must precede the predicate, refer to a field of the current candidate, and never appear beneath Boolean OR/negation. This keeps Boolean precedence within the shared expression grammar and prevents ambiguous conjunction splitting. The expression grammar is shared by constraints, eval, aggregate arguments, query arguments, assignments and if. The typed resolver distinguishes `Type.Member` enum references from field paths; no string-based heuristic. Built-ins such as `has_flag` use ordinary call expressions, not extra grammar productions.

## 4. Static semantics and evaluation

### Types, names and imports

* Use existing canonical DataBind/CMeta/RFL type descriptors, including int, double, bool, String, named facts, enums and List/Set/Map with checked generic arity. No alternate names created by the migration. Recursively preserve every generic parameter; reject unsupported shapes rather than truncate them.
* External types come only from explicit schema imports. Internal declarations cannot shadow external schema types; duplicate declarations, members, enum variants, attributes and ambiguous imports are errors. Resolve names from the current package and explicit imports; wildcard imports must resolve unambiguously. File and virtual workspace imports have identical resolution/diagnostic rules. Reject import cycles. Internal schema type names must resolve; no unknown-type-as-generic-Object fallback.
* Enum variants are explicitly qualified (e.g. `Priority.HIGH`); maintain enum identity at the semantic boundary even if DataBind encoding is a string. Unknown/mismatched enum members fail compilation. Bare uppercase names are not automatically strings.
* Pattern constraints resolve unqualified field names against the current candidate; references outside the candidate use declared variables. A field path is never a string literal. A missing field in an actual sparse value is distinct from an undeclared field in its schema. Unknown fields and statically invalid indexes/types fail compilation. A normal dereference of nil/missing fails the match on LHS; on RHS it is an execution error. Explicit optional access produces nil. Negative list indexes count from the end; out-of-range runtime indexes use the same missing-value rules. A map index is an exact typed key.
* Numeric operators use checked int64 arithmetic for integer +, -, *; division and numeric functions yield finite doubles. Explicit widening from int64 to double is permitted only by the defined expression/assignment typing rules; preserve exact integer comparison when both operands are integers. Narrowing requires an explicit supported conversion or a checked exact assignment where the existing public contract requires it. No truthiness of strings/numbers/containers: Boolean guards must be Boolean. Short-circuit && and ||, and unary ! have one meaning everywhere. Equality with nil is explicit; missing ordinary LHS values do not become matches by negation. Other nil arithmetic/order operations fail unless an optional branch excludes them. Regex patterns and built-in signatures are validated once when statically known.
* Retain the existing native scalar function catalog (floor, ceil, abs, round, sqrt, sin, cos, tan, acos, asin, atan, log, exp, min, max, pow, fmod, pi constant, and typed predicate operations where supported). No %, ^, ternary, arbitrary function name, implicit script call or dynamic evaluation. Unsupported expression forms are compile errors. Quotas include source, AST depth, operations and variables, inherited from current scalar limits until deliberately changed. MIR compilation consumes typed IR; the compiler does not generate expression source text.

### Matching, scope and agenda

Adjacent LHS patterns are relational AND; `or` separates complete conjunctions. OR within a scalar expression is `||`. No arbitrary nested relational OR in the first target version. `not` succeeds with no matching witness; `exists` succeeds with one or more witnesses but contributes one truth result. Bindings inside not/exists never escape. Forall uses the first pattern as its domain and the remaining conjunction as its required witness; it is vacuously true for an empty domain and exports no inner binding. Inline field bindings are typed read-only values, declared before use, and cannot be fact mutation targets.

All RHS-visible names must be bound compatibly in every OR branch. Compile a common action plan against logical BindingIds with branch-local physical slots; do not overwrite a shared plan with the final branch's positional bindings. Keep branch identity in activation keys: each distinct branch match is an activation (not implicit union deduplication). If consumers need unique business decisions, use explicitly keyed facts and truth maintenance. Deterministic conflict ordering and existing firing budgets apply. Empty when represents one unconditional activation per session initialization. Validate duplicate rule identities and attributes; document and test actual no-loop, focus and activation-group effects. No hidden clock thread, timer callback or asynchronous execution.

### Queries and derived values

Input parameters are typed read-only values. Return columns explicitly name in-scope bindings with declared compatible types; result column order follows returns, not implementation slot order. A query is read-only, operates on current committed working memory, and produces one row per matching tuple. A query call performs a relational join: evaluate inputs in caller scope, bind output columns to fresh caller names, produce zero or more rows. Outputs declared as fact types retain actual fact identity; scalar outputs are read-only. No implicit export of internal query bindings. Reject recursion/cycles, arity mismatch and output collisions before lowering. Parameterized host query and in-rule query use the same typed plan; migrate public callers as needed, not a second execution path.

### RHS and Toad

An action transaction owns insert, insertLogical, update and retract. Only a bound live session fact is a mutation target; collection elements, scalar bindings and script results are not fact handles. Validate target type/field names and assignment compatibility before execution; duplicate assignment fields are errors. Evaluate all assignments against the pre-action state, then apply the single update and propagate RETE. Keep the existing RHS rollback/error contract; nontransactional RETE failure retains the explicit inconsistent-session/reset contract.

Retain bounded if/else for simple conditional fact mutations, not loops or general-purpose computation. A call binds a statically admitted Toad export with typed argument/result descriptors. No ambient I/O, fact handles or host-function lookup. Results are read-only lexical locals; branch-local results do not escape. Missing binding, wrong arity/type or forbidden capability is a load-time error where statically known; runtime quota/type/field failure rolls back the RHS. Complex calculations, iteration and transformation are Toad responsibilities; multiple fact mutations are expressed as matched rules (e.g. unnest) rather than handing Toad working-memory ownership. Halt and setFocus control the agenda only; preserve documented transaction behavior and qualify by runtime tests.

### CEP, aggregation and truth maintenance

Entry points name caller-fed streams, never files or network sources. Match only retained facts in the named source. Count without an expression counts matching tuples; all other supported aggregate functions require exactly one typed argument. count returns int; sum preserves integer exactness when its argument is integer, avg returns double; min/max preserve numeric argument type. Empty count/sum yield zero; empty avg/min/max yield no aggregate value/match (not a fabricated zero). Aggregate and collected bindings are read-only; Number() is an aggregate pattern yielding its scalar value; List<T>() from collect yields an ordered collection of matching typed values. Unnest yields elements, not new working-memory fact identities. Reject incompatible pattern/result types.

Time windows are evaluated on event timestamps using the session's explicit watermark, not machine wall time; target interval is (watermark - duration, watermark], with future events not included until eligible. Length windows use latest admitted matching facts in deterministic session ingestion order, with explicit tie identity. Use existing continuous-session admission/late-event, bounded retention, deduplication and acknowledgement contracts. Stateful time-window evaluation must have an explicit caller-supplied evaluation clock or reject unsupported use. Temporal comparison of point timestamps uses after (>), before (<), coincides (==); within D of $e is absolute timestamp distance <= D relative to current candidate event and the bound event. Both timestamps are required and typed. No ambiguous point-timestamp during operator. Aggregate membership changes, expiration and retraction must propagate match changes and retract unsupported logical facts; multiple independent justifications keep logical facts alive. Do not promise external exactly-once delivery or persistence. Prove boundary cases and deterministic replay under the actual continuous session API before advertising this contract.

#### Grouped windows

In a continuous session, append `group_by(max_groups, field[, field...])` to
`count()`, `sum(expr)`, `avg(expr)`, `min(expr)` or `max(expr)` inside
`accumulate`. Use a single root pattern with a time or length window on
an explicit entry-point source. Joins, nested patterns and other aggregate
forms cannot use this modifier. The positive decimal limit fits uint32.
Choose 1–8 distinct direct String fields. Names `this`, `result`, `value`,
`intValue`, `longValue`, `doubleValue` and `floatValue` are reserved. Declare
a separate result type with `result: double` and the same named String fields.
Invalid declarations fail compilation. See the [example](dsl.md#grouped-example)
for a binding used in an action.

After filtering, each ordered tuple of exact string values has one result
fact. Changing its window replaces its match. A subsequent matching change
can fire again. A length limit applies per tuple, a time window shares the
session watermark. Session retention still applies. Empty groups produce
no result and release their slot. A new live tuple beyond the limit raises
a resource error and the continuous session restores committed operations.
See [state ownership](CONTINUOUS_RULE_ENGINE_DESIGN.md#grouped-window-aggregates).

## 5. Canonical example (target, not executable on baseline)

```rfl
package commerce.pricing
import schema "order.schema"

declare PricingDecision
    orderId: int
    discount: double
    reason: String
end

rule "VIP Discount"
    salience 100
    no-loop
when
    $c: Customer(level == "VIP")
    $o: Order(customerId == $c.id && amount >= 1000)
    not PricingDecision(orderId == $o.id)
then
    call "pricing.calculate"($o.amount, $c.level) into $price
    insert PricingDecision {
        orderId = $o.id,
        discount = $price.discount,
        reason = "VIP"
    }
end

query findOrders($customerId: int) returns ($o: Order)
    $o: Order(customerId == $customerId)
end
```

The example requires Customer/Order in order.schema and an explicitly bound pricing.calculate export; it is illustrative, not a standalone acceptance test. A caller can join `query findOrders($c.id) into ($order)` with other patterns. A continuous rule can bind `$avg: Number() from accumulate(Temperature(sensorId == $s.id) over window:time(60s) from entry-point "temperature", avg(value))` and use `eval($avg > 80)`.

## 6. Removal and migration decisions

| Superseded form | Single target |
| --- | --- |
| import "x.schema" | import schema "x.schema" |
| Optional ;, alternate quote/comment/case variants | Canonical lexical contract above |
| Empty pattern without parentheses | Type() |
| Pattern comma / word and / inner word or | && / logical OR operator |
| Separate eval arithmetic parser | eval using the common expression AST |
| modify/setter translation | update $fact { field = expr } |
| Bare enum names, dollar-prefixed string inference | Qualified enum reference; distinct literal and binding nodes |
| !. | ?. |
| not contains / not matches / not in / memberOf | ! applied to a typed expression; contains with reversed operands for memberOf |
| count(1) | count() |
| Bare millisecond windows | Duration with explicit unit |
| timer / duration rule attributes | Host-scheduled explicit tick/deadline facts; no implicit scheduler |
| during with a point timestamp | Explicit interval comparisons against typed start/end fields |
| RHS for / while / switch / break / continue | Toad computations; declarative match/unnest for repeated fact updates |
| global | Explicit configuration/input facts, derived decision facts, or host-owned state |
| extends | Explicit patterns or typed query composition |
| function declaration/residual token | Statically bound Toad export |
| Rule annotations or typed enum backing syntax with no formal semantics | Remove unsupported forms; do not silently accept metadata |
| Quoted query declaration/call; Type $arg | Identifier query, $arg: Type, explicit returns and into |
| RHS %, ^ and ternary accepted by only one parser | Supported scalar operators / typed Toad call |

This deliberately removes legacy syntactic conveniences instead of maintaining a compatibility dialect. Existing examples, decision table generator, editor templates, docs and formal tests must be migrated in the same implementation change that removes a capability. For timers, annotations, enum backing, globals and inheritance, inventory real callers first; a necessary use case may require a documented contract revision, not a silent fallback.

## Compiler boundaries

Lexer, grammar and parser suites define which syntax is accepted today. Use
one resolution pass to bind names and types before lowering to RETE, scalar
MIR, RHS and queries. Preserve source spans across file, memory, CSV and HTTP
entry points. Using a separate string parser for a lowered expression would
lose the established type and diagnostic boundaries.

Remove older forms only after migrating actual callers and fixtures together.
Procedural actions, timers and other targets in the proposal must keep their
current supported behavior until their replacement is qualified through the
public entry points. The formal tests own individual accept, reject and
runtime cases.

[Lexer](../core/parser/parser/rfl_lexer.re) · [Lemon grammar](../core/parser/parser/rfl_grammar_lemon.y) ·
[Parser tests](../core/parser/tests) · [Original proposal and migration evidence](https://github.com/qigao/RulesForge/blob/84ffabe/docs/rfl-2-language-contract.md)
