# RulesForge 排障记录

历史记录见 [Slate 发布迁移时的交接文档](https://github.com/qigao/RulesForge/blob/84ffabe/HANDOFF.MD)。这里保留当前仍影响排障的触发条件。

- Windows 从干净目录只运行 `script_program_demo.example` 时，宿主目录可能缺少 Toad DLL，bundle 返回 `Plugin: load_failed`。先构建同一目录的 `script_program_test` 目标以部署运行库。完整 CI 构建包含该目标。 [定价 bundle 步骤](docs/DEPLOYMENT.md#run-the-toadscript-pricing-bundle)
- Linux 把 Toad provider 放进独立 bundle 后，运行库不一定在动态加载器搜索路径中。正式恢复脚本为原生 Linux 增加已校验 Toad SDK 的 `lib`。 [恢复入口](slates/scripts/restore-native-sdks.ps1)
- Windows LLVM-MinGW 的 Clang 可能缺少 Wasm 目标。Web Editor 需要 PATH 上带 `wasm-ld` 的 Clang。以前把链接产物写到标准输出时，Chrome 和 TurboWasm 拒绝了字节流。Web Editor 让链接器写入请求独占的临时文件并在加载后清理。 [Web Editor Wasm 实现](web_editor/src/wasm_rhs.cpp)
- CMeta 已加载的插件在 `start` 前被拒绝时可以直接卸载。对 `LOADED` 状态调用 `poll_quiescent` 会返回 `invalid_state`。Program 清理只对 `STOPPING` 状态轮询，维护回归使用真实的非 Toad 插件验证拒绝路径。 [Program 回归](rulesforge/tests/maintenance_program_test.cpp)
