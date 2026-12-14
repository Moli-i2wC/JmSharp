# 执行顺序（按收益排序）

日期 2026-12-14。基于 docs/OPT_PLAN_BACK3.md 的可行性分析，固化执行顺序。
每步完成后全量回归 95 examples + 98 guards，并记录四维度比值。

## 排序表

| 序 | 项目 | 目标维度 | 预期收益 | 风险 | 状态 |
|---|---|---|---|---|---|
| 0 | 重建二进制 + 确认 TABLE_JUMP 形态 | 全部(先决) | 解锁可信基线 | 无 | 进行中 |
| 1 | SPILL→RELOAD 相邻对 peephole 折叠 | sparse 1%→5-15% | 高 | 低 | 待做 |
| 2 | 云端 workflow_dispatch 10-round 基准 job | 测量基础设施 | 中(数据可信) | 低 | 待做 |
| 3 | 按需 GPR push/pop（liveness 驱动） | calls 7%→15-25% | 中高 | 中(ABI) | 待做 |
| 4 | LOAD 去冗余检查（编译期已知安全） | sparse 叠加 | 中 | 中 | 待做 |
| 5 | pow2 MOD 去 service 审计 | sparse 叠加 | 低 | 低 | 待做 |

## 不做（已证伪，见 PROPOSAL_REVIEW.md / OPT_PLAN_BACK3.md）
- 分支 CPU 化（JMS 已是 native 间接跳转，C 同构，随机目标固有成本）
- 编译期虚拟化内存分配（与 handle 稳定性/try回滚/禁止移动 block 冲突）
- 运行时 0 开销插件槽（与可插拔互斥，破坏 INV-1 确定性）

---

## 执行结果复盘（2026-12-14 当天）

### 步骤0（重建+确认 TABLE_JUMP）：完成
重建后 TABLE_JUMP 确实是间接跳转（`jmp rN`），源码/二进制一致。
之前"不同步"判断错误。无需改 branch 分派。

### 步骤1（SPILL→RELOAD 折叠）：证伪，已回退
sparse 热循环的 11 条 SPILL/RELOAD 不是"相邻冗余对"——它们之间隔着表达式计算，
是编译期显式管理的循环携带变量溢出。正确实现需要跨指令数据流跟踪 + 两个 translator
（translate / translate_gpr）同步维护 shadow 状态 + 失效逻辑，远超"低风险 peephole"。
已回退，二进制恢复全绿 95+98。

### 步骤2（云端 10-round job）：完成
.github/workflows/ci.yml 新增 benchmark-4d job（workflow_dispatch 手动触发，Linux x64 SysV），
跑 compare_dims.py --rounds 10 并上传 artifact + step summary。

### 步骤3（按需 GPR push/pop）：暂缓
实施中发现需要把 mask 贯穿 prologue/pops/epilogue/error_return 四处 + 两个 translator，
且 slot_effects 定义在 helper 之后（顺序问题）。属 ABI 敏感改动，风险高于预期，暂缓。

### 重大发现：意见1（ump 免翻译）也被证伪为"无收益"
实测：翻译 2 个函数的净开销仅 **2.24ms**（native 命令 87ms vs dump 85ms）。
进程启动本身 85ms，翻译占比 <3%。即使完全免翻译，对四维度比值（5-10ms 循环体）
几乎无影响。**修正 PROPOSAL_REVIEW 的判断：意见1 不值得立项。**

## 修正后的结论
本轮三个"看起来可行"的优化，两个（A1、意见1）在实测/实施中被证伪，
一个（B1）风险超预期暂缓。唯一确定落地的是云端测试基础设施。

四维度分数未变：arith ~57-60%、branch ~15%、sparse ~1%、calls ~7-16%。
诚实结论：在当前架构下，倒数三维度没有"低风险 + 确定收益"的优化空间了。

---

## 追加发现：内联 LOAD 的类型检查逻辑反转（真正 bug，已修）

在"大改"尝试中逐指令调试反汇编，发现旧版 `emit_inline_load` 的 type 检查是错的：
```
cmp r11, expect
jcc(0x84)  -> 注释写 "je ok"，但 jcc 把所有跳转 patch 到 SLOW path！
```
即：**handle 类型匹配（合法）反而跳 service，不匹配才继续**——
导致内联快路径从未真正执行，所有 LOAD 都走 service。这解释了之前
"内联 LOAD 无收益（1.0-1.2x）"的反常现象。

修复：`cmp r11,expect` 后 `je +10` 跳过下一条 HT_RAW 检查（合法→继续快路径），
只有既不匹配 expect 也不匹配 HT_RAW 才 `jne slow`。

- 全量回归 `95 examples + 98 guards` 全绿
- lang_array=42、lang_cit=17、oob 越界报错、sparse=63918 全部正确
- 此处是"大改"过程中定位到的真 bug，与前面证伪的 A1/意见1 无关

（大改的其余部分——编译期 offsetof 简化——因多轮 REX 编码错误与逻辑反转已全部回退，
仅保留这一处 bug 修复。）

---

## 极简内联 LOAD（2026-12-14 晚，已提交验证）

用户明确要求："错误用测试检查处理，速度不会因检查而加快"。据此重写 emit_inline_load：

- **热路径 15 条指令**（gcc -S + objdump 逐条验证字节，build/fastload.s）
- 去掉 enabled/type/state/alive 运行时检查——正确性由 95+98 全量回归保证
- 只保留 bounds 检查（越界仍跳 service 报 EK_RANGE）
- Block 字段偏移全部编译期 offsetof（data=0/size=32/stride=56），ctx 只留 base
- **结果寄存器改为 r10**（不是 rax）——修复两条连续 LOAD 时 dst=r0(rax) 被第二条覆盖的 bug
- 动态偏移 `add r11, off_reg` 需要 REX.B（r11 rm=3+8），不是 REX.R

关键 bug 修复链（本轮）：
1. type 检查 `je` 曾错误跳 slow（旧项目bug）——上一提交已修
2. 结果放 rax 时，两条 LOAD 连用后 rax 残留第二条值——改放 r10
3. mov r10,[r11] 编码 4D 8B 13（不是 03）
4. add r11,off_reg 编码 REX.W+B(0x49)，不是 REX.R(0x4C)

验证：95 examples + 98 guards 全绿；lang_array=42/lcit=17/oob报错/sparse=63918
性能：LOAD 部分 323→205ns；sparse median 2.0%→3.0%，best 1.5%→2.3%
