# RulesForge

**Embedded PHREAK/RETE rule execution for the Salts ecosystem.**

RulesForge is an embedded rule engine for C and C++ applications. It compiles RFL rule packs, binds native CMeta structs and DataBind schemas into typed facts, evaluates lazy PHREAK segment networks, manages per-group agenda state, and exposes stateful and continuous execution through a public v0.2 C ABI.

Downstream applications consume the `RulesForge` Slate target and the public C header. Start with the
[RulesForge + Toad development guide](docs/DEVELOPMENT_GUIDE.md) to build a DLL
client and deploy your own schema, rules, script modules and native computations.

RulesForge is deliberately not an application server or hidden workflow runtime. The host owns external I/O, scheduling, persistence, and side effects; RulesForge owns rule matching, session facts, agenda execution, queries, event-time state, and bounded continuous-rule coordination.

**Tags:** C 路 C++ 路 RETE 路 rule-engine 路 inference 路 event-time 路 streaming 路 DataBind 路 CMeta 路 embedded-systems

## Built on Salts

RulesForge participates in the [Salts](https://github.com/qigao/salts) ecosystem rather than defining an independent type and data-binding stack.

The SDK restore selects the release set declared in `.env.example`.

| SDK | Release |
| --- | --- |
| SaltsBase | [0.1.17](https://github.com/qigao/salts-base/releases/tag/v0.1.17) |
| CMeta | [0.1.18](https://github.com/qigao/cmeta/releases/tag/v0.1.18) |
| SaltsUtils | [0.1.19](https://github.com/qigao/salts-utils/releases/tag/v0.1.19) |
| SaltsCNet | [0.1.31](https://github.com/qigao/salts-cnet/releases/tag/v0.1.31) |
| CHttp | [0.2.8](https://github.com/qigao/chttp/releases/tag/v0.2.8) *(pending CMeta 0.1.18 rebuild; `web_editor` temporarily excluded from `slate.json`)* |
| Toad | [0.1.6](https://github.com/qigao/ToadScript/releases/tag/v0.1.6) |
| TurboDB | [0.1.15](https://github.com/qigao/turbodb/releases/tag/v0.1.15) |
| TurboWasm | [0.5.1](https://github.com/qigao/turbowasm/releases/tag/v0.5.1) |
| vcpkg-cache | [0.1.9](https://github.com/qigao/vcpkg-cache/releases/tag/v0.1.9) |

SaltsBase supplies system services and parsers. CMeta provides reflection,
CSTL and ACE. SaltsUtils supplies DataBind. CHttp serves
the HTTP API over SaltsCNet. ToadScript executes bound `CALL`
computations. TurboWasm executes compiled RHS modules in the HTTP host, and
its published SDK requires the selected TurboDB release.

## Upstream dependency versions

Restoration verifies release asset sizes and SHA-256 digests. The SaltsBase,
CMeta, SaltsUtils, CHttp, TurboDB, TurboWasm and Toad manifests qualify the
selected dependencies and platform SDKs. The restore checks the producing CI
runs for Toad and TurboWasm.
The shared vcpkg-cache `resolve-release` helper writes a URL/SHA-256 lock to
`build/dependencies`. Its `locked` command restores the selected triplet.
Lemon and re2c use the versioned host-tool packages from that release.

Restore selects versioned destinations and exports verified roots in the
current shell. `build/native-sdk-environment.json` records the roots for IDE
sessions and cross-build host tools. With `restore-native-sdks.ps1 -Local`,
entries in `.env` override matching process values for the supported restore
settings. Settings omitted from `.env` retain their existing process values.
Slate itself gives process values precedence for declared build settings.
CI reads the release selectors from the checkout's `.env.example`, so each
branch qualifies its own SDK set.

The current SDKs publish Slate metadata and use DataBind ABI 15. Upgrade
applications together with the public header, native SDK, providers, and
matching upstream dependencies. [Upgrade from RulesForge 0.1.1](docs/DEPLOYMENT.md#upgrade-from-011)

## What RulesForge owns

RulesForge owns:

- RFL parsing and compiled rule representation;
- RETE matching and agenda execution;
- knowledge bases;
- stateful sessions;
- continuous sessions;
- rule queries;
- event-time and watermark state;
- bounded deduplication, retention, result batching, and replay recovery;
- conversion from bound DataBind values into session-owned facts.

RulesForge does **not** own:

- network transports;
- brokers;
- background event loops;
- arbitrary host-function execution;
- persistence policy;
- external service calls;
- application-side side effects.

That separation keeps the rule engine deterministic and embeddable.

## Public contract

The installed public C API is:

```text
rulesforge/include/rules_forge.h
```

C and C++ applications integrate through this C ABI and the installed RulesForge library. The C++ implementation headers under `core/include` are internal and are not the public compatibility boundary.

## Execution models

### Stateful session

Use a stateful session for finite request/batch evaluation where the host explicitly decides when to fire rules:

```text
create session
  -> insert facts
  -> fire rules
  -> query results
  -> destroy session
```

### Continuous session

Use a continuous session when correctness depends on:

- stable event IDs;
- duplicate rejection;
- named entry points;
- event time and watermarks;
- allowed lateness;
- bounded retained events;
- bounded pending outputs;
- deterministic recovery after a failed step.

```text
create
  -> push event
  -> inspect result
  -> acknowledge
  -> advance watermark
```

A continuous session is caller-driven. It does not create its own thread, queue, broker client, clock thread, or event loop.

For event-time windows with ToadScript, create the session from a script-only
Program using `ruleforge_program_create_continuous_session`.
[Continuous session contract](docs/CONTINUOUS_RULE_ENGINE_DESIGN.md)

## Runnable application scenarios

The [scenario guide](docs/SCENARIOS.md) covers production quality, energy dispatch,
cold-chain screening, production routing, release admission, reconciliation and
service entitlements. Each runs through the public C ABI with schema-bound mock
input, Toad computations, decision persistence and idempotent mock delivery.
The examples provide explicit interpreter/JIT bundles and formal tests.

These scenarios use stateful Programs. Their mock persistence is in memory;
network services and durable databases remain host integrations. Energy dispatch
finds a minimum over 27 discrete plans; the guide explains when a dedicated
optimization solver would be appropriate.

## Typed data ingestion

External JSON, YAML, CSV, XML, and binary values are described by DataBind schema declarations imported by the RFL rule pack.

```text
payload / incremental chunks
  -> structural selection
     JSONPath / YPath / CSVPath / XMLPath
  -> DataBind schema validation and binding
  -> session-owned typed facts
  -> RFL constraints / rules / queries
```

RulesForge treats imported schemas as the authoritative external fact contract. Session insertion APIs do not reload schemas for each fact.

Complete-document and incremental-stream APIs are both supported. Incremental streams are synchronous and designed to be driven from the host's async callbacks; RulesForge itself does not own the async runtime.

See [Data ingestion](docs/DATA_INGESTION.md) for the full API matrix and ownership rules.

## DataBind compatibility boundary

The current build requires:

```text
DataBind >= 3.0.0
DataBind ABI == 15
```

The build selects the exact SDK release. `ruleforge_init()` checks the linked DataBind version and ABI before use.

## Example lifecycle

```c
ruleforge_knowledge_base_t kb = NULL;
if (ruleforge_kb_create(&kb) != RULES_FORGE_OK) {
    return 1;
}

const char *files[] = {"rules/main.rfl"};
const char *search_dirs[] = {"rules"};
if (ruleforge_kb_load_rfl_files(
        kb, files, 1, search_dirs, 1) != RULES_FORGE_OK) {
    ruleforge_kb_destroy(kb);
    return 1;
}
```

Create a session, insert schema-bound facts, fire with an explicit budget, query results, and destroy every owned handle through its matching API.

See [User guide](docs/USER_GUIDE.md) for the complete integration flow.

## Build

Use [Slate 0.1.26](https://github.com/qigao/slates-build/releases/tag/v0.1.26),
Ninja, Python 3.12+, PowerShell 7, GitHub CLI and a C17/C++20 compiler matching
the selected SDK profile. RulesForge v0.2 uses an embedded no-JIT bytecode VM
and typed predicate tables (no runtime JIT dependency).
The `tests` preset enables the formal test suites. The `benchmarks` preset
adds the benchmark suite.

For Windows LLVM-MinGW x64, merge the build settings from `.env.example`
and point `VCPKG_CACHE_REPOSITORY_ROOT` at a clean checkout of the selected tag.
Run the following commands in one PowerShell session and stop on failure.

```powershell
$env:GITHUB_TOKEN = gh auth token
./slates/scripts/restore-native-sdks.ps1 -Rid windows-x64 -Local
slate doctor --preset tests
slate build --preset tests
slate test --preset tests
slate install --preset tests --target RulesForge --target rulesforge_toad `
  --target rulesforge_stream_worker --components runtime,dev --prefix build/stage
slate exec check-installed-sdk -- build/stage --platform windows-x64
```

CI uses the same restore entry for Windows LLVM-MinGW x64, Linux Clang x64,
macOS Clang arm64 and Android arm64. The first three profiles execute the
complete Slate test graph. Android cross-builds and checks installed ELF load
segment alignment. Its runtime requires a separate device test.

### Benchmarks

```powershell
slate test --preset benchmarks --label benchmark
```

The [measurement protocol](docs/architecture/core-ownership-and-dispatch.md#benchmark-snapshot)
explains sample counts, setup costs and the difference between scalar VM warm calls
and a complete Program lifecycle.

## Design principles

- **Host-controlled side effects.** Rules match and mutate facts; external I/O remains outside the engine.
- **Typed external facts.** Schema/DataBind contracts define external data before it enters working memory.
- **Bounded continuous state.** Event retention, deduplication, result queues, replay steps, and firing budgets are explicit.
- **Explicit acknowledgement.** Releasing a result handle is not the same as acknowledging its batch.
- **Deterministic recovery.** Failed continuous steps recover from the last committed state through bounded replay.
- **No hidden runtime.** The host drives scheduling, I/O, event delivery, persistence, and lifecycle.
- **Fail-fast compatibility.** Incompatible DataBind ABI/version combinations fail at initialization.

## Documentation

| Need | Document |
| --- | --- |
| Develop a DLL client with RulesForge + Toad | [Development guide](docs/DEVELOPMENT_GUIDE.md) |
| Integrate the runtime | [User guide](docs/USER_GUIDE.md) |
| Bind JSON/YAML/CSV/XML/binary input | [Data ingestion](docs/DATA_INGESTION.md) |
| Continuous/event-time processing | [Continuous engine](docs/CONTINUOUS_RULE_ENGINE_DESIGN.md) |
| RFL syntax | [DSL reference](docs/dsl.md) |
| Production deployment | [Deployment guide](docs/DEPLOYMENT.md) |
| Try and deploy rules with Wasm and ToadScript | [Studio and TurboWasm](docs/DEPLOYMENT.md#http-execution-with-turbowasm) |
| Run and interpret benchmarks | [Benchmark snapshot](docs/architecture/core-ownership-and-dispatch.md#benchmark-snapshot) |
| Example rule packs | [Examples](examples/README.md) |
| Run seven domain scenarios with mock APIs | [Scenario guide](docs/SCENARIOS.md) |
| C API example | [C API example](examples/README.md) |

---

**Salts provides the systems foundation. SaltsUtils DataBind provides typed external data. RulesForge provides deterministic rule execution.**
