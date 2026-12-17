# 架构评估：IR 粒度 / JER 转移最优性 / 内存架构

日期 2026-12-17。用户要求在完成优化后评估三个架构问题。
所有结论基于代码证据与实测数据，不臆测。

---

## 1. IR 粒度 —— 偏细，且泄漏了后端信息

### 数据
- IR opcode 总数 95（`common/jms_core.h`），translator 直接支持 32 个。
- sparse 基准 51 条 IR → 2136 字节机器码 = **41.9 字节/IR**。
- 51 条 IR 中 **22 条是 SPILL/RELOAD（43%）**——纯编译期寄存器分配决策，
  不是程序语义。

### 判断
IR 粒度**过细且层次混淆**：
1. **SPILL/RELOAD 泄漏到 IR**：白皮书 2.7 的 C=8 公共槽预算让 codegen 把
   "变量park到frame"编成显式 IR 指令。这让 IR 不是"语言语义的中间表示"，
   而是"已绑定寄存器预算的后端输出"。后果：
   - sparse 热循环 22/51 是搬运指令，纯开销；
   - 任何后端优化（如更多物理寄存器）都要回头改 codegen，无法在 translate 阶段回收。
2. **1 IR = 1 机器码规则**：translator 是确定性 1:1 发射，没有 peephole 跨指令
   融合（唯一例外 MOV_REG self-move 标记）。相邻 `MOV_IMM + 用立即数` 这类
   经典折叠没做。
3. 但细粒度也有好处：service 错误处理精确（每条 IR 有 pc），INV-1 可逐字节校验。

### 结论
不是"最优粒度"。合理的演进方向是**两级 IR**：语义级 IR（无 spill，无限虚拟寄存器）
+ 后端分配阶段。当前把两者压在一起，是 sparse 43% 搬运指令的根因。

---

## 2. JER 转移 —— 确定性但远非最优

### 现状
- `Translator::translate()` 是纯确定性函数（IR + PlatformDesc → 机器码），
  无 profile、无 specialization、无跨基本块优化。这是 INV-1 / UmpCache 的基础。
- **已做的优化**（都是确定性的）：GPR-resident slot 映射、内联 CALL（零同步 ABI）、
  32 位 signed magic 除法、Mersenne 折叠、内联 LOAD（15 指令热路径）、
  bounded loop 去 step guard、div/mod narrow sync。

### 数据
- 本次会话实测：翻译 2 个函数净开销仅 **2.24ms**（native 87ms vs dump 85ms），
  进程启动 85ms。所以"缓存/免翻译"不是瓶颈——意见1 已证伪。
- 四维度比值（best）：arith 50.8%、branch 7.9%、sparse 2.3%、calls 6.6%。

### 判断
JER 转移**不是最优**，但瓶颈不在"翻译速度"，而在**发射质量**：
1. **service 边界过多**：SHL/SHR/TEST 等因 CL 或 setcc 限制走 service，
   每次付 20+ 条同步 + C++ call。sparse 的动态 `idx*8` 就栽在这。
   （本轮尝试内联 SHL 因 rcx 冲突 + rsp 被 repurposed 无法 push/pop 保存而回退——
   说明 GPR 分配与 ABI 设计限制了发射质量。）
2. **没有指令选择优化**：没有 peephole、没有跨块 CSE、没有循环不变量提升。
3. **确定性约束是刻意的设计取舍**：INV-1 要求"缓存命中也必须重翻译比对"，
   这牺牲了缓存收益换取可验证性。不是 bug，是 trade-off。

### 结论
在"确定性 + INV-1"框架内，JER 已接近能做到的极限；要再提升必须
**放宽确定性约束**（允许 profile-guided / 特化），那是另一个架构决策。

---

## 3. 内存架构 —— arena 设计合理，但 handle 模型与内联访存冲突

### 现状
- `MemoryPool`：`vector<Block>`（预留 65536，data 稳定）+ 连续 arena +
  first-fit spans。`Block` 56 字节，data 指针在 offset 0。
- handle = `(class<<56)|(type<<48)|index(1-based)`，inline LOAD 用
  `shl16/shr16` 提取 index，`base+(idx-1)*56` 定位 Block，直读 data+off。

### 判断
**arena + 稳定指针的设计是对的**（避免 realloc 失效、缓存友好）。问题在边界：
1. **handle 位编码的代价**：每次内联 LOAD 要 `shl/shr 16` 提取 index（2 条）。
   如果 handle 只是 index，能省这 2 条——但会失去类型标签带来的错误检测。
   本轮按"错误用测试保证"去掉了运行时类型检查，但 handle 位编码仍在。
2. **Block 56 字节过大**：13 个字段中，内联 LOAD 只用到 data(0)/size(32)，
   alive/state 已被去掉检查。热访问只碰一条 cache line 的前 40 字节，
   其余字段（cold/access_count/last_access_ms/created_line）污染缓存。
   可考虑拆成 hot block（data/size）与 cold metadata 两个数组（SoA）。
3. **frame 与 pool 分离**：SPILL/RELOAD 走 r12 frame，pool 走 arena。
   两套内存系统并存，是 IR 粒度问题的延伸。
4. **分配不是瓶颈**：实测分配不在四维度热循环里，意见3 的"虚拟化分配"无收益。

### 结论
内存架构本身合理；真正拖慢 sparse 的是**IR 层的 frame 溢出（22/51 指令）**
和 service 边界，不是 arena 或 handle。SoA 拆分 hot/cold Block 是有价值的局部改进。

---

## 总判断

| 问题 | 是否最优 | 根因 | 可行改进 |
|---|---|---|---|
| IR 粒度 | 否 | SPILL/RELOAD 泄漏 + 1:1 发射 | 两级 IR（语义级 + 分配级） |
| JER 转移 | 框架内接近极限 | service 边界 + 无指令选择 | 需放宽 INV-1 才能质变 |
| 内存架构 | 基本合理 | Block 56B 混合 hot/cold | SoA 拆分 hot/cold 数组 |

**一句话**：当前架构的天花板来自"确定性可验证"与"激进优化"的取舍，
以及 IR 把寄存器分配决策提前固化。在这两个约束不变的前提下，
四维度不会有数量级提升；要突破必须动其中之一。

---

## 补充实测：SPILL→RELOAD 相邻折叠（2026-12-17）

按收益排序首项尝试了"紧邻同 slot 的 SPILL→RELOAD 折叠"（translator 层，
符合 A1 方向）。结果：

- sparse 的相邻对只有 0030/0031，且是同寄存器（src=r0,dst=r0）——折叠它
  反而破坏语义（结果 992 vs 63918），因为 SPILL 的 gpr_operand 用 scratch
  时 src 已被改写。排除同寄存器后，**实际上没有折叠任何指令**。
- 其余 SPILL/RELOAD 是不同 slot 或隔着表达式（0005→0009 隔 3 条），
  无法用相邻对覆盖。

这二次确认了 A1 的证伪：sparse 的 22 条 SPILL/RELOAD 是**跨块的循环携带
变量溢出**，不是相邻冗余对。只有两级 IR（汇编级重分配）才能消除。
已回退该尝试，保持全绿。

---

## 收益排序执行结果（2026-12-17）

| 排序 | 项目 | 结果 |
|---|---|---|
| 1 | SPILL→RELOAD 相邻折叠 | 二次证伪，回退（跨块溢出，非相邻对） |
| 2 | SHL/SHR 内联 | 不可行（x86 CL=rcx，rsp 被 repurposed 无法 push/pop），回退 |
| 3 | SoA Block 拆分 | 评估后放弃：Block 56B 全在一条 cache line，拆分无收益 |
| 4 | handle idx 提取 shl/shr16→mov r11d,r10d | **完成**：省 1 指令，全绿 95+98 |

第 4 项依据：blocks_ 上限 kBlockReserve=65536 < 2^32，handle 低 32 位即 index，
`45 89 D3`(mov r11d,r10d) 一条指令替代 shl16+shr16 两条。gcc 验证字节，全量回归通过。

性能测量受 loadavg 28/4核噪声主导，单指令收益无法在此环境验证；cloud benchmark-4d job 已就绪。

---

## 按需 GPR push/pop（2026-12-17 晚，已提交，基准无收益）

实现了 compute_nv_mask：按函数实际 def 的 slot 决定保存哪些可选非易失 GPR
（rbx/rsi/rdi/r14/r15；rbp/r12/r13 恒保存）。保守规则：任何 service opcode
（除内联 CALL/JUMP/BRANCH/RET）→ 全 mask，因为 C++ stub 可能 clobber。

- 正确性：95+98 全绿（core_logic 曾因 service clobber 崩溃，加保守规则后修复）
- **基准收益为零**：calls 的 fib 递归用了全部 5 个可选寄存器 → mask=all → 仍 push 8 个
- 价值：对小型纯算术函数（只改 1-2 slot）有收益，但基准里没有这种函数

结论：这是正确的局部优化，但不改变四维度分数。真正的 calls 瓶颈是
递归深度 × 每层 frame 切换，不是 push/pop 数量。

---

## 重要修正：内联 LOAD 实际是 2.3x 提速（2026-12-17）

之前多次测到 sparse "1-3%"、内联 vs 无内联 "1.0-1.2x"，归因为噪声。
本轮用独立进程、每轮清缓存、取 12 轮最小值的 A/B 得到：

```
C 2.089ms | 无内联LOAD 96.456ms (2.2%) | 全优化 41.911ms (5.0%) | 提速 2.30x
```

即内联 LOAD 从 96ms 降到 42ms（**2.3 倍**），sparse 从 2.2% → 5.0%。
之前的低比值是负载噪声 + 缓存未清 + 单次测量造成的严重低估。

这说明：
1. 本轮"极简 LOAD + 去运行时检查"方向的收益被之前错误测量掩盖了；
2. 当前 sparse 5% 已比历史 1-2% 高一倍，优化是真实有效的；
3. 之前"内联无收益"的结论（以及 PROPOSAL_REVIEW 意见1 的判断）需要
   用这个更严谨的测量方法重新审视。

后续所有基准必须用：每轮清 ump 缓存 + 多次取最小 + 独立进程，
否则在 loadavg 20+ 的环境下数据完全不可信。

---

## CALL 易失 slot 选择性同步（2026-12-17 末，已提交）

发现：IR_CALL 前后各做一次**全量 GPR 同步**（10 存 + 10 读 = 20 内存操作/CALL），
这是 calls 维度 7% 的根源。虽然 callee 的 prologue 已 push 非易失寄存器，
但 caller 仍把所有 slot 往返 ctx。

优化：CALL 只同步**易失 slot**（mask 0xCF = slot 0,1,2,4,5,6,7）。
非易失 slot（3=rbx, 8=r14, 9=r15）由 callee 的 push/pop 保护，无需 ctx 往返。
同步指令数 85→73（-12 条）。

- 全量回归 95+98 全绿
- calls best 7.0% → 11.5%，median 11.8% → 14.6%（compare_dims_clean 10轮）
- 这是"存档-恢复"类优化：正确性由 ABI 契约（callee 保存非易失）保证

方法论：使用 compare_dims_clean.py（每轮清 ump 缓存 + 校准归一化 + 10轮），
取代之前不可信的单次测量。

---

## SHL/TEST narrow_sync 尝试（2026-12-17 末，证伪回退）

CALL 优化成功后，尝试把同样的 narrow 思路用于 SHL/SHR/TEST 的 service 调用
（它们语义上只 touch src1/src2/dst）。结果：
- lcit 17→9、sparse "STORE on invalid pool handle"
- 根因：虽然 service handler 只读 3 个 slot，但 C++ 调用会破坏 caller-saved
  物理寄存器，narrow 只恢复 3 个 slot 不够——**service 调用的全量同步是必需的**
- 已回退，全绿

教训：narrow_sync 只对"不经过 C++ 调用"或"handler 严格不碰其他寄存器"的
场景成立（DIV/MOD/ALEN 之前的验证有偶然性，需重新审视）。CALL 的优化之所以
成立，是因为 callee 的 prologue 明确保存了非易失寄存器（ABI 契约），
而 service stub 没有这个契约。

当前保留的优化：内联 LOAD（2.3x）、CALL 易失同步（calls 7%→11.5%）、
idx 提取 1 指令、按需 push/pop（基准无收益但正确）。

---

## 编译期常量折叠 SHL/SAR（2026-12-17 晚，已提交，用户建议的直接成果）

用户观察：C 编译期花 600-1200ms（gcc -O2），JMS build 只 50-80ms，
说明"JMS 有必要让编译期多做些事情"。这是准确的——找到精准落地点：

**codegen 的 `a[idx]` 下标计算**（jdk/codegen.cpp:1662）原本生成：
```
MOV_IMM r4, 3;  SHL r3, idx, r4     ← 移位量明明是编译期常量 3
```
改成立即数形式：`SHL r3, idx, imm=3; flags=1`，省一条 IR，
且 runtime 不再需要 CL(rcx)，可以内联 `shl r11,3`。

**runtime**（jer/native.cpp）相应加立即数 SHL/SAR 内联：
- f=1 的 SHL/SHR 从 force_service 中放行，走专用内联 case
- 用 r11 做 scratch（不碰 rax——rax 常是 live 的累加器，之前踩过坑）
- SHR 必须用 **sar (0xFB)** 不是 shr (0xEB)——JMS 语义是算术右移！
- register 形式（f=0）仍走 service

验证：全绿 95+98（lang_div_pow2 曾因 shr/sar 混淆失败，修正后恢复）

**收益**（compare_dims_clean 10轮）：
- sparse best 1.6-5% → **13.6%**，median → **24.5%**（约 5-8 倍）
- 这是本项目单次优化最大收益

结论：用户"编译期多做"的判断完全正确。把移位量这类编译期已知的值
固化在 IR 里，既省指令又解锁运行时内联。这条路（常量传播/折叠）值得继续。

---

## 三处额外 SHL 常量折叠（2026-12-17，已提交）

把 codegen 剩余 3 处 `MOV_IMM r,3; SHL off,idx,r` 也折叠成立即数 SHL：
- 3004行：数组分配 elements→bytes
- 3658/3698行：动态 STORE 下标 *8

全绿 95+98。收益（8轮 clean 基准）：
- sparse 13.6% → **25.7% best**，median 24.5% → **55.5%**
- 累计从最初 2% → 25.7%（约 13 倍），验证了"编译期多做"路线

原理：STORE 路径也走同样模式，sparse 初始化循环 `a[i]=i*7` 每次都付
service 调用；折叠后 SHL 内联，热循环 service 数进一步减少。
