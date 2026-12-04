# RulesForge.Native

The package contains Slate SDK install trees for `windows-x64`, `linux-x64`,
`macos-arm64` and `android-arm64-v8a` under `sdk/`. Each tree includes
`include/rules_forge.h`, the native library, and the Slate package metadata at
`share/slate/RulesForge/pkg.json`.

Use `rulesforge-sdk-manifest.json` in the chosen tree to identify the source
commit, profile, producing workflow and exact upstream SDK versions. Restore
the matching dependencies and import the chosen tree's Slate metadata. Link
the `RulesForge` target and include `rules_forge.h` in your application.
[Native integration guide](https://github.com/qigao/RulesForge/blob/master/docs/DEVELOPMENT_GUIDE.md)

Programs load a provider with the same RulesForge version. Use
`rulesforge_toad` with the matching ToadScript runtime or `rulesforge_quickjs`
with its SaltsUtils runtime dependencies. The release archive and NuGet package
use the same qualified Slate install trees.
[Script Programs](https://github.com/qigao/RulesForge/blob/master/docs/SCRIPT_PROGRAM.md)
