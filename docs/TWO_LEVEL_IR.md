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
