# RulesForge DSL (RFL) - Implementation-Aligned Guide

This document describes the DSL supported by the current rulesforge/parser and runtime.
If this doc conflicts with code, code wins.

The [RFL 2.0 language contract](rfl-2-language-contract.md) specifies the planned
DSL convergence tracked in issue #37. It is a target specification, not syntax
accepted by this implementation. Use this guide for the current release.


## Toad RHS CALL

Programs bind static names to explicitly admitted Toad exports. Ordinary KB
loading rejects CALL without a Program binding. For example:

```rfl
call "pricing.calculate"($order.amount) into $price
update $order { total = $price.total }
```

Arguments are typed references or literals; whole Facts and implicit IDs are
not accepted. Results are read-only local values, with lexical branch/loop
scopes, and cannot be UPDATE/RETRACT targets. Missing bindings, arity and known
literal-type errors fail loading. Runtime type/field/quota errors roll back the
current RHS. There is no implicit numeric coercion or ambient script I/O.
Deployment, API ownership and supported value shapes are documented in
[Script Programs](SCRIPT_PROGRAM.md).

Primary references:
- `core/parser/parser/rfl_grammar_lemon.y`
- `core/parser/src/rhs_parser.cpp`
- `core/parser/src/semantic_analyzer.cpp`
- `core/parser/src/expression_descriptor.cpp`
- rulesforge/parser tests under `core/parser/tests/`

## 1. File Structure

A file is a sequence of top-level statements:

- `package`
- `import`
- `declare`
- `enum`
- `query`
- `rule`

Comments supported:
- `// ...`
- `-- ...`
- `# ...`
- `/* ... */`

Example:

```rfl
package com.example.rules
import schema "customer.schema"
declare AuditLog
    msg: String
end

rule "Example"
when
    $c: Customer()
then
    insert AuditLog { msg = "hit" }
end
```

Notes:
- Qualified names used by `package`, `import`, and type references may contain segments such as `time`, `length`, and `window`.
- Duration literals supported by the rulesforge/parser are `ms`, `s`, `m`, and `h`.

## 1.1 Import Forms

Standard namespace imports are accepted:

```rfl
import com.example.model.Customer
import com.example.model.*
```

Schema imports are accepted for external input types:

```rfl
import schema "customer.schema"
import schema "orders.schema"
```

RulesForge uses one schema source for external input data:
- JSON, YAML, CSV, XML, and binary payloads must be described by a `.schema` file.
- RFL `declare` is still supported, but it is for internal derived facts inserted by rules or host code.
- A RFL `declare` or `enum` cannot reuse the same short type name as an imported schema type.
- Schema import paths are resolved relative to the RFL file that contains the import, then through configured base directories.
- Standard namespace imports resolve RFL files such as `com.example.Type` -> `com/example/Type.rfl` through configured base directories.

## 1.2 Configuration Facts

Bind a configuration fact in the rule condition to read threshold, collection,
and other inputs supplied by the host. Use host-scheduled tick or deadline
facts for rules that run on a schedule.

## 2. Declarations

`declare` defines an internal fact schema:

```rfl
declare Customer
    id: int
    name: String
    score: double
end
```

Use `declare` for facts produced inside the rule session, for example alerts, decisions, audit rows, or intermediate calculation facts. Do not use it as the schema for external JSON/YAML/CSV/XML/binary input. External input types must come from `import schema "name.schema"`.

External input example:

```rfl
package com.example.pricing

import schema "payments.schema"

declare PricingAudit
    message: String
end

rule "Audit Order"
when
    $order: Order(finalPrice > 0.01)
then
    insert PricingAudit { message = "priced" }
end
```

Here `Order` is defined in `payments.schema`; `PricingAudit` is an internal derived fact.

Built-in `Number` type is available for accumulate results (e.g., `count/sum/avg` output).

Container declaration is supported:

```rfl
declare Basket
    tags: List<String>
    scores: Set<int>
    attrs: Map<String, double>
    owner: Customer
end
```

`List<T>` and `Set<T>` take one type argument. `Map<K, V>` takes two. The
arguments can be parameterized types themselves. For a field declared as
`routes: List<Map<String, List<Status>>>`, `routes[0]["west"][0]` has the
declared enum type `Status`. Use bare `List`, `Set`, or `Map` for an
unparameterized collection.

## 2.1 Enums

`enum` defines a fixed set of named values:

```rfl
enum OrderStatus
    PENDING
    CONFIRMED
    SHIPPED
    DELIVERED
    CANCELLED
end

enum Priority
    LOW
    MEDIUM
    HIGH
end
```

Enum values can be used in constraints and assignments:

```rfl
declare Order
    id: int
    status: OrderStatus
    priority: Priority
end

rule "HighPriorityOrders"
when
    $o: Order(priority == Priority.HIGH && status == OrderStatus.PENDING)
then
    update $o { status = OrderStatus.CONFIRMED }
end
```

Qualify members with their enum type, such as `OrderStatus.PENDING`. Use the
package-qualified type name when needed, such as `catalog.OrderStatus.PENDING`.
Native enum values start at zero in declaration order. Imported DataBind enums
retain their explicit integer values and their exact backing types, such as
`uint8` and `int16`. Trailing commas in declarations are optional.

The compiler resolves member references before publishing rules. A value owns
its canonical type name, exact signed or unsigned integer, and display name.
Comparisons and assignments with declared enum types require compatible types.
In `update`, `insert`, and `insertLogical`, the compiler checks named enum
types through declared list, set, and map arguments, including nested
collections. An indexed source field or a field binding supplies its declared
type to this check. `Object` and unparameterized collection declarations allow
dynamic values in the corresponding positions.

RHS actions check the actual values written to declared named enum slots.
This includes nested collections and values resolved at runtime. A type,
backing range, or storage mismatch fails the RHS and invokes its transaction
rollback. Host fact admission always enforces mandatory strict schema/CMeta
validation.

For host-created facts, supply an `EnumValue` for a named enum field. Use a
`uint64_t` value for `uint64` backing and `int64_t` for every other backing
type. Fact admission checks the canonical type name, storage alternative, and
numeric range against the declaration. These checks also apply to declared
named enum elements of lists and sets and to map keys and values, including
nested collections. Missing fields, `nil`, and empty collections are valid. C
callers can inspect enum fields through `ruleforge_fact_get_field_cmeta`.

## 3. Rule Definition

Basic shape:

```rfl
rule "RuleName"
    // attributes...
when
    // LHS patterns...
then
    // RHS actions...
end
```

### 3.1 Supported Attributes

- `salience <int>`
- `agenda-group "<group>"`
- `activation-group "<group>"`
- `no-loop`
- `lock-on-active`
- `enabled true|false`
- `auto-focus true|false`

## 4. LHS (`when`) Syntax

The engine supports OR groups of AND patterns:

```rfl
when
    $a: A()
    $b: B()
or
    $c: C()
```

### 4.1 Pattern Types

1. Standard pattern:

```rfl
$p: Person(age > 18)
Order()
```

2. `not` pattern:

```rfl
not (Order(status == "paid"))
not Order(status == "paid")
```

3. `exists` pattern:

```rfl
exists (Order(total > 100))
exists Order(total > 100)
```

4. `forall` pattern:

```rfl
forall( $o: Order(), Order(status == "ok") )
```

5. `eval(...)` pattern:

```rfl
eval($a.value > 10 && $b.value < 20)
```

### 4.2 Constraints

Use `&&` for conjunction, `||` for disjunction and `!` for negation.

Inline field binding:

```rfl
Person($n: name && age > 18)
```

### 4.3 Field Reference

Supported field forms:
- `field`
- `$var`
- `$var.field`
- nested: `a.b.c`
- null-safe segment: `a?.b`
- index: `items[0]`, `items[-1]`, `meta["k"]`

Declared record paths are checked through their leaf fields, including indexed
List elements and typed Map keys/values. Invalid dereferences and index kinds
fail during semantic analysis, even in computed comparison, Eval, aggregate
and RHS match-reference operands. OR aliases compare the resolved leaf type,
not the spelling of the path. Explicitly dynamic Object and unparameterized
container values retain their runtime field contracts. Missing values in an
actual fact are distinct from invalid declared paths.

Computed LHS predicates, Eval arguments and aggregate values lower their scalar
variable ordinals to immutable candidate/token-slot access plans during network
construction. The semantic analyzer marks candidate-local references, including
inside NOT/EXISTS and aggregate sources. The executor reads pre-parsed field
paths, not binding-name maps. The same lowered access rule is used by native
MIR predicate helpers; absent earlier token slots never select the candidate.
Direct comparison/index optimizations remain native. Direct and temporal
references are normalized to explicit candidate or outer-slot operands before
MIR generation; hash keys and Unnest source collections use the same parsed
field access plan. A token slot never substitutes the current candidate.
Unnest validates a preceding collection binding and accepts a nested field
path or an inline list alias. Its existing FactList element contract is unchanged.

The semantic analyzer assigns unique lexical declaration BindingIds to named
facts, field aliases, query parameters and caller-local query outputs. Each OR
branch projects its declarations to the common RHS binding order; the compiler
lowers that projection by declaration ID rather than rediscovering names.
Query arguments use the same typed expression and binding layout as other LHS
operands. Each declared return column binds to a fresh name in the caller.

All LHS comparison, temporal, scalar, Eval and aggregate operands carry
a normalized owner-relative path and a lexical declaration ID (or an explicit
current-candidate reference). RETE compilation resolves these IDs through
one branch layout; no predicate or aggregate binding-name maps remain.
Node sharing compares the operand shape and the ordered physical accesses
(depth, owner type and field path), not the declaration numbering. Equivalent
physical predicates may therefore share a node across different rules and queries,
while different owner slots and paths cannot share it accidentally.

### 4.4 Comparison Operators

- `==`, `!=`, `>`, `<`, `>=`, `<=`
- `contains`, `containsKey`, `matches`, `startsWith`, `endsWith`, `lengthIs`
- `in (...)`

`contains` checks a List or Set element. `containsKey` checks a Map key.
A bound collection can appear on the left, as in `Probe($bag.names contains label)`.
Use `!` to negate a predicate, including membership and string matching.

```rfl
Person(!(status in ("inactive", "closed")) && !(name matches "test.*"))
```

Collection lookup uses the storage type of the element or key. The compiler
checks declared element and key types, including named enum identity. A native
FactList uses a positive fact ID for membership. The engine resolves dynamic
values when evaluating the predicate.

### 4.5 Temporal Operators

Supported temporal constraints:

```rfl
timestamp after $e1.timestamp
timestamp before $e1.timestamp
timestamp coincides $e1.timestamp
within 60s of $e1
```

Duration units: `ms`, `s`, `m`, `h`.

### 4.6 `from` Clause

Supported source clauses:

1. `from accumulate(...)`

```rfl
$total: Number() from accumulate(
    $p: Purchase(),
    sum($p.value)
)
```

Accumulate source patterns also support sliding-window declarations:

```rfl
$count: Number() from accumulate(
    Event() over window:length(5),
    count()
)

$recent: Number() from accumulate(
    Event() over window:time(60s),
    count()
)

$recentMs: Number() from accumulate(
    Event() over window:time(50ms),
    count()
)
```

Window notes:
- `over window:length(N)` keeps the latest `N` matching facts.
- Use a positive duration with a unit, such as `over window:time(50ms)`.
- A time window includes event timestamps strictly after the watermark minus the duration
  through the watermark. Continuous ingestion supplies event times. A stateful C++
  session uses an explicit watermark and an integer `timestamp` field.
- `count()` counts matching source facts directly.

<a id="grouped-example"></a>

For one window per device and point, use a continuous session with a single
root aggregate. For example, given a `Reading` with string fields `device`
and `point` and a numeric `value`:

```rfl
declare GroupTotal result: double, device: String, point: String end
declare Alert body: String end
rule "High readings per sensor"
when
    $total: GroupTotal(result >= 3) from accumulate(
        Reading(value > 80) over window:time(60000ms) from entry-point "readings",
        count() group_by(256, device, point))
then
    insert Alert { body = $total.device }
end
```

Replacing `time(60000ms)` with `length(3)` counts the last three matching
arrivals **per tuple**. The group limit is mandatory. See the
[grouping contract](rfl-2-language-contract.md#grouped-windows) for field
restrictions, expiry and capacity errors.

Also supports arithmetic expression in accumulate argument:

```rfl
$total: Number() from accumulate(
    $p: LineItem(),
    sum($p.qty * $p.price)
)
```

2. `List<T>() from collect(pattern)`

```rfl
$items: List<Order>() from collect(Order())
```

The element type must match the collected fact type. Read `$items.result` as an
ordered list of the matching facts. An empty match produces an empty list.
Migrate an untyped collect result or a wrapper record to `List<T>`, using the
source fact type for `T`. The engine uses the existing RETE membership and
exposes its result through the typed `result` field.

3. `from unnest($binding.field)`

```rfl
$item: Item() from unnest($order.items)
```

4. `from entry-point "stream-name"`

```rfl
$e: Event() from entry-point "sensor-stream"
```

For accumulate source pattern, `from entry-point` is also allowed inside source pattern.

`from` does not parse files or network payloads. Bind external data through the
host API before matching it; see [`DATA_INGESTION.md`](./DATA_INGESTION.md).

### 4.7 Query Call Pattern (LHS)

A query call evaluates its arguments in the caller's scope and joins each
matching tuple. The bindings after `into` follow the callee's declared column
order.

```rfl
$p: Person()
query findPerson($p.name) into ($matched, $age)
```

## 5. RHS (`then`) Actions

RHS is parsed directly from the original RFL token stream into the action tree.
The semantic analyzer resolves binding scope and admitted Toad exports from that
tree; the action source is not stored or re-tokenized. Common OR bindings must
have compatible kinds and declared types. Inline field aliases are read-only
values: the terminal's branch-specific access layout selects their actual owner
slot and field path. The semantic binder assigns rule-local BindingIds before
execution. Each terminal holds an indexed layout for common match IDs.
Toad results are owned by the action scope that binds them.
Aggregate results and unnest elements cannot be direct
mutation targets. Every OR branch must
provide any RHS-visible fact binding, and CALL results cannot shadow names in
any branch. RHS assignments and conditions now use the scalar parser directly on the original
RFL tokens, with one owned expression IR for MIR lowering. Eval and native predicate arguments also consume the original token stream and
reuse compiled scalar programs; literal and reference arguments are structured.
An empty eval is invalid. LHS comparison operands now use the same scalar IR;
literals and direct references retain their indexed RETE representation. Computed
constraints are compiled once from original tokens and compared structurally,
not by diagnostic source spelling. Quote dollar-prefixed text to match it literally.
In computed LHS comparison operands, declared lexical bindings take precedence;
a bare `$field` otherwise denotes a field declared by the candidate's schema.
Unknown names and unbound qualified references fail during semantic analysis.
Use escaped backslashes in regex strings, consistent with the scalar string decoder.
Aggregate arguments also use the shared scalar IR, compiled once from original
tokens. Literal and direct field arguments keep their specialized access path;
computed arguments resolve source-local and enclosing lexical bindings without
reparsing source. Unqualified aggregate fields belong to the source fact.
Count and sum of an empty source produce zero. Average, min, and max wait
for a value. A sum over signed integers uses checked 64-bit arithmetic.
Collected facts are ordered by session fact identity.
Signed relational literal tokens remain until the relational grammar is migrated.

### 5.1 Action Types

- `insert Type { ... }`
- `insertLogical Type { ... }`
- `update $var { ... }`
- `retract $var`
- `halt`
- `setFocus("group")`
- `if / else if / else`
- `call "export"(arguments) into $result`

Example:

```rfl
then
    if $o.total > 1000 {
        update $o { tier = "VIP" }
    } else {
        update $o { tier = "STD" }
    }
end
```

### 5.2 Matching Collections and Calling Toad

Bind collection elements in `when` with `from unnest($order.items)` to run an action
once per match. Pass typed fields to a Toad export for complex calculations.
A `call "export"(arguments) into $result` action binds the returned value
within the current action block.

### 5.3 Assignment Value Types

An `update` evaluates and validates every assignment against the fact state at
the start of that action. It applies the prepared values and propagates once
if any field changes. Later actions can read those changes. Each field may
appear only once in an `update`, `insert`, or `insertLogical` assignment list.
Declared field types apply to all three actions. Assigning a double to `int`
or `long` requires an integral value within the signed 64-bit range.

Supported assignment values:
- string literal
- boolean literal (`true` / `false`)
- variable reference (`$v`, `$v.field`)
- numeric/expression value
- registered expression function call, e.g. `max($o.total, 0)`

Numeric RHS assignment literals must fit their representation: integers use
signed 64-bit values and floating literals must be finite doubles. Overflow fails
parsing; it is never retried as an approximate expression.

The native scalar executor provides arithmetic `+ - * /`, scalar comparisons
`== != > < >= <=`, and the `pi` constant. Its shared numeric function vocabulary is:

- unary: `floor ceil abs round sqrt sin cos tan acos asin atan log exp`
- binary: `min max pow fmod`

Core scalar expressions compile to compact register bytecode programs during
loading (no runtime JIT executable pages). They support
short-circuit `&& ||` and unary `!` at the scalar compiler boundary, with the
existing RFL/RHS grammar determining how those forms enter a rule. Binary
arithmetic is left-associative and respects precedence. Signed integer `+ - *`
is exact and checked for overflow; division and numeric functions return doubles.
Non-finite arithmetic and division by zero fail execution and roll back the RHS.
Unsupported functions, including historical `concat`, `to_upper` and `to_lower`,
and wrong argument counts fail loading. There is no alternate evaluator after
failure. Use typed Toad `CALL` bindings for complex application computation.

Each scalar program admits at most 16 KiB of source, 256 operations, 64 variables
and 64 levels of nesting. Field paths are parsed once, values are read only on
executed branches, and repeated variables are cached for that invocation.
Missing LHS fields retain their non-match semantics; present nonnumeric
arithmetic operands fail rather than silently suppressing a match.

An expression failure during nontransactional RETE propagation marks the session
inconsistent. Firing, querying or mutating that session fails until an explicit
reset succeeds; the failed mutation does not promise rollback. RHS expression
failures continue through the existing transaction rollback contract.

### 5.4 Predicate Boundary

Rule conditions use built-in expressions and typed predicates only. The C API
does not register host predicates or dynamically loaded function tables, and
rules cannot invoke external services. The host consumes rule results and owns
all external side effects.

## 5.5 Fact Input Boundary

RulesForge engine sessions accept already constructed facts. External files and payloads must be schema-bound when they enter through the public C API.

### Internal C++ engine behavior

```cpp
#include "runtime/data_source.hpp"

// Add fact object
session->add_data(fact);
session->add_data(DataSource::fact(fact));
```

Current runtime behavior:
- `add_data(DataSource::fact(...))` delegates to `add_fact(...)`
- fact validation uses declarations loaded from RFL internal `declare` or schema imports
- C++ engine runtime is fact-only
- schema-aware C API helpers use `Salts::DataBind` to bind JSON/YAML/CSV/XML/binary payloads into session-owned facts
- the target external fact type must be imported into the KnowledgeBase from `.schema`

These interfaces support the in-tree implementation and tests. Applications,
including C++ applications, use the installed C ABI in `rules_forge.h`.

Complete-document and incremental input APIs are documented in
[`DATA_INGESTION.md`](./DATA_INGESTION.md). Input and file I/O remain host
responsibilities rather than pattern-source behavior.

## 6. Queries

Use an identifier, typed parameters, and one or more typed return columns.

```rfl
query findPerson($name: String) returns ($p: Person, $age: int)
    $p: Person($age: age && name == $name)
end
```

A query reads current working memory. Each matching tuple contributes one row.
Return columns name visible bindings and keep their declared order. Fact
columns retain working-memory identity. Value columns can be read or passed to
another query. Calls must supply matching argument and return arity, and the
compiler rejects recursive query dependencies. For typed collections, query
admission checks list and set elements and map keys and values against the
declared types. Collection values keep their stored element representations.

C hosts call `ruleforge_session_query` with arguments in parameter order. Pass
a null argument array and a count of zero for a parameterless query. An
argument can refer to a live fact, a DataBind value, or a value borrowed from
another query result. Read ordered columns with
`ruleforge_query_result_get_column_name` and `ruleforge_query_result_get_cell`.
`ruleforge_query_value_read` reads scalar content and the size of a collection.
`ruleforge_query_value_get_element` reads collection elements, including map
keys. Destroy the result with `ruleforge_query_result_destroy` after consuming
its borrowed names and values. Returned facts follow their session lifetime.

## 7. Runtime Notes

An update propagates immediately through RETE. Compilation rejects undeclared
types, fields and bindings, and duplicate bindings in the same scope.

## 8. Minimal End-to-End Example

```rfl
package com.shop

declare Order
    id: int
    total: double
    tier: String
end

rule "Tiering"
salience 10
when
    $o: Order(total > 0)
then
    if $o.total >= 1000 {
        update $o { tier = "VIP" }
    } else {
        update $o { tier = "STD" }
    }
end

query VipOrders() returns ($o: Order)
    $o: Order(tier == "VIP")
end
```
