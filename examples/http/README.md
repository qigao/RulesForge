# HTTP example and RulesForge Studio

This example serves the editor, validates RFL and decision tables, and can
execute a trusted Program with a compiled WebAssembly RHS. The server binds
to `127.0.0.1:8080` by default. The native RulesForge SDK ships without it.

## Dependencies

The [example selectors](.env.example) extend the [native SDK set](../../.env.example).

| SDK | Role |
| --- | --- |
| [CHttp 0.2.3](https://github.com/qigao/chttp/releases/tag/v0.2.3) | HTTP server, routes and client for the end-to-end tests |
| [TurboWasm 0.5.1](https://github.com/qigao/turbowasm/releases/tag/v0.5.1) | Runs compiled RHS control flow in the host |
| [TurboDB 0.1.13](https://github.com/qigao/turbodb/releases/tag/v0.1.13) | Required by the published TurboWasm SDK. The example opens no database. |

The normal restore validates Toad's producer metadata without installing the
HTTP SDKs. The example additionally checks the selected CHttp version against
Toad, checks the TurboWasm release and producer dependencies, and verifies
the producer CI run. Keep the three pins together when updating them.

## Run on Windows

Configure the [native build environment](../../README.md#build) and put
a Wasm-capable `clang` and `wasm-ld` on `PATH` for draft compilation.
Run these commands in one PowerShell 7 session from the repository root.

```powershell
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$env:GITHUB_TOKEN = gh auth token
./slates/scripts/restore-native-sdks.ps1 -Rid windows-x64 -Local -HttpExample
slate build --preset http --target rulesforge_web_editor --target web_editor_test
slate test --preset http --filter web_editor_test
slate run --preset http --target rulesforge_web_editor
```

The example uses its pinned versions unless the process selects explicit
versions. With `-Local`, matching entries in the root `.env` take precedence.
The restore exports roots to the process and writes
`build/http-sdk-environment.json` separately from the native SDK receipt.

Open [Studio](http://127.0.0.1:8080/) or request
[`/api/v1/health`](http://127.0.0.1:8080/api/v1/health).
For `/api/v1/rules/execute`, supply both `--program` and `--rhs-wasm`.
See the [pricing example and request format](../../docs/DEPLOYMENT.md#run-the-toadscript-pricing-bundle).
