# 四项优化提议 —— 框架核查与不合理清单

核查日期：2026-12-14。逐条对照现有实现，标注「已存在 / 部分成立 / 不成立 / 有风险」。
所有结论附代码位置，避免臆断。

---

## 意见 1：使用 ump 并增强，使 JER 不用每次都进行 IR 翻译

**核查结论：部分成立，但现状与想象相反——ump 已在用，且它从没省过翻译。**

证据：
- `UmpCache` 已实现（`jer/native.h:161`，`jer/native.cpp:2010-2075`），
  带 magic/version/平台指纹/msrt_hash/checksum 五重校验，命中会 load。
- **`JER::translate()`（`jer/runtime.cpp:2929-2968`）先无条件 `tr.translate()` 生成 `nf`，
  之后才在 cacheable 分支 load 缓存，并且只做 `cached->code != nf->code` 比对（INV-1）。**
  也就是说：缓存命中时翻译**照样发生**，缓存仅用于验证一致性，**零加速**。
- 缓存覆盖面极窄：`cacheable = cache_ && is_entry && nf->call_patches.empty()`
  （`runtime.cpp:2957`）——**凡是有 CALL 的函数一律不缓存**，而真实程序几乎都有 CALL。
- `UmpCache::load` 甚至注明「functions with CALL are simply retranslated (cheap and exact)」
  （`native.cpp:2069`），因为 2.0 缓存头不带 call_patches 的 rel32 补丁数据。

**不合理之处：**
1. 「JER 每次都翻译」的根因不是没开 ump，而是**翻译发生在查缓存之前**。增强 ump 若不先改这个
   调用顺序，加再大的缓存也没用。
2. 想真正免翻译，必须让缓存条目携带完整 `NativeFunction`（code + call_patches + frame_size），
   且缓存 key 必须包含 `is_entry`（同一函数 entry/inline 两种 prologue，现有 key 只有 func_index）。
   这是缓存格式升级（v2→v3），不是"增强"能一笔带过的。
3. 每次进程启动会重新翻译全部函数（`runtime.cpp:3148` 循环）。若目标是"跨进程免翻译"，
   还需要把 call_patches 序列化进 .ump 并在 load 后重定位——与 INV-1 的"确定性重翻译校验"
   设计直接冲突（INV-1 要求每次都重翻译来比对）。**要么放弃 INV-1 的严格性，要么保留翻译。**
   这是设计取舍，不是纯优化。

**可行但需明确代价**：缓存 `nf` 并跳过翻译，同时把 INV-1 从"每次比对"降为"首次载入比对 +
周期性抽检"。属于架构变更，须立项。

**2026-12-14 实测补充（推翻立项价值）**：翻译 2 个函数的净开销仅 **2.24ms**
（`native` 命令 87ms vs `dump` 85ms，10 次取最小）。进程启动本身 85ms，翻译占比 <3%。
四维度循环体每进程 5-10ms。即使完全免翻译也省不到 3%，**结论：不值得立项**。
原判断（"唯一可能提升四维度的一条"）基于"翻译很贵"的错误假设，以此实测为准。

---

## 意见 2：分支 CPU 化，让 JMS 的分支像 C 一样被 CPU 预测

**核查结论：不成立——JMS 已经是间接跳转，和 C 生成的代码同构；分派成本是 CPU 分支预测的固有成本，不是 JMS 的缺陷。**

证据：
- `branch` 基准的 IR 含 `TABLE_JUMP`（`build/dim/branch.msrt:0010`）。
- 当前二进制反汇编显示 `41 ff e3  jmp r11`（**间接跳转**，`build/dim/branch.msrt` disasm），
  与 C 编译器 `-O2` 生成的 `ff e0  jmp *%rax` + 跳转表**同一形态**。
  （注：源码 `native.cpp:840` 的 TABLE_JUMP 仍是"比较链"实现，与 18:29 的二进制不一致，
  需 `./build.sh` 重建后复核；但无论哪种形态，结论不变，见下。）
- 之前的分解实测：`branch` 的 8 路随机分派约 +13.5ns/迭代，这是 CPU BTB 对随机目标的
  预测失败延迟。**C 付同样的成本**——C 基准总时间短是因为它的 LCG 用 64 位 magic 除法，
  不是因为分支可被更好地预测。

**不合理之处：**
1. "让分支被 CPU 预测"隐含假设 JMS 的分支目前不走 CPU 预测硬件——**错误**。
   只要发射的是native机器码的 `jcc`/`jmp reg`，CPU 就自动做静态+动态预测，与语言无关。
   JMS 已经是 native 机器码直译（GPR-resident emitter），没有解释器的分派循环。
2. 8 路**伪随机**目标本来就无法被任何预测器高命中（BTB 容量够但模式随机）。
   想提速只能改算法（例如把 if/else 查表改成算术掩码），那是**改写程序语义/编译器优化**，
   不是"分支 CPU 化"。
3. 若指的是 template 引擎（解释执行）的分支——那条路径已被 native 取代，且 template 是
   TRACK_UNRESOLVED 的正确性基准，不该为它做预测优化。

**唯一可能成立的子集**：如果 TABLE_JUMP 当前是比较链（未合并的二进制），改成间接跳转表
可以省掉 N 次 cmp+je——这叫"跳转表化"，不叫"分支 CPU 化"，且收益仅限多路静态分派，
对 branch 基准（本就随机）无效。

---

## 意见 3：快速内存分配 + 跨阶预计算分配 + 分配虚拟化（编译期预知最优布局）

**核查结论：前半（快速分配）部分成立且已有基础；后半（编译期预计算/虚拟化）与当前架构根本冲突，是全清单里最不合理的一条。**

证据：
- `MemoryPool` 已是**arena + first-fit**：`arena_take`（`runtime.cpp:1097-1125`）先查 `spans_`
  空闲表，否则 bump `arena_used_`；`blocks_` 预留 65536 不重分配。这已经是"快速分配"的
  常规实现，不是朴素 `new/delete`。
- 但每次 `alloc` 仍要：`arena_take`（线性扫 spans）+ `blocks_.push_back` + `memset(0)` +
  填 13 个 Block 字段（`runtime.cpp:1156-1180`）。**sparse 基准不在热循环里分配**，
  分配优化对四维度基准几乎无影响（热循环只有 LOAD/STORE）。
- `jdk/superalloc.cpp` 的 "superalloc" 是**寄存器/栈槽分配**（liveness + 线性扫描），
  与 pool 内存分配是两回事，别混淆。
- 编译期虚拟化分配的现有障碍：`alloc()` 的结果 handle 是**运行时值**（`blocks_` 索引），
  且 `try/again` 的 `rollback_to` / `rollback_to_depth`（`runtime.h:191-195`）会在运行时
  撤销分配。编译器无法在编译期知道哪些分配会被 rollback。

**不合理之处：**
1. **"编译期预知最优内存布局"在通用语言 runtime 里不可判定**：分配大小依赖运行时输入
   （`alloc(n)` 的 n 可以是变量）、生命周期依赖控制流与 try 回滚。要求编译期预知，等于
   限定为"静态形状 + 无回滚"的子集——那是一个新的受限语言特性，不是对现有 JMS 的优化。
2. **handle 稳定性契约反对虚拟化**：现有 handle = block 索引（1-based），`exposes_raw_ptr`
   只在 RAM 态允许，且 GC demote/load 会换地址。把分配"虚拟化"成编译期布局，需要重新
   定义 handle 语义、FLASH 状态、try 回滚三者，牵一发动全身。
3. "非完美时 JER 以最小代价适配"——这本质是在 runtime 做一个**动态重排/压缩 GC**，
   而架构明确禁止移动 block（arena 数据指针稳定，见 `arena_take` 注释与 `frag` 字段
   "allocation FORM, not movability"）。要"适配"就得能移动，和现有内存模型直接矛盾。
   （若只是 first-fit 的改进，如 segregated free list，那叫分配器优化，不叫虚拟化。）

**可行子集**：分尺寸类的 free list / bump 快速路径 / 把 Block 的 13 个字段压缩，
这些是局部优化，收益仅对"分配密集"程序（当前四维度基准不含此类）。

---

## 意见 4：增设三个 0 开销插件槽（架构加速 / CPU-GPU 加速 / 平台专用加速）

**核查结论：概念部分已有对应物，但"0 开销"和"三种固定槽"两点不成立。**

证据：
- **平台专用加速**已有载体：`PlatformDesc`（`jer/platform.h:26-42`）含 `phys_of_slot`、
  `calling_convention`、`platform_fp`、`TRANSLATOR_REV=23`。换平台就是换 descriptor，
  已经能做到"指定架构用指定寄存器映射"。
- **架构加速插件**已有雏形：translator 的 GPR-resident / template 双轨
  （`Translator::translate` 按 `p.gpr_resident` 分派，`native.cpp:702`）。
- **CPU 加速**已有载体：就是 native emitter 本身（把 IR 变机器码交 CPU 跑）。
- FFI/`hook` 机制存在（`jer/ffi.*`），是外部函数绑定，不是执行后端插件。

**不合理之处：**
1. **"0 开销插件槽"自相矛盾**：任何可插拔抽象（函数指针、vtable、间接调用）都有成本——
   至少一个间接调用（~2-5ns）和失去内联的机会。真正的 0 开销只能是**编译期静态选择**
   （模板/条件编译/常量折叠），而那不叫"插件槽"（插件意味着运行时可替换）。
   要"0 开销"就得编译期绑定，要"槽"就有运行时成本，二者不可兼得。
2. **"固定为三种"是过度设计**：三种槽的划分（架构/CPU-GPU/平台）互相重叠——
   "架构加速"和"平台专用加速"在现有 `PlatformDesc` 里是同一层；
   "CPU/GPU 加速"中 GPU 当前不支持，留槽等于预留一个无人实现的抽象。
   插件类型应按**能力**划分（如"更优后端 translator"），不按硬件名词划分。
3. **与 INV-1/确定性冲突**：现有翻译结果必须对每个 IR+平台唯一（deterministic），
   且用 `platform_fp` + `TRANSLATOR_REV` 做缓存 key 与验证。若允许运行时插入
   "架构加速插件"改变发射的机器码，就必须让插件身份进入指纹和 INV-1 校验，
   否则缓存命中会比对到不同代码而误报。**插件化直接削弱现有确定性保证。**
4. **GPU 加速不是"分支预测"**：意见2/4 把"CPU 加速"描述为"让 CPU 做分支预测"，
   GPU 是 SIMT、无分支预测硬件；把两者放一个槽是概念混淆。

**可行子集**：把 `PlatformDesc` 扩展成"后端描述 + translator 策略 ID"，
在**编译期**选择 emitter 策略（已是现状的自然延伸），不引入运行时插件槽。

---

## 总表

| # | 提议 | 判定 | 一句话 |
|---|---|---|---|
| 1 | ump 免翻译 | 部分成立但无收益 | 缓存已在用但从不省翻译；实测翻译仅 2.24ms（占比<3%），免翻译几乎无收益 |
| 2 | 分支 CPU 化 | 不成立 | 已是 native 间接跳转，CPU 自动预测；随机目标 C 也预测失败 |
| 3 | 分配虚拟化/编译期预知 | 最不合理 | 与 handle 稳定性、try 回滚、禁止移动 block 三大契约冲突 |
| 4 | 三个 0 开销插件槽 | 部分不成立 | 平台/架构抽象已存在；"0 开销"与"可插拔"互斥；三种划分重叠 |

## 建议（按性价比排序）

1. **先做能确定收益的**：意见3 里的"分尺寸类 free list / Block 字段压缩"（局部、低风险）。
2. **值得立项但要改架构的**：意见1（缓存完整 NativeFunction + 降 INV-1 为抽检）——这是唯一
   可能真正省掉启动翻译、提升四维度分数的一条。
3. **不建议做**：意见2 的"分支 CPU 化"（无空间）、意见3 的"编译期虚拟化"（不可判定）、
   意见4 的"运行时插件槽"（与确定性冲突）。
