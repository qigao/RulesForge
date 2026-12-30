# Script Programs

A Program binds an immutable RFL/schema snapshot to named ToadScript exports. RETE
selects the activation, a `call` command computes a value, and ordinary RHS
commands update session facts. The host continues to own external I/O.

For a DLL client tutorial and application extension workflow, see the
[development guide](DEVELOPMENT_GUIDE.md). This reference specifies Program
bindings, admission, ownership and generations.

## Browser RHS preview

Extract the browser RHS release archive for the compiled pricing rule and
its JavaScript adapters. The [pricing example](../examples/script_program/BROWSER_RHS.md)
shows how to serve them and call the rule from a page.
[Release assets](DEPLOYMENT.md#release-assets)

To build that archive from source, generate `pricing.wasm` using the Slate
commands in the [pricing bundle guide](DEPLOYMENT.md#run-the-toadscript-pricing-bundle).
Test the module and package it from the repository root. Use the version in
`slate.json`.

```powershell
$wasm = 'out/wasm-toad/rulesforge-tests/program-fixture/pricing.wasm'
$version = (Get-Content -Raw slate.json | ConvertFrom-Json).version
node rulesforge/tests/rhs_wasm_test.mjs $wasm
slate exec package-browser-rhs -- --wasm $wasm --version $version --output-dir out/wasm-toad
```

Pass the downloaded bytes to `instantiateRhs` to get a synchronous
`runRhs(ruleIndex, onRequest)` function.
Indices follow the exact compiled bundle and start at zero. The handler receives
a request kind and the index within that rule. Return a boolean for a condition
and `undefined` after handling a command or scope change. A thrown error stops
the rule and is rethrown to the caller. [WebAssembly JS API](https://www.w3.org/TR/wasm-js-api-2/)

The preview takes a matched `Order` and returns an updated copy with `total` set
to `40`. JavaScript owns browser host callbacks, values and the pending update.
Native RulesForge Programs execute ToadScript through the installed provider.
The browser preview handles RHS requests in JavaScript.
[RHS compilation design](architecture/mir-jit-execution.md#浏览器-rhs-预编译)

## Deployment

Use the same exact SDK restoration entry as the rest of RulesForge, selecting
Toad 0.1.7 through `TOAD_VERSION` and its qualified `TOAD_ROOT`. Base, CMeta,
Utils, CNet, CHttp and cache versions must match the Toad manifest. Slate imports the published SDK metadata. Windows uses `toad_script.dll`.

Install the `rulesforge_toad` target with Slate. A deployment
directory contains its provider DLL/so/dylib, the JSON bundle, RFL, signature
schema and scripts. Referenced paths must resolve inside that directory,
including symlinks; duplicate binding/module names and unknown JSON fields fail.
RFL schema imports are relative to the rule file and resolve within the same
deployment directory.
The provider path names the ToadScript plugin and stays fixed for a Program's lifetime.
Script reload updates source bundles. Deploy the host library and the ToadScript provider
from the same RulesForge build.

Toad is an external runtime dependency alongside Base and Utils, with its own
LICENSE/NOTICE/THIRD_PARTY_NOTICES. The restore entry configures native runtime
paths. A Toad deployment makes the matching runtime libraries available to its
provider. ACE keeps the provider and its dependencies alive until the final
generation scope drains.

For a Windows LLVM-MinGW deployment, the bundle has this shape (the provider
filename differs by platform):

```json
{
  "provider": "rulesforge_toad.dll",
  "rules": "pricing.rfl",
  "signatures": "pricing.schema",
  "modules": [{"name":"pricing","path":"pricing.toad"}],
  "bindings": [{
    "name":"pricing.calculate", "module":"pricing", "function":"calculate",
    "parameters":["double"], "result":"Price"
  }],
  "limits": {
    "source_bytes":4194304, "value_bytes":4194304, "value_nodes":65536,
    "value_depth":64, "steps":100000, "loops":10000, "recursion":100,
    "retained_bytes":134217728, "stack_bytes":1048576, "max_sessions":8
  }
}
```

### ToadScript

Use synchronous `function` declarations for `CALL` exports. For bundles
predating Toad 0.1.6, migrate the declaration and expression syntax, including
`function`, `null`, `!=`, `else if` and `map{...}`.
[Toad 0.1.6 upgrade notes](https://github.com/qigao/ToadScript/releases/tag/v0.1.6)

The provider creates a fresh Toad instance for each CALL. Script globals do
not persist across calls. The bundle schema rejects a `mode` field. Core RFL
scalar expressions run on the embedded bytecode VM independently of Toad.

The provider uses the [Toad 0.1.7 AST interpreter](https://github.com/qigao/ToadScript/releases/tag/v0.1.7).
Rebuild the host and plugins together against one qualified SDK set.
When migrating, integer arithmetic can retain INT64. For a `double` field,
produce a NUMBER explicitly, for example by initializing a counter with
`0.0`. The [tariff example](../examples/service_entitlements/calculations.toad)
keeps bounded integer cents until the final conversion to `double`.

### Keyed results

An optional `state` object on a binding makes its last typed result available
to the next CALL for the same key. For example, for a sensor reporting one
reading at a time, use this binding in the Program descriptor.

```json
{
  "name": "filter.ema", "module": "filters", "function": "ema",
  "parameters": ["string", "string", "double"], "result": "Estimate",
  "state": {"key_parameters": [0, 1], "max_keys": 1024}
}
```

Declare `message Estimate { double value; }` in the signature schema and export
the function from the `filters` module.

```javascript
function ema(device, point, x, previous) {
    if (previous == null) { return map {value: x}; };
    return map {value: 0.5 * x + 0.5 * previous.value};
};
export("ema");
```

The RFL action passes only the declared arguments.

```text
call "filter.ema"($r.device, $r.point, $r.value) into $estimate
```

The provider receives one more argument. It is `null` on first use and the
complete previous result thereafter. For readings 20, 40 and 90 the outputs
are 20, 30 and 60. Calls on another device or point start independently.
Each CALL advances the binding, even if several rules use it for the same
event. Use separate bindings for independent filters.

- `key_parameters` is a nonempty ordered list of distinct zero-based indices
  into the declared parameters. Each must select a `string`. Empty key parts
  fail the step. Tuple components are compared individually.
- `max_keys` is a required positive integer per binding per session. A full
  partition rejects new keys with `RULES_FORGE_ERROR_RESOURCE_LIMIT` while
  existing keys can still be updated. Previous results count toward the next
  call's input limits. Allow space for up to 15 explicit arguments plus state.
- Use `ruleforge_program_create_continuous_session`. Ordinary Program session
  creation fails with `RULES_FORGE_ERROR_SESSION_CREATION_FAILED`. Native
  modules and keyed bindings cannot be combined. Admission checks the export
  arity including the implicit argument. Omitting `state` keeps the original
  contract.

State lives in memory. See [ownership, budgets and replay](CONTINUOUS_RULE_ENGINE_DESIGN.md#keyed-script-results)
for failure and restart behavior.

### Program limits

Every limit is required and positive. The deployment has at most 64 modules,
256 bindings, 16 parameters per binding, 4 MiB per text file and 16 MiB total
bundle/rules/signature/script text. Materialized signature shapes have a combined 65,536-node limit and a depth
limit of 32, including repeated expansion of named types. Values and copied RHS results
are bounded; the accumulated copied result budget applies to the entire RHS, including
results subsequently leaving a lexical scope. No automatic retry or backend switch
occurs. Memory byte accounting is a boundary budget, not a hard process RSS cap.

The signature schema uses DataBind syntax:

```text
schema Pricing [id(1), version(1), byte_order(little)];
message Price { double total; }
```

Parameters and results can be `bool`, `int64`, `uint64` (limited to INT64_MAX),
`double`, `string`, `uuid`, `decimal`, `money`, or a named message. Message fields
can contain supported scalars, messages and lists of supported values.
Nullable fields accept null. Optional/defaulted fields, additional validation
constraints, enums, temporal values, bytes, sets, arbitrary maps, recursive
schemas and dynamic function values are currently rejected at signature loading.
A result record must contain exactly the declared field set with unique keys.
Represent general records using message schemas rather than an untyped map type.

The Toad script uses explicitly admitted named functions:

```text
function calculate(amount) { return map {total: amount + 5}; };
export("calculate");
```

Each invocation starts a new instance. Its globals do not survive the call,
including a call followed by a failed RHS transaction. Arithmetic yielding NUMBER
must declare `double`; no implicit NUMBER-to-int64 or Money conversion occurs.
Money/Decimal are exact transport records, not arbitrary-precision arithmetic.

Programs enable Toad's `TOAD_SCRIPT_MODULE_EXPLICIT_CALLS`. Ambient I/O, imports,
eval, dynamic member invocation, templates, callable rebinding and OOP/generator
forms fail admission. Named script helpers and `list` construction are supported.
Only explicitly configured native module Functions are added to this set. This is a trusted-code
computation boundary, not an untrusted-code sandbox or a hard CPU deadline.
Compilation/initialization and native operations have no promised hard timeout.

### Application-defined native computation

Keeping formulas in scripts remains suitable for script-only bundles. Native
modules add reuse of existing C/C++ calculations without moving fact ownership
out of RETE. Per-call loading would couple execution to mutable paths and break
generation pinning; a generation-owned registry instead uses the existing ACE
scope and Toad lease contracts without a second module ABI or loader framework.

The optional `native_modules` array lists CMeta Plugin DSOs by deployment-relative
path, for example `"native_modules":[{"path":"libmaintenance_math.dll"}]` on
Windows LLVM-MinGW. Omission means no native computation modules; the existing
bundle format remains valid. Paths must stay within the deployment directory,
including symlinks, and duplicate paths are rejected. At most 16 modules are
allowed, subject to Toad's total 256-callback admission limit.

Each candidate generation owns an address-stable CMeta registry and its loaded,
started modules. The provider borrows this registry only through the generation
scope and calls Toad's `toad_script_context_register_plugin()` before compiling
any script module. Each context holds its own leases. Admission and validation
must complete before generation publication; failure releases candidate resources
without changing the currently published generation. Existing sessions pin their
original generation's scripts and native module references. Deploy replacement
DSOs under distinct immutable paths; replacing a file still loaded by the OS is
not a supported reload mechanism.

The owner closes all Toad instances/modules/results/contexts before releasing
the generation scope. Once its sessions are gone, generation drain ends service
borrows, then the native registry stops, quiesces and unloads in reverse order.
No callbacks, queues or payloads escape a synchronous call. Multiple session
owners may invoke the same native DSO concurrently, so these stateless functions
must support concurrent calls. Native code must not retain borrowed arguments,
throw across the C ABI or perform undeclared external side effects. It is trusted
host code: RulesForge cannot enforce purity or roll back its native side effects.

The scalar boundary and conversion rules use the selected Toad SDK. Only passive
scalar Function manifests are admitted; interfaces/aggregates and managed module
lifecycles are rejected. Failed native calls propagate as script/RHS failures,
with existing fact rollback. There is no automatic retry, replacement loader or
alternate implementation. Existing script-only bundles remain the migration and
rollback path; public RulesForge C entry points are unchanged.

## Rules and ownership

```rfl
import schema "order.schema"
rule "Price order"
when
    $order: Order(done == false)
then
    call "pricing.calculate"($order.amount) into $price
    update $order { total = $price.total, done = true }
end
```

`order.schema` declares the input/output Order fields. Binding names are static
quoted strings resolved during Program compilation. Arguments are typed field
references, literals or earlier result values; whole Fact/Token pointers and
implicit fact IDs are rejected. `into` introduces a read-only value visible
after that call in the current block. It cannot shadow another binding or be
used as an UPDATE/RETRACT target. Results in branches or loops do not escape.
Ordinary KB loading rejects CALL because no Program bindings are present.

The adapter borrows arguments only until invocation returns and copies validated
results before resetting the Toad result/instance. Facts remain session-owned.
No JSON round trip occurs on the computation path. Script errors, type failures
and quotas trigger the existing RHS rollback. Previously committed rules are not
rolled back; rollback failure leaves the session inconsistent.

## C entry points

The complete signatures, statuses and ownership rules are in
[`rules_forge.h`](../rulesforge/include/rules_forge.h).
The runnable [`script_program_demo`](../examples/script_program/script_program_demo.cpp)
shows fact insertion, execution and cleanup through these entry points.

```c
ruleforge_program_t program = NULL;
ruleforge_stateful_session_t session = NULL;
ruleforge_status_t status = ruleforge_program_create("deployment/bundle.json", &program);
if (status == RULES_FORGE_OK) {
    status = ruleforge_program_create_session(program, &session);
    if (status == RULES_FORGE_OK) {
        /* Insert facts, fire rules and inspect results using existing APIs. */
        status = ruleforge_session_destroy(session);
        /* A failed destroy preserves ownership; handle it before closing Program. */
    }
    /* close withdraws admission; destroy requires all sessions to be released. */
}
```

Create/use/destroy a Program session and its derived handles on the same thread.
Separate sessions can execute on separate owner threads. Control operations must
be caller-serialized; session creation can overlap reload. Destroy must exclude
all concurrent Program API calls. Same-session execution reentry is rejected.

`program_reload` constructs and validates a complete candidate before ACE
publication. New sessions acquire the new generation; existing sessions keep
their original rules, schema and scripts. Two attached generations are allowed;
a third update returns RESOURCE_LIMIT while both are pinned. Failed candidates
leave the published generation intact. Release old sessions before retrying an
explicit update; no forced migration or eviction occurs.

Close permanently withdraws admission and allows existing sessions to finish.
After releasing their streams and sessions, call `ruleforge_program_close` and
`ruleforge_program_destroy`. A failed destroy retains the Program handle.
Drain releases dependent objects before Plugin leases and unload.

### Event-time windows with Toad

Use `ruleforge_program_create_continuous_session(program, &config, &session)`
with a config initialized by `ruleforge_continuous_config_init`. The function
copies the config and output fact names into a session pinned to the current
Program generation. Use the existing continuous event, watermark, drain and
acknowledgement functions. To deliver an effect, emit a typed request fact and
let the host handle delivery and persistence.

The existing continuous engine may replay committed steps after script failure
or output backpressure. Replay uses the same pinned bindings and fresh Toad
instances. Session creation returns `RULES_FORGE_ERROR_INVALID_ARGUMENT` for a
closed Program, invalid configuration or a bundle containing native modules.
It returns `RULES_FORGE_ERROR_RESOURCE_LIMIT` when the generation's session
capacity is reached. Destroy streams before closing their owner session.
[Continuous input and batch contracts](CONTINUOUS_RULE_ENGINE_DESIGN.md)

## Runnable Scenarios

The [scenario guide](SCENARIOS.md) links seven independent domain examples. Each
contains schema-bound mock responses, RFL policy, a pure Toad computation module,
an executable, a generated bundle and formal tests. They share
only the C API host adapter and mock persistence/delivery protocol.

The business suites check computations through the released provider. These examples create
stateful Program sessions, including the cold-chain length window. The
The Slate test `script_program_test` exercises Toad calls from a Continuous Program
session with event-time windows.
The [maintenance example](../examples/maintenance/README.md) separately shows an
admitted CMeta native module and generation-pinned computation.
