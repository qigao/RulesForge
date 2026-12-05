# MIR/JIT 执行设计

规则加载生成不可变的执行计划。会话拥有匹配索引、事实和 RHS 事务。生成代码只借用当前执行帧。MIR 栈难以跨平台展开 C++ 异常，可能分配、抛错或修改业务状态的操作通过 continuation 回到 C++，再由已有事务边界处理。 [RHS 类型与执行帧](../../core/include/execution/rhs_backend_plan.hpp)

标量表达式直接降低到 MIR，以保留 RFL 的整数和缺失值语义。复杂计算通过显式绑定的脚本导出交给 provider。RETE 的索引选择仍由网络构造负责，生成的谓词和字段访问使用已解析的类型。比较新后端时应分开测量规则加载与热执行。 [测量协议](core-ownership-and-dispatch.md#benchmark-snapshot)

## 浏览器 RHS 预编译

锁定的上游 `mir2c` 缺少继续执行所需的 `MIR_SWITCH`。专用生成器复用原生的 RHS 降低，遇到未知指令或存储布局立即失败。定价示例把请求参数和待提交值保存在 JavaScript 中。原生 TurboWasm runner 则由 C++ 会话保有事实事务。两种部署使用由同一规则包生成的产物。 [生成器](../../core/src/execution/rhs_wasm_codegen.cpp) · [浏览器调用](../SCRIPT_PROGRAM.md#browser-rhs-preview)

将完整匹配引擎移植到浏览器还需要相匹配的 wasm32 SDK 与目标数据布局。浏览器 RHS 预编译可以独立交付。 [原始设计及历史测量](https://github.com/qigao/RulesForge/blob/84ffabe/docs/architecture/mir-jit-execution.md)
