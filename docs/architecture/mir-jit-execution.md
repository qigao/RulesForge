# RulesForge 全栈 MIR/JIT 执行架构设计

状态：**Layer 0 / Layer 1 / Layer 2 已落地并通过 Windows LLVM-MinGW 双 preset 全量验证（2026-11-30）**；Layer 3（RETE 匹配层）保持待评审状态。本文梳理 RulesForge 运行在 MIR/JIT 之上的现状、目标分层、候选方案、所有权与异常边界、实测数据及后续演进边界。

遵循仓库统一约束：**fail fast，let it fail**；每类执行层只保留唯一后端，不保留解释器回退或运行时后端切换开关；所有性能收益须由正式 benchmark 实测验证，不以推测替代测量。

---

## 1. 当前执行分层基线（Layer 0 + Layer 1 + Layer 2 已落地）

| 执行层 | 当前实现 | 代码证据 | 是否已运行在 MIR/JIT |
|---|---|---|---|
| Layer 0：核心 RFL 标量表达式 | `ExpressionDescriptor` → MIR-JIT 原生函数（无解释器回退） | [scalar_program.cpp](../../core/parser/src/scalar_program.cpp)（`MIR_init` / `MIR_gen`） | **是（唯一后端）** |
| Layer 1：Toad Script Program | 移除 bundle `mode` 与 `rf_script_limits::mode`，`provider.cpp` 固定 `TOAD_SCRIPT_EXEC_JIT` | [script_catalog.cpp](../../core/src/script/script_catalog.cpp)、[provider.cpp](../../rulesforge/toad/provider.cpp) | **是（唯一 MIR-JIT 后端）** |
| Layer 2：RHS 控制流与动作调度 | `RhsBackendPlan` 在 KB 级单一 `MIR_context_t` 中编译所有规则的 RHS 控制流（`IF`/`SWITCH`/`FOR`/`WHILE`/`BREAK`/`CONTINUE`/词法作用域）为原生 MIR 函数，`RhsExecutor` 仅保留 continuation / host-request 驱动循环 | [rhs_backend_plan.hpp](../../core/include/execution/rhs_backend_plan.hpp)、[rhs_backend_plan.cpp](../../core/src/execution/rhs_backend_plan.cpp)、[rhs_executor.cpp](../../core/src/execution/rhs_executor.cpp) | **是（唯一 MIR-JIT 后端）** |
| Layer 3：RETE 节点匹配与传播 | C++ 虚函数节点图 + `InternedKeyMap` 字段查找 + `evaluate_compare` 动态类型分派 | [beta_builder.cpp](../../core/src/rete/compiler/beta_builder.cpp)、[join.cpp](../../core/src/rete/nodes/join.cpp)、[evaluation.cpp](../../core/src/rete/detail/evaluation.cpp) | **否**（仅算术右值与 accumulate 表达式调用 MIR） |

### 实测验证与 Benchmark 快照（2026-11-30，Windows LLVM-MinGW x64 Release）

- **全量构建与 CTest**：
  - `native-release-user`：70/70 非 benchmark CTest 全部通过 + 7/7 benchmark 全部通过；`install-native-release-user` 导出与 [rules_forge.h](../../rulesforge/include/rules_forge.h) 精确 **80/80** 1:1 匹配。
  - `llvm-mingw-x64-release-user`：77/77 CTest（含 `boiler_room_*`、`toad_provider_test`、`script_program_test`、`maintenance_program_test`、7 个业务场景共 15 项测试与 7 个 benchmark）全部通过。
- **关键实测指标（`ctest --preset native-release-user -L '^benchmark$' -j 1 -V`）**：
  - `build simple KB x100`：`17.62 μs/KB`（`56,751 KB/s`，单 KB 共享 1 个 `MIR_context_t`）
  - `fire 1K simple rule`：`579.97 ns/op`（`1,724,227 ops/s`）
  - `fire 1K medium rule`：`422.83 ns/op`（`2,365,017 ops/s`）
  - `fire 1K complex rule`：`1,205.96 ns/op`（`829,215 ops/s`）
  - `fire 1K alpha expression facts`：`987.85 ns/op`（`1,012,299 ops/s`）
  - `fire 1K RHS insert facts`：`1,159.47 ns/op`（`862,463 ops/s`，`insert_action_us = 0.18 μs/activation`，`cpp_action_exec/error = 5370/0`）
  - `fire 1K facts / 100 rules`：`739.08 ns/op`（`1,353,034 ops/s`）；`fire 100 facts / 1000 rules`：`3,122.00 ns/op`（`320,307 ops/s`）
  - `MIR warm invocation including frame and resolver`：`263.40 ns/op`（`3,796,536 ops/s`）
  - `InternedKeyMap lookup 10K x 4`：`11.71 ns/op`（`85,386,161 ops/s`）
- **未验证平台**：Linux（ASan/UBSan/TSan）、macOS、Android ARM64 尚未在本机验证，需在对应 CI runner 上资格化后再宣称跨平台通过。

既有关键平台约束（事实）：
- Windows LLVM-MinGW 下跨 JIT 栈帧展开 C++ 异常会触发 `libunwind` 诊断失败。因此现有 `scalar_program.cpp` 采用 **host-request / continuation 循环**：MIR 原生函数自身绝不抛异常、不跨帧 unwind，仅执行纯计算/分支与不抛错 helper；遇到可能抛错或访问宿主状态的操作时，写入 `Frame::request` 与 `Frame::continuation` 并返回给 C++ 驱动循环执行，完成后重入同一 MIR 函数继续执行。后续所有 MIR 编译层必须严格沿用此协议。

---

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
   - [Scenario.cmake](../../examples/support/Scenario.cmake) 取消 `foreach(mode interpreter jit)` 双包生成，每个场景仅生成唯一 `bundle.json`。
   - 同步更新 7 个场景测试与 CMake、`boiler_room`、`maintenance`、`script_program`、`toad_provider_test` 及全部文档（[SCRIPT_PROGRAM.md](../SCRIPT_PROGRAM.md)、[SCENARIOS.md](../SCENARIOS.md)、[USER_GUIDE.md](../USER_GUIDE.md)、[DEVELOPMENT_GUIDE.md](../DEVELOPMENT_GUIDE.md)、[DEPLOYMENT.md](../DEPLOYMENT.md)）。

#### 风险与前置验证
- **HIGH（配置格式破坏性变更）**：旧 bundle JSON 若仍含 `"mode"` 字段，会被 `reject_unknown` 拒绝（符合唯一接口、无兼容分支契约）。
- **MED（Toad 0.1.3 JIT 全量兼容性）**：此前 `maintenance`、`script_program` 与 7 个业务场景已含 JIT 用例，但 `boiler_room_test`（含 native plugins 与复杂窗口）和 `toad_provider_test` 尚未在 JIT 下运行过；实施后必须以全量 77/77 CTest 验证无回归。
- **MED（平台覆盖）**：若某目标架构不被上游 Toad 0.1.3 MIR-JIT 支持，将在 Program 创建阶段显式失败（不自动切回解释器）。

---

### Layer 2：RHS 控制流与动作计划编译为 MIR-JIT 原生函数

#### 设计方案
1. **依赖归属**：在 [core/CMakeLists.txt](../../core/CMakeLists.txt) 为 `engine` 增加 `PRIVATE MIR::MIR`（复用已有共享 vcpkg-cache 的 `mir-jit` 包，不引入新依赖）。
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

### Layer 3：RETE 匹配与 Alpha/Beta 谓词链路 MIR-JIT 化（评审后决定路线）

Layer 3 存在两条架构成本与收益完全不同的候选路线，**必须先评审并结合 profiling 数据再决定**：

#### 路线 3A：浅层 MIR（保持现有 `Fact` / `InternedKeyMap` 布局，编译谓词函数）
- **做法**：将 `AlphaNode` 链及 `HashedJoinNode`/`CrossProductJoinNode`/`NotNode`/`ExistsNode`/`AccumulateNode` 的约束集合编译为 KB 级 MIR 谓词函数，采用与 Layer 0/2 相同的 continuation/host-request 协议，复用已加载的字段槽位避免同一节点重复查找字段。
- **代价与局限**：
  - `Fact::fields` 仍是 `InternedKeyMap<ConstraintValue>`，每个字段首次读取仍需 `O(log F)` 二分查找与 `std::variant` 标签解包；
  - 若把多规则共享的 Alpha 链整段融合，会破坏现有 `CompiledNetwork::alpha_cache_` 的节点共享率（内存与匹配次数反而可能上升）；只能融合无分支的私有线性段或做单节点编译。
  - 预期收益有限，且可能因 host-request 往返开销在简单 `a == 1` 约束上比直接 C++ 分支更慢（**必须先测量**）。

#### 路线 3B：深层 MIR（不可变 `FactTypeLayout` 扁平槽位 + 原生 MIR Alpha/Join 内核）
- **前提与核心改变**：
  1. 在 `KnowledgeBase` 编译期为每个 `declare` 与 `import schema` 事实类型生成不可变 `FactTypeLayout`：每个声明字段分配固定 `slot_index` 与编译期 `FieldType`（不再允许运行时向已声明事实任意增删未声明字段，未声明字段在插入/编译边界直接 fail fast）。
  2. `Fact` 在 `FactArena` 中改用定长 `Slot` 连续数组存储（每个 `Slot` 含 `uint8_t present/tag` + 8 字节标量载荷或非标量槽位索引），彻底取代热路径的 `InternedKeyMap` 字符串键二分查找。
  3. Alpha 过滤链、Join 比较谓词、Hash Key 提取与数值 Accumulate 直接由 MIR 生成原生加载与比较指令（例如 `int64`/`double`/`bool` 字段退化为单条 `[fact_slots + offset]` 加载 + 寄存器比较跳转），仅对 `std::regex`、`Decimal`/`Money`/`BigInt`、集合/嵌套路径触发显式类型化 host helper。
- **影响面与代价（>5–10 人日）**：
  - 涉及 `Fact`、`FactArena`、`RhsExecutor`（`UPDATE`/`INSERT`/事务快照回滚）、`rules_forge.cpp`（DataBind 写入与字段读取）、`QueryResult`、全部 RETE 节点族、Toad 参数封送以及全部 C++ 单测直接访问 `fact->fields[...]` 的调用点（需评估内部单测迁移量）。
  - **严格要求**：必须一次性替换，不能在运行期同时保留 `InternedKeyMap` 与扁平槽位双路径（禁止 fallback）。

#### Layer 3 建议决策流程
1. 先落地 **Layer 1 + Layer 2**，并基于现有 benchmark 与 `boiler_room_test` 实测热点分布（字段查找、谓词比较、Join 哈希表、TokenPool、RHS 执行各占比）。
2. 若实测显示字段查找 + 谓词比较确为主瓶颈，再直接走 **路线 3B**（不走收益存疑的过渡性 3A）；否则仅保留 Layer 0 + Layer 1 + Layer 2，避免为形式统一引入高风险大重构。

---

## 4. 平台、安全与回滚边界

- **依赖与许可**：全部继续复用已有 `MIR::MIR`（`mir-jit 1.0.0#3`，MIT）与 `Toad::Script`（Toad 0.1.3，Apache-2.0），不新增外部库、不修改上游 SDK、不增加 CMake 功能开关。
- **内存与代码页安全**：MIR-JIT 需可执行代码页（W^X 映射由上游 MIR 管理）。所有编译产物仅在加载/编译阶段生成，运行期只读执行；不存在运行期由不可信外部输入动态生成机器码的路径（规则与脚本均为部署方可信代码）。
- **验证门禁**：
  - 每阶段均须通过 `native-release-user` 与 `llvm-mingw-x64-release-user` 完整图构建、全量 CTest（含全部 7 个 benchmark 与 7 个业务场景）及 `install-native-release-user` 导出核对。
  - Linux ASan/UBSan/TSan、macOS、Android（16 KiB 对齐与 ARM64 MIR-JIT）需在对应 CI runner 资格化后才可宣称跨平台通过。
- **回滚策略**：不引入运行时 fallback 开关；任何阶段回滚均通过完整回退对应 Git 提交与发布二进制实现。
