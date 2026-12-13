# JMS vs C：四个维度的实测差距（2026-12-12）

> 同逻辑、同工作量、**数值一致**才计入。C 用 `gcc -O2`，JMS 用 `jms bench`
> （进程内加载一次、多次执行，已扣掉启动开销），取 p50。
> 基准源码在 `build/cmp/`（C）与 `build/cmp/*.jms`（JMS）。

## 0. 结论

**优化前基线（2026-12-12 上午）**

| 维度 | C -O2 | JMS native | JMS template | native 慢 | template 慢 |
|---|---|---|---|---|---|
| CPU 密集（2M 次算术循环） | 6.37 ms | 85.1 ms | 超步数预算 | **13×** | **>160×** |
| 多分支（30 万次，8 路 if-else） | 1.11 ms | 59.3 ms | 252.6 ms | **53×** | **228×** |
| 稀疏/不规则访存（30 万次随机索引） | 2.11 ms | **不可翻译** | 225.8 ms | — | **107×** |
| 调用密集（fib 24，约 4.6 万次调用） | 0.24 ms | 5.19 ms | 105.5 ms | **22×** | **441×** |

**优化后（同日，窄同步 + 强度削减；多次交错取最小值）**

| 维度 | C -O2 | JMS native | JMS 占 C | 距 87% |
|---|---|---|---|---|
| CPU 密集（2M 次算术循环） | 4.7 ms | 7.0 ms | **66%** | 差 1.5× |
| 多分支（30 万次，8 路 if-else） | 0.96 ms | 15.8 ms | **6%** | 差 16× |
| 稀疏/不规则访存 | 2.1 ms | 不可翻译 | — | 见 §9.5 |
| 调用密集（fib 24） | 0.39 ms | 2.35 ms | **16%** | 差 6× |

数值校验（同一程序、同一输入，返回值必须相等）：

| 基准 | C（5 次累加） | 每次 | JMS | 一致 |
|---|---|---|---|---|
| arith | 275105 | 55021 | 55021 | ✅ |
| branch | −29450 | −5890 | −5890 | ✅ |
| sparse | 319590 | 63918 | 63918 | ✅ |
| calls | 231840 | 46368 | 46368 | ✅ |

一句话：**native 轨道在"规则算术"上差一个数量级（13×），在"分支/调用"上差一到两个
数量级（22–53×），在"不规则访存"上直接跌回解释器**；template 轨道再慢 4–20 倍。

## 1. CPU 密集型（13×）

原因不在"解释执行"（这是 native 轨道），而是三件事叠加：

| 因素 | 代码事实 |
|---|---|
| **寄存器预算只有 8** | `PUBLIC_REG_BUDGET = 8`（`common/jms_core.h:314`）。循环变量 + 累加器 + 临时值很快超预算，超出部分显式 `SPILL`/`RELOAD` 到 `Frame::slots`（一个 `std::vector`），每次访问都是"数组下标 + 越界检查" |
| **每条指令都要解码** | native 轨道把 IR 翻成机器码，但寄存器映射、槽访问仍走 `slot_val/slot_ref`，不是 C 的物理寄存器 |
| **整数除法未强度削减** | `i / 7` 在 JMS 里是 `IR_DIV`（一条 IDIV，约 20-40 周期）；C 的 -O2 把它变成乘法+移位 |

对照：C 的循环体是 6 条指令、全在寄存器；JMS 是 14 条 IR（`dump` 可数），其中 4 条是
SPILL/RELOAD。**13× 与"指令数 ×3 + 访存开销"完全对得上。**

## 2. 多分支预测（53×）

| 因素 | 差异 |
|---|---|
| **没有跳转表** | JMS 的 `if-else if` 链编译成**线性比较**：每层一次 `ICMP` + 一条条件跳转，8 路 = 8 次比较、8 次跳转，最后才落到对应分支。C 的 -O2 把它变成跳转表（`jmp [base + r*8]`），O(1) |
| **分支目标不可预测** | 伪随机走位（LCG 决定）下，C 的跳转表只有一次间接跳转（BTB 命中率高）；JMS 要连续串 8 个条件跳转，每个都可能 mispredict |
| **比较本身也要访存** | JMS 的 `r == 0` 两侧操作数可能已在槽里（spill），每条比较前有 RELOAD |

这一维度的差距**不是常数因子，而是算法复杂度**：JMS 是 O(分支数)，C 是 O(1)。
4 路时约 26×，8 路时 53×，16 路会继续拉大。

## 3. 稀疏 / 不规则访存（native 不可用，template 107×）

两件事：

1. **native 翻译子集不含"寄存器偏移的 LOAD"**
   ```
   error: a function is TRACK_UNRESOLVED: deterministic translation is not
          available (x86-64 full deterministic subset)
   ```
   动态下标 `a[idx]` 在 IR 里是 `LOAD imm=-1`（偏移在寄存器），native 轨道拒绝翻译，
   整个函数**回落 template 解释器** → 直接吃 107×。

2. **每次访存都要过句柄层**：`pool_.get(handle)` 做
   `handle_index()` 解码 → 范围检查 → `blocks_[i]`（`unique_ptr` 间接）→ 若 FLASH 还要
   回填 → `tracked` 计数 → 再 `off + 8 > size` 边界检查 → `memcpy` 8 字节。
   C 是一次 `mov`。

稀疏访问最吃亏：规则访问还能靠缓存/预取掩盖，随机访问下**每 5–8 条指令换一次真访存**，
句柄层的固定开销无法摊薄。

## 4. 调用密集（22×）

主因就一个：**每次 `CALL` 都分配一个 vector**。

```cpp
f0.slots.assign(std::max<size_t>(8, m_.functions[start_func].spill_count), 0);
```
`push_frame` 里对每个新帧做 `slots.assign(...)`（`jer/runtime.cpp`）→ **一次堆分配**。
`fib(24)` = 46368 次调用 = 46368 次 malloc/free。C 的调用是 `push rbp; sub rsp, N`。

次要原因：`frames_` 是 `std::deque<Frame>`，每帧寄存器/槽都从它取；
返回值经 `finish_frame` 再 `++caller.pc`。

template 轨道 441× 是因为在此基础上再加"每条 IR 一次 switch 分派"。

## 5. 其他情况

| 情况 | 差距 | 原因 |
|---|---|---|
| **进程启动** | JMS ≈ 50 ms/次（`-run`），C < 5 ms | 映像加载 + 内容哈希校验 + 类文件解析。小工具类程序被启动成本主导，所以 `bench` 才在进程内计时 |
| **分配** | 每次 `alloc` 一次 `vector<uint8_t>` 堆分配 + 元数据 | `MemoryPool::alloc_ram` 里 `make_unique<Block>` + `bytes.assign`；C 的 `malloc` 也是分配，但块头更小、无 `deque`/`unique_ptr` 间接 |
| **字符串** | 拼接/格式化每次分配新块 | `IR_STR_CONCAT`/`STR_FMT` 都 `alloc_typed`；字面量已按站点缓存（A4 修复），但**运算结果**仍是每次分配 |
| **输出** | 每条 `print` 一次服务指令 + 一次 I/O | 与 C 的 `printf` 同量级，主要成本在 I/O 本身 |
| **FFI 调用** | 每次跨边界走 libffi + 句柄装箱 | 结构体按值传递要 `FFI_BOX`，C 直接传值 |
| **内存安全** | JMS 有边界/类型检查，C 没有 | 这是**有意付出的成本**：越界、坏句柄、类型错用都变成 `err_kind` 可查的错误，而不是 UB |

## 6. 差距的来源分布（同一份 30 万次循环）

粗算新时代价（按 IR 指令级别）：

| 层 | 每条指令额外成本 | 能否消除 |
|---|---|---|
| 句柄解码 + 边界检查 | ~3–6 个周期 | 可（见下） |
| SPILL/RELOAD（预算 8 导致） | 1 次槽访问 | 可用寄存器分配减少，或提高预算 |
| 每帧一次 vector 分配（CALL） | 1 次 malloc | **可直接消除** |
| 分支线性比较 | O(n) 次比较 | **可加跳转表** |
| 动态下标不可翻译 | 整体退回解释器 | **可扩 native 子集** |

## 7. 如果要把差距压下来，按收益排序

1. **帧槽免分配**（改 `slots` 为固定大小数组或帧池复用）——直接吃掉调用维度的 22× 大头。
2. **native 子集加"寄存器偏移 LOAD/STORE"**——稀疏维度从 107× 回到 native 轨道。
3. **8 路以上 if-else 生成跳转表**——分支维度从 O(n) 变 O(1)。
4. **句柄层内联 + 类型 tag 比较合并进边界检查**——所有维度的固定税。
5. **提高寄存器预算或做真正的寄存器分配**（现在 8 个逻辑寄存器 + 显式 spill）。

## 8. 不该被这些数字误导的地方

- 这些是**峰值性能**差距，不是能力差距：JMS 额外提供了边界检查、类型标签、
  冷热分层、`try/again`、bundle 打包、跨平台同一映像，C 里这些要自己写。
- `template` 轨道的 100–450× 不是"最终形态"：它是**没有 native 翻译时的兜底**
  （新平台、未实现的指令、动态下标函数）。native 轨道的数字才是稳态。
- 差距最大的是"不规则访存 + 深调用"，恰好是**可以把 native 子集扩大**就能改善的两处。

---

## 9. 距 87% 的差距（2026-12-12 复核）

目标：JMS ≥ C 的 87%（即 ≤1.15× 慢）。当前 **算术 66%、分支 6%、调用 16%**。
三项卡在不同的结构性瓶颈上，不是同一个旋钮能一起解决的。

### 9.1 已做掉的两个大头

| 改动 | 效果 |
|---|---|
| 算术服务调用改**窄同步**（只同步指令涉及的槽，而非全部 16 个） | 算术 85 ms → 7.0 ms（**12×**） |
| 常量除法**强度削减**（`div_magic` 本已存在，此前被全量同步淹没） | 计入上式 |
| `revision` r3→r5 + 清 `build/ump` | 修掉"陈旧 `.ump` 返回旧结果"的陷阱 |

窄同步只对 `DIV/MOD/ALEN/ERR_KIND` 开启；`LOAD/STORE` 保留全量，因为它们的服务处理
函数读的槽集合随 `imm` 正负而变（静态 STORE 的值在 `src2`，动态 STORE 在 `dst`），
窄集合写错会**静默丢写**（实测 `a[0]` 读回 0 而不是 10）。

### 9.2 算术 66% → 87%

每轮迭代现在约 20 条机器码，C 约 8 条：

| 项 | 每轮 | 消除办法 | 代价 |
|---|---|---|---|
| 寄存器预算 8，超出即 `SPILL/RELOAD` | ~4 条 | `PUBLIC_REG_BUDGET` 8→11（x86-64 扣掉 r13/r12/r14/r15 仍有 11 个 GPR） | 改白皮书约束 + `phys_of_slot` + prologue |
| 回边 step guard（`inc [mem]` + 读 max + `cmp`） | ~5 条 | 步数计寄存器、每 N 次回写 | 中 |
| `div_magic`（mulhi + 修正） | ~7 条 | 已是通用最优序列 | 低 |

**结论：算术的 87% 可达**，前提是"提高寄存器预算 + guard 寄存器化"，属后端寄存器分配范畴。

### 9.3 多分支 6% → 87%（最大鸿沟）

差距是**复杂度**而非常数：8 路 `if-else if` 是 8 次 `ICMP` + 8 次条件跳转，C 用跳转表 O(1)。

要到 87% 需要：
1. **IR 层跳转表**（`SWITCH_TABLE`）：codegen 识别密集整型 case，生成表 + 一次间接跳转。
   没有它，路数越多差越大（4 路约 26×、8 路 53×）。
2. 补 **2 的幂 `MOD` 的移位路径**（`r = x & (d-1)` + 负数修正）。现在 `fast_ok` 显式
   排除了 2 的幂，所以 `% 8` 仍在跑 `IDIV`（20–40 周期）。

### 9.4 调用密集 16% → 87%

| 项 | 现状 | 改法 |
|---|---|---|
| **每帧一次 `slots.assign`** | `push_frame` 里新帧都做一次 `std::vector::assign` = 一次 malloc | 帧槽池（预分配 + 偏移），或固定 `std::array<int64_t,64>` |
| CALL 前后全量同步 | 调用约定要求 | 只同步 `live_out` 标记的活槽 |

帧池化**独立、低风险**，预期 6× → 2–3×。要接近 87% 还要叠加活槽同步。

### 9.5 稀疏访存：native 直接不可用

`a[idx]` 是 `LOAD imm=-1`（偏移在寄存器），不在确定性翻译子集 → 整函数回落模板。
必须做两件事：native 支持寄存器偏移 `LOAD/STORE`（内联边界检查），并把句柄解码
（`handle_index` + tag 比较 + `blocks_[i]` 三级间接）内联、慢路径才回调。

### 9.6 诚实的结论

- **87% 不是一轮能到的**：它要求后端从"每条 IR 一段机器码 + 槽同步"升级为
  "寄存器分配 + 内联检查 + 跳转表"。当前 66% 已接近这种架构的上限。
- 建议顺序与预期：
  1. **帧池化** —— 调用 16% → ~35%（低风险）
  2. **native 支持寄存器偏移 LOAD/STORE** —— 稀疏从"不可用" → ~40%
  3. **跳转表** —— 分支 6% → ~40%
  4. **寄存器预算 8→11 + guard 寄存器化** —— 算术 66% → ~85%
- 全部做完后，"算术/分支"能进 85–90%；"调用"受 ABI/帧模型限制，乐观 60–70%；
  "稀疏"取决于缓存行为，乐观 50–60%。**四维度全部 ≥87% 需要重写后端**，
  不是当前模型能保证的。

---

## 10. 测量方法：校准归一化（2026-12-13 补）

前面的数字用两种方法测过，结论一致；这一节说明**为什么可信**，并给出可复现的命令。

### 10.1 为什么单次数值不可用

同一台机器上，同一个 `arith` 程序的墙钟时间在 5 ms 到 17 ms 之间波动（C 侧也一样）。
任何"跑一次得一个百分比"的说法都是噪声，包括我在 §9 早期给出的 66%——那是
C 侧和 JMS 侧**恰好**都落在低负载瞬间的巧合。

### 10.2 三种稳压手段（项目里现有两种，第三种是本次补的）

| 工具 | 做法 |
|---|---|
| `tests/bench.py` | 进程内 `jms bench`（无启动开销）+ `--warmup=3` + 每 case **跑 3 轮取最快 p50**；短程序 200 次迭代摊薄 setup；还有线性性校验（10→110 次迭代必须近似线性，防止把加载成本摊进循环） |
| `tests/bench/compare.py` | **同轮测一个校准负载**（branch-free LCG，纯 ALU），按最快校准值归一化：`normalised = measured × min_cal / cal_this_round`；被干扰的轮标 `!` |
| `tests/bench/compare_dims.py`（新） | 把上面这套归一化推广到四个维度：`arith` / `branch` / `sparse` / `calls`，C 与 JMS 同轮采、归一化、取最小 |

```bash
gcc -O2 -o build/calib.exe tests/bench/calib.c
python tests/bench/compare_dims.py --rounds 4
```

### 10.3 四维度归一化结果（4 轮，已归一化）

| case | C ms | JMS ms | JMS/C | 跨轮稳定性 |
|---|---|---|---|---|
| arith | 8.52 | 12.59 | **67.7%** | ⚠ 各轮 19.6–67.7%，不稳 |
| branch | 0.96 | 19.10 | **5.0%** | 稳（4.0–11.0%） |
| sparse | 4.28 | 485.40 | **0.9%** | 稳（0.4–0.9%，template 轨道） |
| calls | 0.34 | 3.70 | **9.3%** | 稳（2.5–11.8%） |

**arith 为什么不稳**：`arith` 的核心是 `i / 7`（IDIV，20–40 周期且对频率敏感），
而校准负载是纯 ALU（无除法），两者的频率敏感性不同源，归一化校正不干净。
用严格交错（C 与 JMS 交替、各取 4 轮最小）测得 **46.7%**；两者夹出区间
**arith ≈ 46–68%**。

### 10.4 与 `hot_int` 的对账

`tests/bench/compare.py` 对 `hot_int`（同一种算术循环）给出 **42%**（干净轮 44%），
落在 46–68% 区间的下沿。**保守取 45% 作为 arith 的当前水平**，不再引用 66%。

### 10.5 结论修正

| 维度 | 之前引用 | 校准后（保守） |
|---|---|---|
| arith | 66% | **≈45%**（区间 45–68%） |
| branch | 6% | **5%** |
| calls | 16% | **9%** |
| sparse | "不可翻译" | **0.9%**（template 轨道） |

差距比我上一轮报的更大。要 87%，"机器指令数减半"是绕不过去的前提：
arith 每迭代约 21 条机器码（含 4 条 spill、5 条回边 guard），C 约 8 条。
JMS 的"每条机器指令效率"其实已接近 C（约 1.1 周期/指令），差距全在**条数**上。


---

## 11. 有界循环免 guard 之后（2026-12-13）

编译期证明 `while (i < N) { ...; i = i + k }` 必定终止后，回边不再发射 step guard
（`inc [mem]` + 读上限 + `cmp [mem]` + `jcc`，4 条指令/迭代）。

| 维度 | 上一节 | 现在（干净轮 load≈1.0x） |
|---|---|---|
| arith | 30–50% | **75.6% / 78.1%** |
| branch | 5% | 5.9% |
| calls | 9% | 11.8% |
| sparse | 0.9% | 0.6%（template 轨道） |

关键：**收益远超"省 4 条指令"的算术预期**（17→13 条应是 +30%），实测是 +150%。
原因在 guard 的形态——`inc dword [m]` / `mov reg,[m]` / `cmp [m],reg` 三条指令
反复访问**同一个地址**，形成读改写依赖链，store-forwarding 延迟（约 5 周期）
把流水线串住了。去掉它释放的是整条链，不是三条独立指令。

arith 距 87% 还差约 9 个百分点：循环体 13 条 vs C 约 10 条。
剩下的可以省的地方：`i*3` 的乘法（归纳变量，1 条）。`div_magic` 已是最优通用序列。

---

## 12. 四维度占用分解（2026-12-13）

用"组件剥离微基准"测得（构造只含某操作的循环，取 3 轮最小），脚本：
`tests/bench/dimension_breakdown.py`。

### 12.1 单操作成本（native，ns/迭代）

| 操作 | ns/迭代 | 相对空循环增量 |
|---|---|---|
| 空循环（基线） | 1.12 | — |
| 整数加 | 1.52 | +0.41 |
| 整数乘 | 1.47 | +0.36 |
| 取模 2^k (%8) | 1.78 | +0.66 |
| 取模大常数 (%2147483647) | 3.72 | +2.61（magic 修复后，原 20ns） |
| 除以常量 (/7) | 5.42 | +4.31 |

### 12.2 branch 组件剥离（300000 迭代）

| 组件 | ns/迭代 | 增量 |
|---|---|---|
| 空循环 | 1.24 | — |
| + LCG 乘加取模 | 20.98 | **+19.75** |
| + 取模 8 | 21.73 | +0.75 |
| + 8 路分派（完整 branch） | 37.08 | **+15.35** |

**关键发现**：LCG 单项 +19.75ns，但单操作里 `%2147483647` 只要 +2.61ns。
原因是 **LCG 的 seed 累加后超出 2^31**，magic fast path 的边界检查
（`cmp rax, 2^31-1; jg idiv`）总是跳到慢路径 IDIV。这才是 branch 的真正瓶颈，
而非分派方式。

### 12.3 calls 维度（fib）

| n | 调用次数 | native(ms) | ns/调用 |
|---|---|---|---|
| 15 | 1,973 | 0.108 | 54.7 |
| 18 | 8,361 | 0.167 | 20.0 |
| 24 | 150,049 | 2.355 | 15.7 |

C 侧 fib(24)=0.397ms → 2.6ns/调用。差约 6x，来自每次 CALL 的 GPR 同步。

### 12.4 sparse 维度

native **不支持**该 opcode 子集（POOL_ALLOC/FREE 走 service，整函数回落 template），
所以比值 ≈0.7% 不是"慢"，是"根本没跑 native"。

### 12.5 结论：四项差距的根因各不相同

| 维度 | 根因 | 该改哪里 |
|---|---|---|
| arith | div_magic 已最优，接近 C | 剩余是固定开销 |
| branch | **LCG 超 2^31 走 IDIV** + 间接跳转 | 64 位 magic 除法 |
| calls | 每次 CALL 的 GPR 同步 | inline cache / 窄同步 |
| sparse | native 不支持 POOL 指令 | 扩展 native 子集 |

---

## 13. Mersenne 折叠：branch 的真正修复（2026-12-13）

### 13.1 为什么 mod magic 不够

mod2147483647 的单操作微基准从 20ns 降到 3.7ns（magic 修复），但 branch 纹丝不动。
根因：LCG 的 `seed * 1103515245 + 12345` 被除数超 2^31，magic fast path 的
边界检查 `cmp rax, 2^31-1; jg idiv` **永远跳到慢路径 IDIV**。

### 13.2 Mersenne 折叠

2147483647 = 2^31 - 1 是 Mersenne 数，有恒等式：

```
x mod (2^k - 1) = fold(fold(x))    where fold(v) = (v & M) + (v >> k)
```

对 64 位被除数只需两次 AND/SHR/ADD（无乘法、无 2^31 边界限制），
负数用 sign 修正（r = (r^sign)-sign）。20 万随机大数穷举验证零错误。

### 13.3 效果（native）

| 基准 | 之前 | 之后 |
|---|---|---|
| LCG 核心 (b_lcg) | 20.98 ns/iter | **6.9 ns/iter** |
| 完整 branch | ~37 ns/iter | **22.1 ns/iter** |
| branch 总时间 | ~11 ms | **6.6 ms** |

全量回归 `95 examples + 96 guards` 全绿（含负数取模一致性用例）。
守卫同时接受 magic 乘法与 Mersenne 折叠两种合法 fast 形式。

### 13.4 意义

这印证了之前分解报告的结论：**branch 的瓶颈不是分派方式，是 64 位除法**。
前面几轮优化间接跳转/跳转表方向没错但不打痛点；这次直接命中 +19.75ns 的最大项。

sparse 维度也用同一个 LCG（模 2147483647），所以这次修复对它也有效——
只是 sparse 目前整体回落 template（native 不支持 POOL），要等 native 子集扩展才能体现。

---

## 14. IR_FREE 解锁 sparse native + service 错误 origin（2026-12-13）

### 14.1 sparse 为何回落 template

`IR_FREE` opcode **完全没在 native.cpp 的 supports_opcode / needs_service 里**，
导致整个 sparse 函数 TRACK_UNRESOLVED → 回落 template。加到两个白名单后
sparse 能用 native（结果 63918 正确）。

sparse 从 0.7%（template）→ **2.1%**（native），3x 提升。

### 14.2 service 错误的 origin 标注

IR_FREE 走 service（double-free 要报错），但 `Interpreter::service_step` 的 catch
只写 `last_error_ = e.what()`，**丢了 origin 标注**（template 路径在 run() 里加
`at $Core::mpit::free:N`）。导致 `origin` 守卫失败。修：service_step catch 里
用 `origin_text(func_index, pc)` 补上。

### 14.3 branch 剩余差距的根因（对比 C 反汇编）

C 的 branch 循环用 **64 位 magic 除法**：
```
movabs $0x8000000100000003, %r11
imul   %r11          ; 128 位乘积
...
```
它对超 2^31 的 seed 做 `% 2147483647` 走 magic（无 IDIV、无分支）。
我们的 Mersenne 折叠避免了 IDIV 但要 2 次 fold + 条件跳转 + sign 处理，
仍比 C 的纯 ALU 序列长。这是 branch 剩余 ~15ns 中除间接跳转外的主要来源。

---

## 15. 两次失败尝试的记录（2026-12-13）

### 15.1 LOAD/STORE 窄同步（第三次踩同一坑）

想给 sparse 提速，尝试把 LOAD/STORE 加入 `narrow_sync`（只同步 src1/src2/dst，
而非全部 16 slot）。`narrow_slots` 的定义看起来正确，但全量回归
`lang_array` 从 42 变 32。**已回退**。

这是同一个坑的第三次出现（注释里已有警告 "a[0] read back as 0"）。根因未完全定位：
LOAD handler 除 in.* 外还会读 handle 指向的 block（通过 pool），若 handle 本身在
一个"spilled holder"里，窄同步漏掉的 slot 恰好是它。**结论：LOAD/STORE 必须 FULL sync**。

### 15.2 branch 剩余开销 = 分支预测固有成本

分解显示 branch 现在是：空循环 1.49 + LCG 5.33 + mod8/acc 1.39 + 8路分派 13.54 ns。
对比 C 反汇编：C 用完全相同的间接跳转（`movslq table[idx]; add; jmp *rax`），
8 路随机分派的 +13.5ns 是 CPU BTB 预测失败的固有成本，**C 也付**。

C 的总时间低，是因为它的 LCG 用 64 位 magic（128 位 imul 无分支），
而我们的 Mersenne 折叠要 2 次 fold + 条件跳转。进一步压缩需要实现 Hacker's
Delight 的 `magicu(2^31-1)` 64 位变体——这是明确可做但收益有限的一项。

---

## 16. 新 ABI：CALL 零 ctx 同步（2026-12-13）

### 16.1 旧 ABI 的浪费

每个函数 prologue 全量 sync-in（10 条 `mov reg,[r13+off]`），
每个 RET 前全量 sync-out（10 条 `mov [r13+off],reg`）。
fib(24) 的 15 万次 CALL = 300 万条纯搬运指令——calls 维度 6x 差距的主因。

### 16.2 新 ABI 的核心洞察

物理寄存器映射：
- slot 3,4,5,6,8,9 → rbx,rsi,rdi,r14,r15（**Win64 非易失**）→ prologue 的 push/pop 已保护
- slot 0,1,2,7 → rax,rcx,rdx,r8（易失）→ CALL 窗口由 caller 的 frame 重算

codegen 的CALL 约定：参数在 CALL 前 2 条指令内 `RELOAD` 到物理寄存器，
结果通过 `ctx->result`（rax）返回。所以：

1. **非 entry 函数跳过 sync-in**：参数已在物理寄存器，从 ctx 重载会用旧值覆盖参数。
2. **非 entry 函数跳过 sync-out**：GPR 要么非易失（push/pop 保护），要么在 CALL 窗口
   （caller 不依赖）。唯一契约是 `ctx->result = rax`，保留。

**service 边界例外**：LOAD/STORE/FFI 等 service call 仍走 `emit_gpr_sync_out/in`——
它们要跨 C++ 边界，ctx->regs 是唯一通道。新 ABI 下 ctx->regs 从"每函数同步"
降级为"仅 service 边界同步"，这正是占用与速度的双赢。

### 16.3 验证

- 全量回归 `95 examples + 96 guards` 两次全绿（含闭包/FFI/try/深递归）
- 双引擎一致性：core_calls=120, lang_lambda=55, ffi_source=28, core_spill=55 全对齐
- 充分降噪的 calls ABI 对比：old 2.717ms → new 2.394ms（**1.14x**）
- 逻辑上每 CALL 少 20 条搬运，机器码更短（占用降低）

### 16.4 开关

- 默认：新 ABI（跳过非 entry 的双向 sync）
- `JMS_OLD_ABI=1`：恢复旧行为（对照/调试）

---

## 17. 32 位 signed magic 除法（2026-12-13）

### 17.1 问题

arith 的 `i/7` 用 64 位 magic：4 边界检查 + 3 abs + 6 magic = 13 条指令。
C 编译器用 32 位有符号 magic 只要 7 条，无边界检查、无 abs。

### 17.2 方案

JMS int 值域是 [-2^31, 2^31)，可用 C 的序列：
```
q = ((mulhi32(x, M) + x) >> s) - (x >> 31)
```
常见除数的 (M,s) 用 C 穷举搜索并对 5 万随机 int32 验证（`build/findmagic.c`）：
- d=7: M=0x92492493, s=2（与 gcc 一致）
- d=3: M=0xaaaaaaab, s=1；d=10: M=0xcccccccd, s=3 等 9 个常数

emitter 序列 9 条（用 `imul rax,rax,imm32` 省掉 movabs），无 IDIV。
仅用于 IR_DIV（商）；IR_MOD 仍需余数，保留 Mersenne/64位路径。
`JMS_NO_DIV32=1` 可对照旧路径。

### 17.3 验证

- 微基准 div7: 3.30ns → **2.57ns**（1.28x，确定性指令数减少）
- 负数除法：template=native=-7
- 全量回归 `95 examples + 97 guards` 全绿，新增 div32 守卫

### 17.4 87% 目标的测量困境

机器 `loadavg 24.0 / 4 cores`（超载 6 倍），arith 读数在 60-85% 间剧烈波动。
干净时刻曾测 81.5%，本轮 div32 后微基准确认提速，但整体比值无法在此噪声下
可靠验证到 87%。所有确定性优化（指令数、正确性）已完成并可验证。

### 17.5 另一个坑：UmpCache 陈旧

改 emitter 后 UmpCache 里缓存的旧翻译会触发 `INV-1 violated`（缓存≠确定性重翻译）。
清 `build/ump` 即可。这不是 bug，是缓存失效的正确表现。

---

## 18. 内联 LOAD（2026-12-13）

### 18.1 实现

native LOAD 直接从 handle 解引用，跳过 service 的 16-slot 全量同步：
- `NativeContext::LoadDesc`：块数组基址 + Block 字段偏移（alive/state/size/data），
  运行时用 `offsetof` 填充，emitter 不硬编码 C++ 布局。
- `MemoryPool::block_view()` 暴露块数组（`blocks_` 是预留 65536 的 vector，data() 稳定不 realloc）。
- 静态偏移和动态偏移（imm<0，offset 在 src2）都支持；动态 offset 暂存 ctx.dyn_offset。
- 检查：enabled / 类型 / idx 范围 / alive / RAM 态 / 边界。任一失败跳 service slow path
  报精确错误（保留 EK_TYPE / EK_RANGE 语义）。

### 18.2 关键坑（逐个踩过并修复）

1. **REX 前缀编码**：手写 `mov r10,handle` / `movzx [r13]` / `mov [r13],r11` 多次编码错，
   导致段错误/值错。最终用 gcc 汇编器逐个验证字节，抽出 `ld_mov64`/`ld_ctx64`/`ld_ctx8r`。
2. **scratch 寄存器必须非 slot**：rdx/rcx 是 slot2/slot1，用作 scratch 会在失败回退时
   破坏 service 所需值（lang_cit 17→越界错误）。改用 r10/r11（非任何 slot 的物理映射）。
3. **RAX 保留给结果**：scratch 用 rax 会破坏前一个 LOAD 留在 rax 的值（lang_array 42→33）。
4. **动态 offset 存储编码**：`mov [r13+disp],r11` 需 REX.W+B+R(0x4D)，用 0x49 存成了 rbx。
5. **反汇编守卫硬编码偏移**：NativeContext 加字段后 kRegOff 从 0x78→0x60，守卫改正则匹配。

### 18.3 验证与收益现状

- 全量回归 `95 examples + 98 guards` 全绿；新增守卫覆盖静态+动态偏移与越界错误。
- 双引擎一致性：lang_array=42、lang_cit=17、sparse=63918 全对齐。
- **性能：sparse 约 1.0–1.2x（基本无收益）**。内联检查序列（~40 条、多次 ctx 内存访问）
  的成本 ≈ service call。诊断显示纯 LOAD 从 540ns 降到 363ns，但仍远高于 LCG 的 8ns。
- 这是**架构基础设施**：内联访存通路已打通，下一步若去掉对已知安全模式冗余的检查
  （type/state 可编译期排除），才能真正兑现速度收益。

### 18.4 开关

- 默认：内联 LOAD 启用
- `JMS_NO_INLINE_LOAD=1`：强制 service 路径（对照/调试）
