# RulesForge 全栈 MIR/JIT 执行架构设计

状态：**Layer 0 / Layer 1 / Layer 2 / Layer 3 全栈 MIR-JIT 已落地并通过 Windows LLVM-MinGW 双 preset 全量验证（2026-11-30）**。本文记录 RulesForge 运行在 MIR/JIT 之上的分层架构、所有权与异常边界、实测基准数据及演进边界。

遵循仓库统一约束：**fail fast，let it fail**；每类执行层只保留唯一后端，不保留解释器回退或运行时后端切换开关；所有性能收益与开销均以正式 benchmark 实测为准，不以推测替代测量。

---

## 1. 全栈 MIR-JIT 执行分层基线（Layer 0 + 1 + 2 + 3 全部落地）

| 执行层 | 当前实现 | 代码证据 | 是否运行在 MIR/JIT |
|---|---|---|---|
| Layer 0：核心 RFL 标量表达式 | `ExpressionDescriptor` → MIR-JIT 原生函数（无解释器回退） | [scalar_program.cpp](../../core/parser/src/scalar_program.cpp)（`MIR_init` / `MIR_gen`） | **是（唯一后端）** |
| Layer 1：Toad Script Program | 移除 bundle `mode` 与 `rf_script_limits::mode`，`provider.cpp` 固定 `TOAD_SCRIPT_EXEC_JIT` | [script_catalog.cpp](../../core/src/script/script_catalog.cpp)、[provider.cpp](../../rulesforge/toad/provider.cpp) | **是（唯一 MIR-JIT 后端）** |
| Layer 2：RHS 控制流与动作调度 | `RhsBackendPlan` 在 KB 级单一 `MIR_context_t` 中编译所有规则的 RHS 控制流（`IF`/`SWITCH`/`FOR`/`WHILE`/`BREAK`/`CONTINUE`/词法作用域）为原生 MIR 函数，`RhsExecutor` 仅保留 continuation / host-request 驱动循环 | [rhs_backend_plan.hpp](../../core/include/execution/rhs_backend_plan.hpp)、[rhs_backend_plan.cpp](../../core/src/execution/rhs_backend_plan.cpp)、[rhs_executor.cpp](../../core/src/execution/rhs_executor.cpp) | **是（唯一 MIR-JIT 后端）** |
| Layer 3：RETE 匹配引擎（Route 3B 深层 MIR-JIT） | `ReteMirPlan` 在 KB 级单一 `MIR_context_t` 中生成：1) 不可变 `FactTypeLayout` 扁平字段槽位与每会话 bump-allocated `FactSlotStore`（O(F+N) 线性合并打包，零逐 fact malloc）；2) 每个 `EntryPointNode` 编译为单一融合原生批量路由函数 `rete_router_<id>`，在 MIR 循环内直接通过 `[slots + slot_id*24]` 求值并输出 `(exit_idx, fact_idx)` 命中数组（配合 `FlatFactBitset` 与扁平 CSR 分发）；3) `HashedJoinNode`/`CrossProductJoinNode`/`NotNode`/`ExistsNode`/`AccumulateNode`/`UnnestNode` 直读槽位 MIR 谓词与标量 f64 算术表达式原生内联；4) `Agenda`/`WorkingMemory`/`retained_dense_`/`FlatHashMap`/`SmallFactIdSet`/`SmallPtrList` 与 `BetaConditionNode` `Int64` 扁平索引消除热路径逐条堆分配；删除旧 C++ 谓词解释器（`check_all_join_conditions`/`check_all_runtime_constraints`/`check_accumulate_result`/`AlphaNode` 运行时解释路径） | [rete_mir_plan.hpp](../../core/include/rete/compiler/rete_mir_plan.hpp)、[rete_mir_plan.cpp](../../core/src/rete/compiler/rete_mir_plan.cpp)、[network_memory.hpp](../../core/include/rete/network_memory.hpp)、[agenda.hpp](../../core/include/runtime/agenda.hpp)、[working_memory.hpp](../../core/include/runtime/working_memory.hpp)、[join.cpp](../../core/src/rete/nodes/join.cpp)、[base.cpp](../../core/src/rete/nodes/base.cpp)、[query.cpp](../../core/src/rete/nodes/query.cpp)、[transform.cpp](../../core/src/rete/nodes/transform.cpp) | **是（唯一 MIR-JIT 后端）** |

### 实测验证与 Benchmark 对比（2026-11-30，Windows LLVM-MinGW x64 Release）

- **全量构建与 CTest（Layer 0–3 Route 3B 全栈生效后）**：
  - `native-release-user`：70/70 非 benchmark CTest 全部通过 + 7/7 benchmark 全部通过；`install-native-release-user` 导出与 [rules_forge.h](../../rulesforge/include/rules_forge.h) 精确 **80/80** 1:1 匹配。
  - `llvm-mingw-x64-release-user`：70/70 非 benchmark CTest + 7/7 benchmark（共 **77/77**，含 `boiler_room_*`、`toad_provider_test`、`script_program_test`、`maintenance_program_test`、7 个业务场景共 15 项测试与 7 个 benchmark）全部通过。
- **关键实测对比（`ctest --preset native-release-user -R fact_rule_benchmark.engine -V`，同频对照组 `decision table parse+compile x100` 为 `10.96 μs` vs `10.76 μs`）**：

| 基准项 | `master 191048c`（Layer 0–2） | Route 3B（Layer 0–3） | 实测提速 / 说明 |
|---|---:|---:|---|
| `decision table parse+compile x100`（对照组） | `10.96 μs/op` | `10.76 μs/op` | 1.02x（同频参考） |
| `fire 1K simple rule` | `579.97 ns/op` (`1.72M/s`) | **`133.61 ns/op`** (`7.48M/s`) | **4.34x** |
| `fire 1K medium rule` | `422.83 ns/op` (`2.36M/s`) | **`84.22 ns/op`** (`11.87M/s`) | **5.02x** |
| `fire 1K complex rule` | `1,205.96 ns/op` (`829K/s`) | **`221.88 ns/op`** (`4.51M/s`) | **5.44x** |
| `fire 1K alpha expression facts` | `987.85 ns/op` (`1.01M/s`) | **`199.25 ns/op`** (`5.02M/s`) | **4.96x** |
| `fire 1K RHS insert facts` | `1,159.47 ns/op` (`862K/s`) | **`505.02 ns/op`** (`1.98M/s`) | **2.30x** |
| `fire 1K facts / 10 rules` | `714.34 ns/op` (`1.40M/s`) | **`171.60 ns/op`** (`5.83M/s`) | **4.16x** |
| `fire 1K facts / 50 rules` | （存在漏发 bug，不可比） | **`444.81 ns/op`** (`2.25M/s`, llvm-mingw) | 较 `222556f`（`854.44 ns`）再提速 **1.92x** |
| `fire 1K facts / 100 rules` | （存在漏发 bug，不可比） | **`933.04 ns/op`** (`1.07M/s`, native) | 较 `222556f`（`1,884.40 ns`）再提速 **2.02x** |
| `fire 100 facts / 1000 rules` | （存在漏发 bug，不可比） | **`7,584.50 ns/op`**（单激活 `~80 ns`） | 较 `222556f`（`11,054 ns`）再提速 **1.46x** |
| `stream 1K insert+fire` | `761.32 ns/op` (`1.31M/s`) | **`233.47 ns/op`** (`4.28M/s`) | **3.26x** |
| `stream 10K insert+fire` | `967.64 ns/op` (`1.03M/s`) | **`255.89 ns/op`** (`3.91M/s`) | **3.78x** |
| `retract 1K facts` | `637.33 ns/op` (`1.57M/s`) | **`219.12 ns/op`** (`4.56M/s`, llvm-mingw) | **2.91x** |
| `retract 10K facts` | `1,901.09 ns/op` (`526K/s`) | **`216.28 ns/op`** (`4.62M/s`, native) | **8.79x**（消除 `O(N²)` 撤回扫描） |
| `create session x10K` | `1,453 ns/op` | **`1,430 ns/op`** | 1.02x（无回退） |
| `build simple KB x100` | `17.62 μs/KB` | `413.70 μs/KB` | 一次性 KB 编译包含 RETE `MIR_init`/`MIR_gen_init`（`opt_level=1`） |

> [!NOTE]
> 关于 `fire 50 / 100 / 500 / 1000 rules`：在 `191048c` 基线中，`EntryPointNode::right_activate_batch` 将共享 `std::vector<Fact*>& facts` 依次传给所有兄弟 `AlphaNode`，而单子节点 `AlphaNode::right_activate_batch` 原地 `facts.resize(write)` 截断了共享输入，导致第 10 条之后的规则实际漏收约 95% 的事实（静默丢激活）。Route 3B 融合 MIR 路由器通过只读输入 + 独立命中缓冲修复了该正确性缺陷，现完整触发全部 ~9,500 次激活（`fire 100 facts / 1000 rules` 为 `11,054 ns/fact`，折合单次激活 `~116 ns`），并已在 [batch_test.cpp](../../core/test/engine/batch_test.cpp) 补充 20 分支回归测试。

- **未验证平台**：Linux（ASan/UBSan/TSan）、macOS、Android ARM64 尚未在本机验证，需在对应 CI runner 上资格化后再宣称跨平台通过。

既有关键平台约束（事实）：
- Windows LLVM-MinGW 下跨 JIT 栈帧展开 C++ 异常会触发 `libunwind` 诊断失败。因此现有 `scalar_program.cpp` 采用 **host-request / continuation 循环**：MIR 原生函数自身绝不抛异常、不跨帧 unwind，仅执行纯计算/分支与不抛错 helper；遇到可能抛错或访问宿主状态的操作时，写入 `Frame::request` 与 `Frame::continuation` 并返回给 C++ 驱动循环执行，完成后重入同一 MIR 函数继续执行。后续所有 MIR 编译层必须严格沿用此协议。

---

## 浏览器 RHS 预编译

`rhs_wasm_compile` 对已部署的 Program bundle 执行原生 RFL 前端和签名校验，在
`MIR_finish_module` 后将 RHS 控制流生成 C。固定规则包在构建机上由 Clang 和 `wasm-ld`
链接，浏览器实例化产出的 Wasm。RHS 使用四个固定宽度的执行槽，生成器按字段映射槽号，
浏览器宿主收到请求类型和索引两个 `i32`。构建示例见 [Script Programs](../SCRIPT_PROGRAM.md#browser-rhs-preview)。

锁定的上游 `mir2c` 缺少 RHS 继续执行所需的 `MIR_SWITCH`。专用生成器处理实际 RHS
指令，遇到新指令或存储布局即报错。RHS 前端与 MIR 降低继续共享。原生构建继续将同一
模块交给 `MIR_gen`，浏览器产物通过独立的显式构建命令发布。回退部署时使用原生 SDK
执行同一 bundle。 [锁定版本的 `mir2c` 实现](https://github.com/vnmakarov/mir/blob/477d820e7b3054980ea1b936ecb2945c0e6465e8/mir2c/mir2c.c)

每次执行的帧由 Wasm 函数持有，返回时失效。每个实例允许一个同步调用，JS 独立持有
宿主请求处理器、参数、结果和待提交状态。回调错误通过失败状态退出 Wasm，桥接层重新
抛出原始错误。浏览器示例将 `UPDATE` 结果暂存在 JS 中，成功返回后由调用方发布。
完整运行时移植仍需 `wasm32` 的 SaltsBase、CMeta 和 SaltsUtils，以及按目标布局生成
标量和 RETE 的 MIR。届时 `RhsExecutor` 可继续拥有会话事实事务。

## 2. 总体目标架构

```mermaid
flowchart LR
    RFL[RFL / DecisionTable / Schema] --> Parse[re2c + Lemon + SemanticAnalyzer]
    Parse --> KB[不可变 KnowledgeBase]
    KB --> MirMod[KB 级 MIR 模块池]
    MirMod --> ExprJIT[Layer 0: 标量表达式 MIR-JIT]
    MirMod --> RhsJIT[Layer 2: RHS 控制流 MIR-JIT]
    MirMod --> ReteJIT[Layer 3: RETE 谓词/布局 MIR-JIT]
    ToadSrc[.toad 脚本] --> ToadJIT[Layer 1: Toad 唯一 MIR-JIT]
    KB --> Session[StatefulSession / ContinuousSession]
    Session --> Driver[C++ Continuation 驱动与事务边界]
    Driver <--> RhsJIT
    Driver <--> ReteJIT
    Driver <--> ExprJIT
    Driver <--> ToadJIT
```

核心所有权不变：
- **不可变编译产物归 `KnowledgeBase` / ACE generation**：MIR 上下文、原生代码指针、字段布局表与 Toad 编译模块均在加载阶段一次性生成并冻结，运行期只读共享。
- **可变工作内存与事务归 `StatefulSession` / `ContinuousSession`**：`FactArena`、`TokenPool`、`Agenda`、TMS、RHS 事务日志与一致性标记完全保留在 C++ owner 中；MIR 生成代码仅借用当前调用帧，不跨调用保存任何 `Fact*` 或 `Session*`。
- **无异常跨 JIT 帧**：所有可能抛出 `std::exception`、`ReteExecutionException`、`SessionInconsistentException` 或 `std::bad_alloc` 的路径全部留在 C++ continuation 驱动层。

---

## 3. 分层设计与取舍

### Layer 1：Toad Script Program 收敛为唯一 MIR-JIT 后端

#### 设计改动
1. **移除 bundle `mode` 选择**：
   - 从 [script_catalog.cpp](../../core/src/script/script_catalog.cpp) 的 `kBundleSchema` 与解析逻辑中删除 `mode` 字段，删除 [script_types.h](../../core/include/script/script_types.h) 的 `rf_script_limits::mode`。
   - [provider.cpp](../../rulesforge/toad/provider.cpp#L104) 固定写入 `options.mode = TOAD_SCRIPT_EXEC_JIT`；编译/实例化失败直接向上传播诊断，禁止回退到 `TOAD_SCRIPT_EXEC_INTERPRETER`。
2. **统一部署包与测试资产**：
   - 历史的场景构建 helper 取消 `foreach(mode interpreter jit)` 双包生成，每个场景仅生成唯一 `bundle.json`。
   - 同步更新 7 个场景测试与 CMake、`boiler_room`、`maintenance`、`script_program`、`toad_provider_test` 及全部文档（[SCRIPT_PROGRAM.md](../SCRIPT_PROGRAM.md)、[SCENARIOS.md](../SCENARIOS.md)、[USER_GUIDE.md](../USER_GUIDE.md)、[DEVELOPMENT_GUIDE.md](../DEVELOPMENT_GUIDE.md)、[DEPLOYMENT.md](../DEPLOYMENT.md)）。

#### 风险与前置验证
- **HIGH（配置格式破坏性变更）**：旧 bundle JSON 若仍含 `"mode"` 字段，会被 `reject_unknown` 拒绝（符合唯一接口、无兼容分支契约）。
- **MED（Toad 0.1.3 JIT 全量兼容性）**：此前 `maintenance`、`script_program` 与 7 个业务场景已含 JIT 用例，但 `boiler_room_test`（含 native plugins 与复杂窗口）和 `toad_provider_test` 尚未在 JIT 下运行过；实施后必须以全量 77/77 CTest 验证无回归。
- **MED（平台覆盖）**：若某目标架构不被上游 Toad 0.1.3 MIR-JIT 支持，将在 Program 创建阶段显式失败（不自动切回解释器）。

---

### Layer 2：RHS 控制流与动作计划编译为 MIR-JIT 原生函数

#### 设计方案
1. **依赖归属**：在 当时的引擎构建配置 为 `engine` 增加 `PRIVATE MIR::MIR`（复用已有共享 vcpkg-cache 的 `mir-jit` 包，不引入新依赖）。
2. **编译单元**：将 `RhsBackendPlan` 从“持有 `CompiledAction` 指针的校验表”升级为 **KB 级单一 `MIR_context_t` 编译器**：
   - 一个 `RhsBackendPlan` 拥有一个 `MirContextOwner`（加载阶段独占编译与 `MIR_gen`，编译完成后冻结为只读函数表；销毁 `KnowledgeBase` 时释放）。
   - 每条含非空 RHS 的规则编译为 1 个原生入口函数 `int64_t rhs_rule_<idx>(RhsMirFrame* frame)`。
   - **静态边界校验（fail fast）**：单条规则动作总数、嵌套深度、作用域深度、`WHILE` 正整数上限均在 `RhsBackendPlan::compile()` 时严格校验并检查溢出；超限或非法动作在加载期失败，不留 AST 解释器回退。
3. **原生执行与 Host-Request 协议**：
   - **直接在 MIR 机器码中执行**：
     - `IF` / `ELSE` 分支跳转、`SWITCH` 顺序匹配跳转；
     - `WHILE` 循环体计数与 `max_iterations` 原生检查（超出时设置 `frame->status = WhileLimitExceeded` 立即返回 C++ 抛错回滚）；
     - `FOR` 循环下标推进与边界判断；
     - `BREAK` / `CONTINUE` 直接跳转至编译期确定的块出口/条件标签，并确保经过词法作用域退出点（防止 `script_results_` 泄漏）。
   - **通过 `RhsHostRequest` 交回 C++ 驱动循环执行**：
     - `EvalCondition(expr_idx)`：执行已编译的标量条件 MIR 程序，结果写入 `frame->flag`；
     - `EvalSwitchExpr(expr_idx)` / `MatchSwitchCase(case_idx)`：求值并比较 `switch` 标量；
     - `EnterFor(for_idx, slot)` / `BindForItem(for_idx, slot, idx)` / `ExitFor(for_idx, slot)`：收集迭代对象并绑定临时迭代变量；
     - `EnterScope` / `ExitScope`：维护只读 `CALL` 局部结果栈帧；
     - `ExecCommand(cmd_idx)`：执行 `UPDATE` / `INSERT` / `INSERT_LOGICAL` / `RETRACT` / `HALT` / `SET_FOCUS` / `CALL`。
4. **事务与异常语义**：
   - `RhsExecutor::execute()` 保留 `begin_rhs_transaction()` → MIR continuation 循环 → `end_rhs_transaction(true)`；任何 host request 或 `WhileLimitExceeded` 抛出异常均只在 C++ 栈展开，触发既有回滚与 `SessionInconsistentException` 契约。
   - 删除 `RhsExecutor` 中的递归 AST 解释器（`execute_actions` 与 `IF`/`SWITCH`/`FOR`/`WHILE`/`BREAK`/`CONTINUE` 分支）。

#### 候选方案对比
| 方案 | 优点 | 缺点 | 结论 |
|---|---|---|---|
| A. 保留 C++ AST 解释器，只 JIT 标量表达式 | 零改动 | 控制流每次触发均递归遍历 AST，且与“全栈 MIR”目标不符 | 不采用 |
| B. **MIR 控制流 + Host-Request Continuation（本方案）** | 复用已验证的无 libunwind 协议；原生命中循环/分支/配额；与现有事务/DataBind/Toad 完全正交；1 个 KB 共享 1 个 `MIR_context_t` | 副作用命令本身仍回 C++ 驱动，热循环外收益需实测 | **采用** |
| C. 将 `Fact` 更新与 RETE 传播内联进 MIR | 减少函数调用边界 | 耦合事务日志、TMS 与动态 map，违反异常安全与所有权隔离 | 不采用 |

#### 风险与验证
- **HIGH（词法作用域与 `break`/`continue` 平衡）**：嵌套 `FOR`/`WHILE` 内的 `CALL` 局部结果与迭代变量绑定在 `break`/`continue`/异常退出时必须准确清理；需在 `rhs_control_flow_test.engine` 与 `script_program_test` 覆盖深层嵌套、提前 `break`/`continue` 与失败回滚。
- **MED（编译耗时与内存）**：`fact_rule_benchmark.engine` 包含 1000 规则 KB 构建基准，需在合并前后对比 KB 构建时间与内存占用，避免单规则独立 `MIR_context_t` 导致冷编译膨胀。

---

### Layer 3：RETE 匹配引擎深层 MIR-JIT（Route 3B 已落地）

#### 为什么放弃浅层 3A 并直接采用 Route 3B
- 早期实测表明：若保持逐 `AlphaNode` 调用 MIR 并通过 C helper 回查 `Fact::fields`（`InternedKeyMap` 二分查找），仅能带来 4%–9% 的局部提升，且在简单规则上会因 `MIR -> C helper` 往返与逐节点 `unordered_set` 分配变慢。
- 因此 Layer 3 最终落地为 **Route 3B（深层扁平槽位 + 融合 MIR 路由 + 零逐条堆分配热路径）**，删除全部旧 C++ 谓词解释路径，无运行时 fallback。

#### 已落地的核心设计
1. **不可变 `FactTypeLayout` 与会话级 `FactSlotStore`**（[rete_mir_plan.hpp](../../core/include/rete/compiler/rete_mir_plan.hpp)）：
   - `ReteMirPlan::build_fact_layouts()` 在 KB 编译期扫描全部 `EntryPoint`、Alpha 树、Join/Not/Exists/Accumulate/Unnest 约束及标量算术表达式引用字段，为每个事实类型生成按字典序排序、驻留字符串键的 `FactTypeLayout`。
   - `StatefulSession` 的 `NetworkMemory::fact_slots` 采用 4096-slot slab bump allocator（无逐 fact `malloc`），在事实插入/修改边界通过 O(F+N) 线性双指针合并将 `Fact::fields` 打包为连续 24 字节 `FactSlot { kind, payload, raw }`，并同步探测 `FactList` 嵌套事实。
2. **融合 EntryPoint 原生批量 MIR 路由器 + 平衡决策树 + 单模式直连 Terminal（`AlphaRouterMirCompiler`）**：
   - 每个 `EntryPointNode` 编译为单一原生函数 `rete_router_<id>(ReteRouterFrame*)`，在 MIR 循环内遍历整批 `fact_slots[0..N-1]`，直接通过 `[slots + slot_id*24]` 读取标量与字符串长度，沿共享 Alpha 树零中间分配完成全部过滤，并将 `(exit_idx << 32) | fact_idx` 写入栈上命中缓冲（配合 `FlatFactBitset` 与零拷贝 `std::span` 扁平 CSR 分发）。
   - 对同一字段 `>= 4` 条兄弟 `AlphaNode` 自动编译为原生 MIR 决策树：等值扇出（`field == K_i`）编译为 `O(log R)` 平衡二叉搜索树，半开整型区间（`field >= lo_i && field < hi_i`）编译为 `O(log R + hits)` 平衡区间树（寄存器提升 `q = floor(x)`，热路径 2 指令直读 `Int64`，`UInt64`/`Double`/`NaN` 由精确无抛错 helper 归一化）。
   - 对单模式无约束根连接（`AlphaExit -> root CrossProductJoinNode -> TerminalNode`），在编译期直接融合旁路为 `AlphaExit::direct_terminals`（并从 `beta_root_nodes` 移除），撤回由 `CrossProductJoinMem::left_to_children` 的 `O(N)` 线性扫描降为 `TerminalMem::direct_memory` 的 `O(1)` 哈希查找。
   - `AlphaNode::right_activate*` 不再承担运行时分发职责（若被误调直接 fail fast 抛 `std::logic_error`）。
3. **直读槽位 Beta/Join MIR 内核与标量 f64 算术内联（`PredicateMirCompiler`）**：
   - `HashedJoinNode`、`CrossProductJoinNode`（空约束根连接零 MIR 调用）、`NotNode`/`ExistsNode`、`AccumulateNode`（源与结果 AND/OR 树）、`UnnestNode` 均编译为直读 `FactSlot` 的 MIR 原生谓词；`HashedJoinNode` 与 `BetaConditionNode` 在编译期解析 `left_hash_slot_`/`right_hash_slot_`。
   - `ExpressionDescriptor::inspect_ast()` 暴露只读 AST 视图；`AlphaRouterMirCompiler` 与 `PredicateMirCompiler` 将静态确定为 `double` 的算术表达式（如 `Order(amount > ($base * 1.2))`）直接内联为原生 MIR 浮点指令与 IEEE-754 有限性检查（冷错误路径仍通过 `HostRequest` 抛出精确 C++ 异常，无异常跨 JIT 帧）。
4. **RETE / Session 热路径算法与零逐条堆分配**：
   - `Agenda`（[agenda.hpp](../../core/include/runtime/agenda.hpp)）：延迟队列空时跳过 `steady_clock::now()`，`pop_next()` 消除每激活 `deferred.reserve(8)` 分配与 `std::string` 拷贝，采用稠密槽位表与**同 salience 单调 `O(1)` 栈快速路径**（遇不同 salience 或乱序 ID 自动提升为 `priority_queue`，保持完全一致的触发顺序）。
   - `WorkingMemory`（[working_memory.hpp](../../core/include/runtime/working_memory.hpp)）、`FactSlotStore`（渐进式未初始化 slab + 驻留键指针比较 + `owner/cap` 冲突隔离）与 `StatefulSession`（`retained_dense_`、`has_pending_deferred_` 跳过空 `flush_pending_nodes()` 全图遍历、`wme_cache_` 空守卫、`TMS` 空守卫）。
   - `NetworkMemory`（[network_memory.hpp](../../core/include/rete/network_memory.hpp)）：引入开放寻址 `FlatHashMap`（`CrossProductJoinMem::right`/`left`、`TerminalMem::memory`、`BetaConditionMem`）、内联 0/1 元素 `SmallFactIdSet` 与 `SmallPtrList`，并为 `BetaConditionNode` 提供 `Int64` 扁平索引与 `left_activate_batch`。

---

## 4. 平台、安全与回滚边界

- **依赖与许可**：全部继续复用已有 `MIR::MIR`（`mir-jit 1.0.0#3`，MIT）与 `Toad::Script`（Toad 0.1.3，Apache-2.0），不新增外部库、不修改上游 SDK、不增加 CMake 功能开关。
- **内存与代码页安全**：MIR-JIT 需可执行代码页（W^X 映射由上游 MIR 管理）。所有编译产物仅在加载/编译阶段生成，运行期只读执行；不存在运行期由不可信外部输入动态生成机器码的路径（规则与脚本均为部署方可信代码）。
- **验证门禁**：
  - 每阶段均须通过 `native-release-user` 与 `llvm-mingw-x64-release-user` 完整图构建、全量 CTest（含全部 7 个 benchmark 与 7 个业务场景）及 `install-native-release-user` 导出核对。
  - Linux ASan/UBSan/TSan、macOS、Android（16 KiB 对齐与 ARM64 MIR-JIT）需在对应 CI runner 资格化后才可宣称跨平台通过。
- **回滚策略**：不引入运行时 fallback 开关；任何阶段回滚均通过完整回退对应 Git 提交与发布二进制实现。
