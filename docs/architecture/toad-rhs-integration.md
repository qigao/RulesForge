# Toad RHS 与 ACE 生命周期

## Provider 与写入边界

`CALL` 是同步、类型化的计算。选择显式 provider 的原因是脚本更新需要与规则签名和 schema 作为同一代发布，同时让正在运行的会话继续持有旧代。LHS 字符串谓词缺少所需类型和所有权。把每个脚本编译成独立原生库会把脚本更新绑定到操作系统 loader 和 ABI。 [Program 公开契约](../SCRIPT_PROGRAM.md)

RulesForge 0.1.2 只接纳插件标识为 `rulesforge.toad` 的脚本 provider。保留 ACE 的类型检查和代际生命周期，使 ToadScript 的原生调用、类型和回滚沿用同一条路径。脚本改写时可以保留已有 RFL 绑定名和签名。 [迁移步骤](../DEPLOYMENT.md#upgrade-from-011)

脚本结果从 provider 的借用值转入 RHS 局部值。事实更新交给会话事务，外部 I/O 仍由宿主处理。会话重放可能重新调用脚本，含 `native_modules` 的 bundle 会在连续会话创建时被拒绝。把计算错误和会话回滚错分为可重试的外部操作会重复效果。 [连续会话恢复](../CONTINUOUS_RULE_ENGINE_DESIGN.md#failure-and-recovery)

## 发布代与部署

一个 Program 固定 provider，bundle reload 产生新的规则代。原生 SDK 升级使用完整的匹配闭包重建并重启，再决定是否迁移已有输入。更换 provider 部署路径时，必须验证 loader 的模块身份，覆盖同名已加载模块无法证明换代。 [签名、运行时与部署](../SCRIPT_PROGRAM.md#deployment)

回归用真实 provider、两代会话、失败候选和事务回滚覆盖该边界。脚本语法、配额与值协议由正式测试和公开接口维护。 [Script Program 回归](../../rulesforge/tests/script_program_test.cpp) · [历史设计](https://github.com/qigao/RulesForge/blob/84ffabe/docs/architecture/toad-rhs-integration.md)
