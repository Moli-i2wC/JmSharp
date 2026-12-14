# 倒数三维度（branch / calls / sparse）可行优化建议

日期 2026-12-14。基于当前框架代码证据，聚焦四维度里分数最低的三个。
每条标注：瓶颈证据 / 方案 / 风险 / 预期。不写"分支CPU化"这类已证伪的方向。

---

## 现状基线（最近一次干净比值，loadavg 16/4核仍偏高）

| 维度 | best | 主瓶颈（已定位） |
|---|---|---|
| branch | ~15% | 8 路分派 +13ns（固有）+ 每迭代 step/frame 开销 |
| calls | ~7-16% | 每 CALL 的 push/pop 8 GPR + frame 层切换 |
| sparse | ~1% | 热循环 11 条 SPILL/RELOAD + LOAD service + LCG |

---

## A. sparse（1%）—— 收益最大，优先做

### A1. 消除热循环寄存器溢出（最高优先）

**证据**：`sparse.msrt` 热循环（IR 0026-0046）有 **11 条 SPILL/RELOAD**；
机器码对应 6 次 `[r12+disp]` frame 读写（`disasm`: 000464/00046c/00048e/000496/00049e/0004a6...）。
根因：白皮书 C=8 公共槽预算，热循环同时活跃变量 > 8，编译器把它 spill 到 frame。
但注意 x64 descriptor 实际有 **10 个 GPR 驻留槽**（slot8/9=r14/r15，`platform.h:58`），
只是 IR 分配器按 C=8 分配。

**方案**（两档，从保守到激进）：
- 保守：**spill 合并 / 存储转发**。目前 SPILL 后紧跟 RELOAD 的同一 imm（如 0005→0009,
  0030→0031）在 IR 层是相邻对；做一个 peephole 把"SPILL imm=k; RELOAD imm=k"折叠成
  寄存器传送（值本来就在某物理寄存器里），完全去掉 frame 往返。
  这是纯 IR→IR 优化，不动白皮书，低风险。
- 激进：**平台感知二次分配**。translate 阶段对 hot loop 用 `phys_of_slot` 的实际 10 槽
  重新着色（白皮书允许"平台描述符声明实际可用数"，`白皮书:453`），把溢出降到 0。
  需保证 IR 语义不变、INV-1 确定性——风险中等，但收益最大。

**预期**：sparse 从 1% → 可能 5-15%（frame 读写 + LOAD 都省掉）。

### A2. LOAD 去冗余检查（配合已内联的访存）

**证据**：上一轮内联 LOAD 已打通（handle→data 直达），但全套检查（enabled/type/idx/
alive/state/bounds）约 40 条，成本≈service，净收益 ~1.0-1.2x。
**方案**：对"编译期已知安全"的 LOAD（handle 来自同一函数的 POOL_ALLOC、类型标签已知、
刚分配未 demote）省掉 type/state/alive 检查，只留 bounds。需要编译器给 LOAD 附加一个
"已验证 handle"标志位（IR flags 高位有空间），runtime 据此走短路径。
**风险**：中（信任编译期不变量），但可用守卫锁死。
**预期**：LOAD 从 ~40 条降到 ~10 条，配合 A1 才看得到。

### A3. 动态下标 `% 4096` 的 pow2 快速路径

**证据**：IR 0032 `MOD imm=4096` 是 2^12，但机器码在 00047a 用 `shr r11,0x34` +
`and r10,0xfff` + 修正——这已是 pow2 路径，但**后面还有一次 service call**（000520）。
需确认那次 call 是不是 MOD 的边界检查；若是，pow2 且已知非负时可省。
**方案**：审计 pow2 MOD 是否仍走 service；若是，内联其负数修正。
**风险**：低。**预期**：每迭代省一次 service。

---

## B. calls（7-16%）—— 收益中等

### B1. 减少 CALL 的 GPR 保存集

**证据**：`emit_gpr_prologue` 无条件 push 8 个非易失 GPR（rbx/rbp/rsi/rdi/r12-r15，
`native.cpp:322`），即使函数完全不用其中大部分。fib 每次 CALL 都付 8 push + 8 pop。
**方案**：按函数实际使用的物理寄存器做**按需 push/pop**（用现有的 liveness/映射分析算出
函数用到哪些非易失 GPR）。Win64 ABI 要求 callee 保存它修改的非易失寄存器——只需保存
"函数实际写过的"，不是全部 8 个。
**风险**：中（ABI 正确性，需 SysV/Win64 双平台回归 + CI）。
**预期**：calls 每 CALL 省 ~10 条指令，7% → 15-25%。

### B2. 尾调用消除（fib 不适用，但通用收益）

**方案**：IR 末条是 `CALL` 紧接 `RET`，且 CALL.dst == RET.src 时，把 CALL 变成 JUMP
（复用当前 frame，省一次 push/pop 层）。对递归 fib 无效（两处 CALL 后要相加），
但对大量尾递归程序有效。
**风险**：低。**预期**：仅特定程序。

---

## C. branch（15%）—— 空间最小，只做低风险项

### C1. 确认 TABLE_JUMP 的形态（先决条件）

**证据**：源码 `native.cpp:840` 的 TABLE_JUMP 是**比较链**（N 次 cmp+je），
但 18:29 二进制反汇编是 `jmp r11`（间接跳转）——**源码/二进制疑似不同步**。
**必须先 `./build.sh` 重建**再测，否则优化的是过期代码。
**方案**：若重建后确认是比较链，改为间接跳转表（一次性生成 code-address 表，
复用 `table_fixups` 机制）。C 编译器就是这么做的（`jmp *%rax`）。
**风险**：低。**预期**：仅当 TABLE_JUMP 命中多路静态分派时有效；branch 基准是随机目标，
收益有限。

### C2. 8 路随机分派 —— 无优化空间（明确不做）

**证据**：+13.5ns 是 CPU BTB 对随机目标的预测失败，C 同构（`jmp *rax`）付同样成本。
**方案**：无。除非改程序算法（把 if/else 改成算术），那是编译器层面改变语义，不属于本框架。

### C3. 循环内步数检查（step guard）

**证据**：branch 的 while 循环用 LCG，非 bounded_loop，每迭代有 step guard。
**方案**：若能让编译器证明 LCG 循环有界（固定迭代次数），可省 step guard（4 条/迭代）。
**风险**：中（有界性证明）。**预期**：branch +几个百分点。

---

## 云端跑测试（解决本地负载）

**现状**：`.github/workflows/ci.yml` 已配置 Linux x64（4CPU/16GB）与 ARM64 runner，
PUBLIC repo 免费。但 CI 只跑正确性 + `--soft` 基准（wall clock 漂移容忍），
**不跑 compare_dims.py 的 10-round 归一化测试**。

**方案**：在 ci.yml 增加一个 `workflow_dispatch` job：
- 跑 `python tests/bench/compare_dims.py --rounds 10`
- 输出 best/median 到 job summary（`$GITHUB_STEP_SUMMARY`）
- Ubuntu runner 是独占 4 核，比本地 loadavg 16 干净得多

**风险**：GitHub Actions 免费额度（2000 分钟/月），10-round 测试约 1-2 分钟/次，可接受。
但需要把 `build/calib.exe` 和 C 基准的编译加入 CI 步骤。

**注意**：云端 x64 是 **SysV ABI**，机器码和本地 Win64 不同（寄存器映射变了），
比值不能直接和本地对比，但可作为"独立干净环境"的交叉验证。

---

## 优先级建议

1. **A1 spill 合并**（低风险、sparse 主瓶颈、不动白皮书）——立即做
2. **B1 按需 GPR push/pop**（中风险、calls 主瓶颈）——次优先，需双平台 CI
3. **云端 compare_dims job**（基础设施，让后续所有优化有可信数据）——和 A1 并行
4. **A2 LOAD 去冗余检查**（中风险，配合 A1）——第三
5. C1（先重建确认），C3（有界性证明）——最后
6. 不做：C2、意见2的"分支CPU化"、意见3的"编译期虚拟化"、意见4的"插件槽"
