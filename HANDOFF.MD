# RulesForge 排障记录

历史记录见 [Slate 发布迁移时的交接文档](https://github.com/qigao/RulesForge/blob/84ffabe/HANDOFF.MD)。这里保留当前仍影响排障的触发条件。

- Windows 从干净目录只运行 `script_program_demo.example` 时，宿主目录可能缺少 Toad DLL，bundle 返回 `Plugin: load_failed`。先构建同一目录的 `script_program_test` 目标以部署运行库。完整 CI 构建包含该目标。 [定价 bundle 步骤](docs/DEPLOYMENT.md#run-the-toadscript-pricing-bundle)
- Linux 把 Toad provider 放进独立 bundle 后，运行库不一定在动态加载器搜索路径中。正式恢复脚本为原生 Linux 增加已校验 Toad SDK 的 `lib`。 [恢复入口](slates/scripts/restore-native-sdks.ps1)
- Windows LLVM-MinGW 的 Clang 可能缺少 Wasm 目标。HTTP 示例需要 PATH 上带 `wasm-ld` 的 Clang。以前把链接产物写到标准输出时，Chrome 和 TurboWasm 拒绝了字节流。示例让链接器写入请求独占的临时文件并在加载后清理。 [HTTP 示例 Wasm 实现](examples/http/src/wasm_execution.cpp)
- CMeta 已加载的插件在 `start` 前被拒绝时可以直接卸载。对 `LOADED` 状态调用 `poll_quiescent` 会返回 `invalid_state`。Program 清理只对 `STOPPING` 状态轮询，维护回归使用真实的非 Toad 插件验证拒绝路径。 [Program 回归](rulesforge/tests/maintenance_program_test.cpp)
- [Toad 0.1.7](https://github.com/qigao/ToadScript/releases/tag/v0.1.7) 与 TurboWasm 0.5.1 要求 CMeta 0.1.15、SaltsUtils 0.1.16 和 CNet 0.1.29。原先选择 CMeta 0.1.18 会导致恢复失败。按[原生版本清单](.env.example)恢复后重新生成构建图。Windows LLVM-MinGW x64 隔离构建通过 74/74 个正式套件和安装验收。
- HTTP 示例使用 `-HttpExample` 和 `--preset http`。普通恢复只校验 Toad 清单中 CHttp 版本的格式。示例还按[独立版本清单](examples/http/.env.example)核对 CHttp、TurboDB 和 TurboWasm 的精确版本。两种恢复分别写入 `build/native-sdk-environment.json` 和 `build/http-sdk-environment.json`，以免 IDE 误用另一组依赖。 [示例构建与测试](examples/http/README.md)
- Toad 0.1.7 的 AST 解释器可能保留整数结果。升级后若出现 `Field ...: Script value does not match its schema`，核对绑定的返回类型。声明为 `double` 的计数器可从 `0.0` 开始；[计费脚本](examples/service_entitlements/calculations.toad)先完成有界整数运算，最后显式转换。保持绑定层严格校验。`script_program_test` 和两个 `service_entitlements` 套件已覆盖这些场景。
- Windows LLVM-MinGW 的 `asan-ubsan` 程序若启动即退出 `-1073741515`，用所选编译器的 `llvm-objdump -p` 核对导入表。本机缺少 `libclang_rt.asan_dynamic-x86_64.dll` 的搜索路径，将已选 `LLVM_MINGW_ROOT` 下的 `bin` 加入当前进程 PATH 后，五个相关套件通过。TinyTest 的 `check_equal` 会先绑定引用再比较。直接传入临时 optional 内的字段引用可能触发 ASan 的 `stack-use-after-scope`，应让 optional 存活到断言结束。 [回归测试](core/test/api/rfl_types_test.cpp)
- `cmeta_cmeta` 为静态库；Slate 构建共享库 `RulesForge` 时不会自动向外部可执行目标传递 `public.deps` 中的静态库，任何直接调用 `cmeta_*` 反射符号的测试、示例或基准目标须在各自的 `module.json` 中显式列出 `"cmeta_cmeta"`。
- 在 Windows LLVM-MinGW（LLP64）下使用 CMeta 0.1.18 C++20 反射（`<cmeta/data_reflect.h>`）时：`cmeta_reflect_value` 内部各 `cmeta_field(...)` 之间不可加逗号；`int64_t` 字段须使用 `cmeta_data_field(int64_t, field, &cmeta_data_int64, &cmeta_type_int64)`；Windows `<winnt.h>` 定义了 `DELETE` 宏，公共/内部头文件中的枚举成员不得命名为 `DELETE`。
