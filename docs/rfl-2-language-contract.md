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

## 7. Compiler architecture

```text
RFL source / imports / schema workspace
        |
    re2c token stream (exact source spans)
        |
    one RFL AST (Lemon grammar, shared expression productions)
        |
    name/type/scope resolution -> typed semantic IR
        |
        +-- PatternIR -> RETE matching/slot lowering
        +-- ExprIR -> MIR compile (no source reparse)
        +-- ActionIR -> transactional RHS plan, admitted Toad bindings
        +-- QueryIR -> query plan
        |
    immutable Program generation
```

Parse once, analyze once, compile once. Distinguish AST from typed IR and runtime state; each branch can have its own slots without a second RHS compiler. File loader, in-memory workspace, HTTP validation and CSV decision table frontend invoke the same compiler; CSV may translate to canonical RFL with original cell source mapping, not a parallel semantic implementation. Editor highlighting/completion is presentation only. Validation either receives the same admitted script signatures as runtime loading or explicitly reports an unresolved Program binding; it must not claim deployability based only on syntax. Diagnostics include source path, source span and error code. Keep public C ABI ownership explicit; remove obsolete public endpoints only with migrated users and documented release impact.

The merged RFL and DataBind declarations own enum member metadata during
compilation. The resolver copies the canonical type, exact integer, and display
name into each typed literal before MIR generation. Keeping source spellings
through execution would require a runtime lookup and could conflate members of
different enum types. Owning `EnumValue` literals reuse the existing fact slots,
collection keys, and generation lifetime. Migrate bare symbols and integer
comparisons to `Type.Member` and populate native enum fields with typed values. Pair any
compiler rollback with the corresponding rule sources and editor examples.

DataBind owns the validation of imported member values against their exact
backing widths. RulesForge retains those widths with the declarations and
checks native ordinals before storing them. Session validators borrow the
immutable KB declarations when checking incoming named enum fields. Keeping
widths on declarations avoids copying layout metadata into each fact and
keeps admission consistent across single and batched inserts.
[DataBind enum storage contract](https://github.com/qigao/salts-utils/blob/v0.1.16/databind/schema/ENUM_CONTRACT.md)

RFL field declarations own their ordered tree of type arguments. The parser
moves children into the declaration and checks explicit argument counts at
each level. Semantic analysis resolves named enums within that tree. Indexed
paths, collection predicates, OR bindings, and editor metadata use the same
resolved arguments, including both the key and the value of a nested map.
The Lemon stack bounds nesting and reports overflow as a parser error.

Warn and Strict admission borrow the declared collection arguments and the
fact's values during insertion. The validator walks each collection branch
that leads to a named enum and applies the scalar identity and backing check
at the leaf. Recursion consumes one declared type argument at a time. Each
field reports its first mismatching entry, and Strict validates the entire
batch before propagating any fact. DataBind supplies borrowed collection
children to the adapter, which copies each enum into the owning fact value.

RHS assignment analysis uses the source field shape from the shared logical
binding scope or the resolved field path. It compares collection families and
named enum arguments along the declared type tree before publishing a rule.
The compiler and fact validator share the type model's named enum traversal.
Explicit dynamic arguments can defer the corresponding types to execution.

The RHS executor prepares all update assignments against the pre-action fact
state. The session checks proposed values against their declared types before
the executor writes changed fields and propagates once. The same validator
prepares rule-created facts before working-memory insertion and logical
justification. A double assigned to a signed integer must be integral and
in range. The validator borrows the
existing declarations and proposed values for each check. A failure reaches
the RHS transaction owner with the destination field and any nested collection
position. The existing snapshots and insertion records restore earlier changes.

The action tree and MIR plan retain conditional blocks and typed script calls.
Collection fan-out uses rule matches from `unnest`. Host-supplied facts carry
configuration and scheduling events. Rules spell out inherited conditions in
the source, so the knowledge base holds one analyzed rule representation.
Pair any rollback of this migration with the matching rule sources, generated
decision tables, and editor templates.

Time windows keep one membership entry per retained source fact. The session
owns each fact while RETE holds its address and captured timestamp. A watermark
step retracts expired facts before publishing newly eligible entries. Existing
event retention and backpressure limits bound the pending entries. Stateful
callers provide the clock before admitting time-window facts. Advance, retract,
and reset retire memberships on the owning session thread.

RETE uses one accumulator implementation for scalar contributions in both
single and batched propagation. Integer results retain their exact representation
and an empty average or extremum retracts its prior aggregate match.

File and virtual workspace adapters supply source text and normalized source
identity to the same import traversal. The active import chain detects cycles
before deduplication of previously loaded files. DataBind resolves schemas
through the matching storage adapter. All entry points then use one semantic
stage and one KnowledgeBase publisher, including optional Studio verification.
CSV input generates canonical RFL before the shared traversal.

Parameterized queries own a private RETE input for each invocation. The
session retains right-side indexes across calls and retires the temporary
left tokens after copying scalar results. Parameterless queries without
query calls or aggregates share a live RETE root. Both host calls and
rule joins validate the same signature and project the same columns.
Reusing the live root preserves join sharing. A separate evaluator would
duplicate constraint and typing semantics. If retirement fails, the
session retains its scratch storage until reset. Roll back the query
syntax and its native callers together.

Logical predicates keep their tree shape when the compiler cannot partition
the condition into an alpha chain and indexed joins. MIR evaluates a
disjunction once per tuple and preserves short-circuiting. The beta cache
includes the tree shape and physical operands so distinct predicates cannot
share a node accidentally. Unary negation reverses comparison outcomes
after operand resolution, which keeps a missing ordinary field from producing
a match. Pair a rollback of the syntax with the matching sources and generated
decision tables.

## 8. Incremental delivery and acceptance gates

| Gate | Deliverable and meaningful acceptance |
| --- | --- |
| DSL.1 | This target grammar, scope, migration decisions and gate plan; no claim of runtime support. |
| DSL.2 | One token stream and direct action parsing; remove raw CODE_CHUNK/modify translation. Verify strings/comments containing end/modify, literal "$name", token boundaries, escaped strings, minus spacing, exact diagnostic positions. Migrate affected fixtures. |
| DSL.3 | Typed expression AST consumed by RETE/MIR/action/query/aggregate lowering. Verify literal-first arithmetic, precedence, unary INT64_MIN, short circuit, checked overflow, type errors, absence of partial-parse acceptance. Remove redundant lexers/parsers and source round trips. |
| DSL.4 | Typed symbol/field/enum resolution and logical binding IDs. Verify reversed OR slot order, missing or differently typed branch binding, nonescaping quantified bindings, nested generics and duplicate/unknown symbols with real match/RHS outcomes. |
| DSL.5 | Remove procedural RHS, globals, inheritance and obsolete timer/duration syntax after migrating real examples and editor snippets. Verify Toad signature/result, transactional rollback, logical retraction and a representative migrated scenario through public C ABI. |
| DSL.6 | Typed query input/output, aggregation, temporal/window semantics. Verify query join rows/identity, empty aggregates, boundaries, out-of-order/late events, expiration, multiple justifications and replay; retain quotas. |
| DSL.7 | One compiler frontend; verify same workspace, source spans and error outcomes from file/memory/HTTP and CSV-generated canonical RFL. Verify script admission is not bypassed. |
| DSL.8 | Complete migration of examples/docs/formal tests. Delete obsolete paths, aliases and synthetic tests of removed behavior. Existing native CI and relevant scenario suites validate exact head; record any unsupported platform or skipped check. |

Keep each code PR buildable and migrate callers atomically with removals. Do not run native CI merely for this documentation-only gate. Code gates require the existing relevant native CI at the exact PR head; avoid new redundant workflows, installer/consumer projects and tests that only prove a wrapper calls itself. Benchmark existing workloads if compilation/matching behavior changes; record measured results, not speculative speedups.

## 9. Review evidence and limits

Static review on the baseline identified these concrete source sites:

* [Lemon grammar](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/parser/rfl_grammar_lemon.y#L536-L628): raw RHS string reconstruction and modify translation; [value lowering](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/parser/rfl_grammar_lemon.y#L200-L246) infers references from string contents.
* [RFL lexer](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/parser/rfl_lexer.re#L209-L276): raw end/modify scan; signed numeric tokens in normal and RHS lexers.
* [RHS parser](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/src/rhs_parser.cpp#L480-L740) vs [scalar parser](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/src/scalar_program.cpp#L56-L231): conflicting operator and literal handling.
* [Semantic analyzer](https://github.com/qigao/RulesForge/blob/1d4c38bae4a3dbb220d6d710e22c3037034e4f36/core/parser/src/semantic_analyzer.cpp#L339-L359): RHS compilation occurs for each condition group, while compiled_actions is a shared rule member.

These are code-inspection findings, not executed reproductions. DSL.1 changes no parser, runtime, public ABI, tests or CI. Later gates must demonstrate the observed failures and final behavior in the formal test graph.
