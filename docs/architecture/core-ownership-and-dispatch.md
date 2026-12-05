# Core 所有权与执行边界

## 字符串、索引和失败

编译阶段拥有资源与长期字符串，词法、查找和同步计算尽量借用。选择共享的字符串视图和生成的关键字 DFA，依据是专用逐块 SIMD 调用在同一负载更慢。变更借用边界时需检查 AST、索引和已编译字段路径是否会存活过源缓冲区。 [标量程序实现](../../core/parser/src/scalar_program.cpp)

RHS 事务可撤销当前 activation 的变更。匹配传播、批量 flush 和时间推进一旦修改部分网络状态，再发生失败时只能阻止继续使用会话并由 reset 或销毁恢复。两条路径的区分决定调用方能否重试，并决定借用事实必须保留到何时。 [会话回归测试](../../core/test/engine)

## Benchmark snapshot

2026-11-16 Windows LLVM-MinGW 的历史测量比较了 `string_view`、Base `vstr` 和逐块调用公开 SIMD API。在同次测试中，16 字节为 5.712 / 5.952 / 12.638 ns，4096 字节为 102.472 / 101.698 / 2282.194 ns。该结果只支撑当时的字符串路径选择。同机对照、样本和其他指标见原始记录。 [历史样本及其限制](https://github.com/qigao/RulesForge/blob/84ffabe/docs/architecture/core-ownership-and-dispatch.md#benchmark-snapshot)

复测使用 `slate test --preset benchmarks --label benchmark`，保持编译器、SDK、规则输入与计时边界一致。区分编译和重复执行成本，也区分整批规则执行与单次字段读取。基准和配置是当前工作负载的事实源。 [基准目标](../../core/benchmark/module.json)
