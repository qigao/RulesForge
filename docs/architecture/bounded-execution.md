# 有界执行与 session 生命周期

全栈预算和取消仍是设计议题。现有 `max_rules` 只限制完成的规则数量，`WHILE` 上限只限制循环体进入次数。两者都不能约束匹配、表达式、原生回调或整个 RHS 的工作量。 [RulesForge #6](https://github.com/qigao/RulesForge/issues/6) · [TurboFlow #73](https://github.com/qigao/turbo-flow/issues/73)

## 选择与代价

执行预算应由同一次 session 调用持有，在匹配、表达式和 RHS 的副作用前设置检查点。这样可以保留现有 RETE、agenda 和事务 owner。按整次调用计步或事后检查时间无法阻止超限更新，强杀线程无法保留事务与资源状态。需要用相同输入测量检查点成本。

取消信号可跨线程提交，session 仍由 owner 操作。deadline 使用单调时钟表达协作边界。预算用 checked subtraction 预留工作，首次停止原因保持稳定。无法证明覆盖的后端或原生调用应在准入时拒绝对应保障。

停止时先完成当前 RHS 的回滚。先前规则已提交的状态仍属于会话，回滚失败的会话只能走既有恢复协议。终态应分别呈现规则预算、步骤预算、取消、deadline 和执行异常，防止宿主错误重试。

## 验证边界

挂接预算前先证明同一会话的重入保护与退出清理，不把跨会话嵌套视为重入。用真实 listener、程序和会话分别验证步骤边界、溢出、匹配中断、RHS 中断和停止后的副作用。针对无法中断的外部调用，准入必须明确支持范围。尚未验证的保证保持内部。 [执行准入 #7](https://github.com/qigao/RulesForge/issues/7) · [历史设计](https://github.com/qigao/RulesForge/blob/84ffabe/docs/architecture/bounded-execution.md)
