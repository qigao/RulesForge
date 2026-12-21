# RulesForge Deployment Guide

RulesForge is an embedded library. Its CHttp host can serve the editor API and
execute a deployed rule pack over HTTP. The hosting process owns isolation,
scheduling, durable state, and delivery to external systems.

The [HTTP example](../examples/http/README.md) owns the server. Use its
`http` preset to build it separately from the native SDK.

## Build and Package

The supported installed surface is:

- `rulesforge/include/rules_forge.h` for the C ABI;
- the `RulesForge` shared library;
- exported Slate metadata at `share/slate/RulesForge/pkg.json`.

Clients link the exported `RulesForge` target and call the public C
ABI. The current LLVM-MinGW artifact is `libRulesForge.dll` with import library
`libRulesForge.dll.a`; use the matching profile's SDK filenames. The
[development guide](DEVELOPMENT_GUIDE.md#sdk与dll接入) explains the client and
provider deployment boundary.

Build and test with the repository Slate presets. Package the header and binary
from the same build; verify `ruleforge_get_version()` during startup when the
host has a strict version requirement.

### Release assets

GitHub release assets include native SDK archives for Windows LLVM-MinGW x64,
Linux Clang x64, macOS Clang arm64 and Android arm64. Each archive contains
the Slate package metadata and the SDK manifest for its profile.

The `rulesforge-<version>-browser-rhs.zip` asset contains the pricing
`pricing.wasm`, the two JavaScript modules, and instructions for running the
example. Its manifest records the producing source commit and the Wasm digest.
Use `SHA256SUMS` to verify every downloaded archive.
[Browser RHS preview](SCRIPT_PROGRAM.md#browser-rhs-preview)

## Upgrade to 0.2.0

RulesForge 0.2.0 simplifies the public C ABI around native CMeta reflection
and removes `mir-jit` as well as legacy per-type getter and untyped validation modes.
Rebuild native clients against the 0.2.0 `rules_forge.h` header and link the matching
native library and provider.

| Legacy 0.1.x entry point | 0.2.0 entry point |
| --- | --- |
| `ruleforge_kb_load_drl` / `ruleforge_kb_load_drl_files` | `ruleforge_kb_load_rfl` / `ruleforge_kb_load_rfl_files` |
| `ruleforge_session_add_facts` / `ruleforge_session_add_data_bind_object` | `ruleforge_session_insert_encoded`, `ruleforge_session_insert_cmeta`, `ruleforge_session_insert_cmeta_batch`, `ruleforge_session_add_data_bind_value` |
| Per-type `ruleforge_fact_get_field_as_*` getters | `ruleforge_fact_get_cmeta` / `ruleforge_fact_get_field_cmeta` / `ruleforge_fact_get_type_name` |
| `ruleforge_session_set_validation_mode` | Removed (mandatory strict Schema/CMeta type declarations) |
| `ruleforge_continuous_push` | `ruleforge_continuous_push_cmeta`, `ruleforge_continuous_push_encoded`, `ruleforge_continuous_push_encoded_batch` |

## Upgrade from 0.1.1

RulesForge 0.1.2 changes the C ABI and the build metadata. Rebuild native
clients against the 0.1.2 header and link the matching native library and
provider. Keep a separate 0.1.1 deployment with its original dependencies
when rolling back.

| 0.1.1 entry point | 0.1.2 entry point |
| --- | --- |
| `ruleforge_kb_load_drl_file` | `ruleforge_kb_load_drl_files` with a one-element file array |
| Per-format object constructors, serializers, and writers | `ruleforge_data_bind_object_parse`, `ruleforge_data_bind_object_serialize`, and `ruleforge_data_bind_object_write` with the selected format |
| Separate text and binary buffer release functions | `ruleforge_data_bind_buffer_free` |
| Per-format fact ingestion and stream constructors | `ruleforge_session_add_facts`, `ruleforge_data_bind_stream_create`, `ruleforge_continuous_push`, and `ruleforge_continuous_stream_create` with format and selector arguments |
| `ruleforge_session_query` with the session, name and result only | `ruleforge_session_query` with a typed argument array and count. Pass `NULL, 0` for a parameterless query |
| `ruleforge_fact_get_enum_name` | `ruleforge_fact_get_field_as_enum` with a name buffer |

Import `share/slate/RulesForge/pkg.json` for native consumers. Use the current
RFL syntax and [ToadScript declarations](SCRIPT_PROGRAM.md#toadscript) when migrating rule packs.
To migrate a bundle from the retired QuickJS provider, convert its modules to
ToadScript, keep the RFL binding names and signatures, and select the installed
`rulesforge_toad` provider in `bundle.json`.
[Public header](../rulesforge/include/rules_forge.h) · [Data ingestion](DATA_INGESTION.md) ·
[RFL reference](dsl.md) · [ToadScript upgrade](SCRIPT_PROGRAM.md#toadscript)

## Lifecycle

Compile each rule pack into a knowledge base once, including its scalar bytecode
programs, typed predicate tables, CMeta type catalog, and PHREAK segment plan,
before sharing it. Then stop mutating it. Create separate stateful or
continuous sessions for independent workloads. A Program's bundle `provider`
names the installed ToadScript provider for `CALL`.

Never share a mutable session concurrently. Pin a session and its DataBind
streams to one owner thread when using an async framework. Program sessions
must be created, used and destroyed on that thread. See [Script Programs](SCRIPT_PROGRAM.md)
for the native provider and external Toad runtime deployment requirements.

## HTTP execution with TurboWasm

RulesForge compiles RHS control flow directly from `RhsActionPlan` to C and links
the generated C to WebAssembly with Clang and `wasm-ld` (no `mir-jit` / `mir2c`
intermediary). On the server, CHttp receives the request, DataBind binds the input,
and native PHREAK/RETE matches the facts.
TurboWasm runs the RHS control flow and asks the RulesForge host to evaluate
conditions, apply fact operations, and invoke `CALL` exports through CMeta ACE.
A Program with the `rulesforge_toad` provider runs those exports in native
ToadScript. [TurboWasm 0.5.1 SDK](https://github.com/qigao/turbowasm/releases/tag/v0.5.1)

### Run the ToadScript pricing bundle

Restore the [HTTP example SDKs](../examples/http/README.md#run-on-windows) with
`-HttpExample` in the same shell.
This example uses Toad 0.1.7. Put a Wasm-capable `clang` and `wasm-ld` on
`PATH`. The compiler builds the RHS module for `wasm32-unknown-unknown`.
[LLVM WebAssembly linker guide](https://lld.llvm.org/WebAssembly.html)

From the repository root, run these PowerShell commands. Building
`script_program_test` stages the Toad runtime beside the Windows test
executables. The example test stages the provider, bundle, RFL, schemas and
ToadScript files. Use absolute paths because `slate run` starts in the build
directory.

```powershell
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$build = Join-Path $PWD 'out/wasm-toad'
slate build --preset http --build-dir $build --target script_program_test
slate test --preset http --build-dir $build --filter script_program_demo.example

$pack = Join-Path $build 'rulesforge-tests/program-fixture'
$bundle = Join-Path $pack 'bundle.json'
$generated = Join-Path $pack 'pricing.c'
$wasm = Join-Path $pack 'pricing.wasm'
slate run --preset http --build-dir $build --target rhs_wasm_compile -- $bundle $generated
slate exec rhs-wasm-clang -- $generated -o $wasm
slate run --preset http --build-dir $build --target rulesforge_web_editor -- --program $bundle --rhs-wasm $wasm
```

The server checks the module's RHS control-flow fingerprint against the Program
before listening. Keep the bundle and Wasm together as deployment artifacts.
The HTTP host accepts the bundled script exports and rejects native script
extensions declared in `native_modules`.

From a second terminal, call the running server. The pricing rule first adds
5 to the amount with `pricing.calculate`, then doubles the result with
`tax.calculate`. [Pricing script](../rulesforge/tests/fixtures/program/pricing.toad)
[Tax script](../rulesforge/tests/fixtures/program/tax.toad)

```powershell
$body = '{"facts":[{"type":"Order","fields":{"amount":15,"total":0,"done":false}}]}'
Invoke-RestMethod -Method Post -Uri 'http://127.0.0.1:8080/api/v1/rules/execute' `
  -ContentType 'application/json' -Body $body | ConvertTo-Json -Depth 8
```

The result contains one firing and the updated Order.

```json
{"fired":1,"facts":[{"id":1,"type":"Order","fields":{"amount":15,"done":true,"total":40}}]}
```

The response contains `fired` and a `facts` snapshot. Each fact has `id`, `type`
and `fields`. Input facts bind through their imported DataBind schemas. Output
uses JSON scalars and arrays, `{key,value}` entries for typed maps, and strings
for UUIDs, temporal values other than durations, decimals, big integers, money,
enums and bytes. Durations use milliseconds. Fact references use live snapshot
IDs and `null` for unavailable references.

Each request owns one stateful session and one Wasm instance on a CHttp worker.
The deployed module and Program outlive active requests and are released after
server drain. The server caps input at 256 facts, execution at 1,000 fired rules
and 1,000,000 Wasm fuel units per RHS, and output at 2 MiB. Invalid input returns
400, input fact overflow returns 413, and a trapped, failed or over-budget
execution returns 422. A failed request discards its working memory after normal
RHS rollback. Only successful requests publish a snapshot.

Supply both server paths to register the execution route. With just one path or
an incompatible artifact, server startup fails. The server exposes its editor
routes when started without a deployed execution bundle.

`slate test --preset http --filter web_editor_test` stages the pricing fixture
under `<build-dir>/web-editor-tests/wasm`. The checked-in Wasm is generated from
the test suite's own bundle through the same C-to-Wasm build. The HTTP suite
also compiles fresh drafts and uses the Wasm compiler on `PATH`.

### Try a draft in RulesForge Studio

Start the editor server with a Wasm-capable `clang` and `wasm-ld` on its
`PATH`.

```text
slate run --preset http --target rulesforge_web_editor
```

Open `http://127.0.0.1:8080/`, edit an RFL file or decision table, and click
**Try draft** or press **Ctrl+Shift+Enter**. Templates load example inputs.
Edit those inputs under **Test facts and results** to check another case.
The panel shows the number of firings, the final fact snapshot, or the
diagnostic for the failed trial.

`POST /api/v1/rules/try` accepts exactly one of `source` or `csv`, the optional
`source_name`, `rfl_files` and `schemas` from the validation request, and a
required `facts` array. Each fact includes `type` and `fields`. Add
`"entry_point":"payments"`, for example, to insert the fact into a named entry
point. For time windows, set the event's integer `event_time_ms`. The trial
advances the watermark to the latest supplied event timestamp before firing.
Imported schema types use DataBind. RFL declarations accept JSON
scalars, arrays for lists, and objects for string-keyed maps. The response uses
the same `fired` and `facts` fields as deployed execution.

The editor sends its current buffers, including unsaved files. Each request
publishes a private KnowledgeBase and compiles its RHS plan to C and then
WebAssembly. The CHttp worker owns the compiler process, temporary output
file, stateful session and TurboWasm instance. Reading the Wasm takes ownership
of the bytes and releases the compiler output file before firing rules.
Drafts that use `CALL` resolve exports from the configured Program through
its ToadScript provider. Use this endpoint within the
trusted rule-authoring environment. The worker discards the draft's working
memory after the request.

The trial shares deployed execution's fact, firing and output limits and
gives Clang ten seconds. Draft compiler diagnostics use HTTP 422, malformed
requests and invalid input use 400, and compiler process failures use 503.

### Edit an RFL draft that calls ToadScript

1. Start Studio with the ToadScript pricing bundle and its Wasm as above.
2. Replace the sample `rules/pricing.rfl` with the
   [pricing rule](../rulesforge/tests/fixtures/program/pricing.rfl).
   Add `rules/order.schema` with the [Order schema](../rulesforge/tests/fixtures/program/order.schema)
   so the relative `import schema "order.schema"` resolves.
3. Change `total = $total` to `total = $total + 1.0` in the rule. In
   **Test facts and results**, enter the JSON array from the `facts` field in
   the previous request and click **Try draft**.

The draft fires once and returns `total: 41`. A request to
`/api/v1/rules/execute` runs the deployed pricing rule and returns `total: 40`.
Studio loads its ToadScript exports from the Program at server
startup. The bundle specifies the export names and DataBind argument and
result types. [Script Programs](SCRIPT_PROGRAM.md#toadscript)

### Run the precompiled RHS in a browser

Use the same pricing Wasm with the JavaScript adapter for a matched Order.
The browser runs the compiled RHS and the JavaScript host supplies the pricing
and tax callbacks. Full fact matching and ToadScript execution use the native
server flow above. [Browser RHS example](SCRIPT_PROGRAM.md#browser-rhs-preview)

## Input Boundary

Treat `.schema` and RFL files as one versioned rule pack. Validate both during
CI using representative JSON/YAML/CSV/XML/binary payloads. Reject a deployment when
schema imports, rule compilation, or sample binding fails.

Choose complete-document APIs for bounded payloads already in memory. Choose
incremental streams for chunked input. The stream API does not provide an event
loop; see [Data ingestion](./DATA_INGESTION.md).

## Capacity and Backpressure

For stateful sessions, bound `fire_all_rules` and the number of inserted facts
at the host boundary. Destroy or explicitly clear sessions according to the
application lifecycle.

Budget rule-loading compilation and generated code separately from per-session
facts. Core expression source/node limits bound individual programs; they are not
a process RSS limit. For Programs, generation-pinned sessions keep their original
code alive until released. Budget for the current and retained retiring generation.

For continuous sessions, configure all capacity fields from expected event and
output rates. A `DRAIN_REQUIRED` result is backpressure: drain before accepting
more input. Acknowledge result batches in order so pending-result capacity is
released.

## Failure Model

- Check every returned status and capture the last error before another API call.
- Treat compilation and schema errors as deployment failures.
- Destroy failed DataBind streams; do not retry them in place.
- After failed rollback or nontransactional network propagation, do not continue
  firing, querying or mutating the inconsistent stateful session. Explicitly reset it
  successfully, or recreate it from authoritative input; reset clears its facts.
- Persist continuous input outside RulesForge when restart recovery is required.
- Do not introduce fallback parsing with a different schema or semantics.

## External Side Effects

Rules filter and derive facts; they do not call external services. Read queries
or continuous output snapshots after a successful commit, then perform side
effects in host code. Use result batch IDs or domain IDs as idempotency keys
when delivery may be retried.

The [scenario host contract](SCENARIOS.md#ownership-and-mock-apis) demonstrates
copying query results before session destruction, atomic mock persistence and
explicit idempotent delivery. Its sink records all decisions, including WAIT;
it does not execute domain commands. Its delivered flags are in-memory state.
Replacing the mock requires a host-owned transaction and delivery contract;
neither RHS rollback nor a successful mock commit establishes durable external
delivery. See [production adapter boundaries](SCENARIOS.md#failure-and-production-adapters).

## Release Verification

- build the installable library and examples from a clean preset;
- run focused rulesforge/parser, engine, C API, DataBind, and continuous tests;
- run the existing formal C API tests, including their C translation units;
- after `slate install`, run `slate exec check-installed-sdk -- <prefix> --platform <slate-platform>`.
  The release workflow checks the installed public header, Slate package identity
  and paths, native library, scripting providers, Toad runtime, its notices
  under `share/Toad`, and stream worker
  before archiving the SDK;
- run every shipped example command;
- validate rule packs and representative payloads in CI;
- verify resource limits with peak-sized inputs;
- run sanitizer builds for changes touching ownership or stream lifecycle;
- record the RulesForge version, rule-pack version, and schema version together.

Record benchmark qualification separately from correctness qualification. The
[dated local snapshot](./architecture/core-ownership-and-dispatch.md#benchmark-snapshot)
includes its workload, sample counts, environment and limits; it does not establish
production throughput or qualify platforms that were not run.

## Related Documents

- [User guide](./USER_GUIDE.md)
- [Runnable scenarios](./SCENARIOS.md)
- [Data ingestion](./DATA_INGESTION.md)
- [Continuous engine](./CONTINUOUS_RULE_ENGINE_DESIGN.md)
- [DSL reference](./dsl.md)
