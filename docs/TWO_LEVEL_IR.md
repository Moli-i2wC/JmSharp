# 两级 IR：设计、风险与分阶段实施

日期 2026-12-18。用户要求做真正的结构优化——两级 IR。

## 1. 为什么要两级 IR

当前 `ARCH_REVIEW.md` 已定位：IR 把"语义"和"寄存器分配"压在一层。
`jdk/codegen.cpp` 在生成 IR 时就决定了哪些值进 GPR slot（0-9）、哪些
溢出到 frame slot（SPILL/RELOAD）。后果：

- sparse 热循环 49 条 IR 中 **22 条是 SPILL/RELOAD**（45%），service=0；
  实测每减少 2 条搬运 ≈ 1.11x，全部消除理论 ~2-3x。
- `JMS_WIDE_REGS` 试图事后扩大变量窗口，但被 `stmt_has_call` 保守禁用，
  且历史上让 `lang_iter_for` 静默算错（循环计数器与借出的槽重叠）。
- 根因：codegen 的分配是**语句级贪心**，没有 CFG liveness；superalloc
  虽有 CFG liveness，但 whitelist 排除 LOAD/STORE/CALL，sparse 不适用。

## 2. 两级 IR 的定义

- **L1 语义 IR**：codegen 输出，使用**虚拟寄存器**（不受 10 个物理 GPR
  限制），无 SPILL/RELOAD。变量和临时都是虚拟槽。
- **L2 分配 IR**：确定性分配 pass 把虚拟槽映射到
  - 物理 GPR slot 0-9（x86-64），或
  - frame slot（插入 SPILL/RELOAD）。

约束（不可妥协）：
1. **确定性**：同一 L1 必须产生逐字节相同的 L2（INV-1）。
2. **引擎中立**：native 与 template 读同一份 L2 IR。
3. **向后兼容**：L2 仍是现有 IRInst 格式，.msrt v6 不变。
4. **CALL/service 安全**：跨边界的虚拟槽必须落非易失 GPR 或 frame。

## 3. 关键洞察：L1 可以增量引入

完全重写 codegen（4869 行、123 处 slot 决策）风险极高。采用**增量路径**：

L1 直接用现有 IR 编码，但把寄存器号解释为"虚拟槽"：
- 现有 slot 0-9 = 虚拟槽（codegen 已经这么用）
- 现有 frame slot（SPILL/RELOAD 的 imm）= 另一种虚拟槽
- **分配 pass 统一重着色**：把两类虚拟槽映射到物理 GPR 0-9 + frame，
  只在证明安全时把 frame 虚拟槽提升为 GPR。

这与 superalloc 同构，但扩展了"颜色域"：superalloc 只在 frame slot 之间
重着色（不做 GPR 提升），新 pass 在 GPR+frame 联合域着色。

## 4. 安全性证明要点

一个 frame 虚拟槽 V 可提升为 GPR 物理槽 g 的条件：
1. g 在 V 的整个活跃期内不与任何 GPR 虚拟槽冲突（CFG liveness）。
2. V 的活跃期内没有 CALL/service，或 g 是非易失 GPR（slot 3/8/9）。
3. 提升后不增加同时活跃的物理槽数超过可用 GPR 数。

对 sparse：5 个局部变量活跃期跨整个热循环，表达式窗口临时只活 1-3 条。
两者在循环内**交替活跃**，理论上可复用同一物理槽——这正是两级 IR 的收益。

## 5. 分阶段实施

### 阶段 A（本次）：可行性验证与框架
- [ ] 用 IR 级实验证明"frame 虚拟槽提升为 GPR"能跑通且提速
- [ ] 建立 `jdk/regalloc.cpp` 框架与 CFG liveness 基础设施（复用 superalloc）
- [ ] 新增 opt-in 开关 `JMS_TWO_LEVEL=1`，默认关闭

### 阶段 B：whitelist 内的提升
- [ ] 只对纯算术+LOAD/STORE 函数启用（先覆盖 sparse）
- [ ] 全量测试 + 严格 A/B；无收益或有回归即回退

### 阶段 C：扩展与默认启用
- [ ] 扩展到 CALL/service 函数（非易失 GPR 或 frame 落点）
- [ ] 默认启用，保留 `JMS_NO_TWO_LEVEL` 对照

## 6. 不做的事

- 不改 IRInst 格式、不改 .msrt 版本、不改 translator 的 slot 语义。
- 不引入 profile-guided 或运行时特化（破坏 INV-1）。
- 不在无法证明安全时启用（静默错误不可接受，见 ROADMAP 6.34.2）。

---

## 阶段 A 实施结果（2026-12-18）：实现正确，但实测证伪，已回退

### 已实现（opt-in `JMS_TWO_LEVEL=1`）
- `jdk/regalloc.cpp`：frame→GPR 提升 pass，用 CFG liveness 找可安全提升的
  frame slot，改写 SPILL/RELOAD 为 MOV_REG 到空闲 GPR slot。
- 静态效果：sparse IR 搬运 22→10，机器码 1764→1704 字节（-60B），
  两引擎结果一致（63918），**全量 95 examples + 100 guards 全绿**。

### 踩坑（逐个修过）
1. `SPILL`/`RELOAD` 改 `MOV_REG` 时字段放错（值在 src1，RELOAD 目标在 dst）。
2. 已用 GPR 的判定写成 `find(promoted, g)`——promoted 存的是 frame slot，
   与 GPR 编号碰巧相等导致误判，三个变量被提到同一个 r5 → 结果 793（错）。
   改为 `find(promo_gpr, g)` 后正确。
3. whitelist 漏了 `IR_FREE`/`IR_LOAD`/`IR_STORE`/`IR_POOL_ALLOC`，pass 整体
   ineligible；补上后生效。
4. 提升到 slot 8/9 触发白皮书 2.7 conformance（深表达式必须用 SPILL 而非
   holder）；限制提升目标到 slot 0-7，并只提升 count>=4（2 对以上 = 循环
   携带变量，而非深表达式的 1 对临时）。

### 严格 A/B：无收益
- 校准归一化 16 轮：best 0.90x / median 0.93x（更慢）
- 多迭代稳定 8 轮：best 0.977x / median 1.084x（噪声内）
- 有一次干净轮测到 2.03x，但不可复现，属负载噪声。

### 架构性根因（本次最有价值的发现）
提升后热循环机器指令**反而从 130 增到 134**。原因：

**LOAD/STORE 走 FULL GPR 同步**（`emit_gpr_sync_out` 保存所有 10 个 GPR slot
到 ctx，`sync_in` 恢复）。一个变量放在 frame slot 时**不参与 GPR 同步**——
frame 是 r12 相对地址，service stub 完全不碰它。把它提升到 GPR 后，每次
LOAD 都要额外 save+restore 该 slot（2 条/次），抵消并超过了省下的搬运。

即：**在当前 ABI（service 全量同步 GPR、frame 不参与）下，跨 service 活跃
的变量放 frame 比放 GPR 更优**。这是"frame 溢出"看似浪费却不慢的深层原因。

### 对两级 IR 方向的修正判断
两级 IR 本身不是错的方向，但**单纯的 frame→GPR 提升无法产生收益**，因为
它忽视了同步成本。要真正兑现，必须同时满足：
1. 跨 service 活跃的变量分配到**非易失 GPR**（slot 3/8/9），并让
   service 同步跳过它们（callee 的 ABI push/pop 已保证安全）；
2. 或把 LOAD/STORE 改为 narrow sync（只同步实际 slot）——但这条路已被
   三次证伪（C++ stub clobber caller-saved 导致静默错误）。

条件 1 是唯一未探索且理论上自洽的路径，但它需要同时改分配器与同步策略，
属于完整后端重写，风险与工作量远超当前范围。

### 结论
按项目"实测说话、无收益即回退"的一贯原则，已回退全部实现代码（保留本
文档作为结论与后续入口）。sparse 的结构性瓶颈（45% 搬运）在有解之前，
不会因"看起来更合理的 IR 结构"而改善。这再次印证：本项目的瓶颈不在
IR 层次，而在 service 边界的同步模型。

---

## 后续突破：真正的 sparse 瓶颈是 STORE service（2026-12-19）

上面的两级 IR 结论（frame→GPR 提升无收益）指向了一个新问题：既然搬运不是
瓶颈，那 96ns/iter 花在哪？组件剥离给出了决定性答案：

| 组件 | ns/iter |
|---|---|
| 空循环 | 1.5 |
| LCG | 7.1 |
| LCG+idx | 9.1 |
| +顺序 LOAD | 105.9 |
| +随机 LOAD | 113.0 |

顺序与随机只差 7ns → **不是缓存缺失**。进一步剥离发现：一个只有 4096 次
`a[i]=i*7` 初始化循环、没有热循环的程序就要 34.6ms，与完整 sparse（36ms）
几乎相同。即 **sparse 的全部时间花在 4096 次 STORE 的 service 调用上**
（JMS_SVC_STATS 确认 pc13=4096）。LOAD 早已内联，STORE 却没有。

### 内联 STORE（已实现并验证，10.9x）
`jer/native.cpp` 新增 `emit_inline_store`，与内联 LOAD 对称：
- handle → Block 定位 → bounds check → `mov [data+off], val` 全内联
- 值直接从物理寄存器写入（不经过 rax），失败跳 service 报错
- 含 wundo try 的函数禁用内联（service 负责写撤销日志）
- handle/value/offset 若落在 frame slot（scratch r10/r11）则回退 service

**踩坑（4 轮调试）**：
1. value 用 slot 号当物理号（r9→写成了 r9 而非 r15）→ 用 map_register 归一化
2. value 先 latch 到 rax 覆盖了 slot 0 的 handle（lang_iter_generic）
3. 连续 STORE 时 rax 里的 handle 被前一条的 value 污染（lang_lambda_share）
4. ctx 暂存方案引入额外内存访问且仍有问题 → **最终方案：value 直接从物理
   寄存器 `mov [mem],r64` 写入，完全不碰 rax**，一切回归消失

**验证**：
- 严格 A/B 16 轮：sparse best **10.92x** / median **11.67x**
  （base 36-85ms → opt 3.3-7.5ms），每轮稳定
- service 计数：pc13=4096 → 0
- 全量 **95 examples + 101 guards 全绿**（新增 inline STORE guard：
  static/dynamic/bounds/wundo）
- TRANSLATOR_REV 24→25

### 反思
两级 IR 的尝试虽无直接收益，但它建立的"组件剥离→定位 service 边界"的
方法论直接找到了真正的瓶颈。这再次印证：本项目的瓶颈不在 IR 层次，而在
service 边界——之前是 LOAD，这次是 STORE。
