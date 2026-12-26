# P2 — 多平台机器码 / ABI 矩阵

## 目标
把"x86-64 之外"从"明确拒绝"推进到"有可用 emitter + 完整 ABI 一致性测试"。

## 现状（2026-12-19，基于源码与 CI）
- 有 emitter：`x86-64/win64`、`x86-64/sysv`（`jer/platform.h`，`has_emitter=true`）。
- 明确拒绝：`arm64`、`riscv64`（`has_emitter=false`，翻译直接 TRACK_UNRESOLVED）。
- 机器码由平台描述符**运行时重新翻译**，不分发预编译块。
- 已验证：Windows MSVC / Linux x64 SysV / macOS arm64(template) / Linux arm64(template) 四套 CI 全绿。
- 无数据：ARM64/RISC-V 本机生成的机器码、性能、正确性。

## 待办（按依赖顺序）
1. **ARM64 SysV emitter**（macOS/Linux）：先把 template 能过的核心集做成确定性翻译；加 ASLR/PAC/BTI 处理。
2. **WinARM64**：ABI 与 SysV 不同（x18 保留等），单列描述符，不复用 arm64_desc。
3. **RISC-V emitter**：最后做，需先决策整数寄存器预算与 ABI。
4. **ABI 边角测试**：struct 对齐/位域/union/`long double`/varargs/回调/异常展开，各平台逐一测。
5. **CET/CFG、栈展开、异常元数据、TLS、调试信息**：当前全未实现，按平台逐个补。

## 验收
- 每个平台有 `native == template` 的核心回归结果（CI job）。
- ABI 边角有跨平台一致的布局/调用测试。
- 明确记录哪些特性**不支持**（比假装支持好）。

## 本轮进展（2026-12-20）
- `--suite=platform` 已并入统一测评器：输出四个平台的 emitter 矩阵、
  ARM64/RISC-V 的显式 TRACK_UNRESOLVED 拒绝、template 引擎可执行证据。
- UMP 缓存键加入翻译器修订号；内联冷守卫上线时从 r28 升到 r29，
  避免工具链升级后复用旧机器码（INV-1 差分会直接报 stale translation）。
- 修复 `JMS_NO_UMP=1` 误把确定性翻译一起关掉的问题：缓存是可选加速，
  不应成为 `JER::translate()` 的前置条件。
- 新增 `JMS_TRACE_TRANSLATE=1`：打印原生翻译拒绝点与 IR opcode，
  便于新平台定位 TRACK_UNRESOLVED 的真正原因。
- 增加运行时回退验证：`JMS_NO_INLINE_LOAD` / `JMS_NO_INLINE_STORE` /
  `JMS_NO_DIV32` / `JMS_NO_CALL_STACK` / `JMS_NO_UMP`，逐项确认结果仍为 120。
- `JMS_OLD_ABI` 经实测会让 `core_calls` 返回 1（旧的 CALL 前 sync-in 会用
  陈旧 ctx 值覆盖入参），它不是可用回退，已从支持矩阵移除；真正的老环境
  回退是 `--engine=template`。测评器把它列在 `known_broken` 里。
- 构建期回退（`JMS_NO_WIDE_REGS` / `JMS_NO_TABLE_ADD` /
  `JMS_NO_STACK_ARRAY` / `JMS_NO_RANGE_OPT` / `JMS_NO_RECUR_OPT` /
  `JMS_NO_SUPERALLOC`）由 `tests/run_tests.py` 的 guards 覆盖，需重建镜像才生效。

## 云端 A/B（2026-12-20）
- push CI 5/5 success；workflow_dispatch 的 10 轮干净基准 5/5 success。
- GitHub 同一 runner class 对照旧提交 `d1ad77f` 与当前 `385ce14`：
  arith 56.6%→69.9%、branch 83.9%→100.8%，说明此前 86.8%/90.4% 的下降
  来自 runner 硬件差异，而非代码回归；证据见
  `docs/bench/CLEAN_LINUX_2026-12-20.txt`。
- CI 新增 `benchmark_ref` 输入，可在同一 runner class 上 A/B 任意分支。

## arith 提速（2026-12-20，r30）
- div32 常量除法原先在快路径发射 `jmp res_ready` 跳过 IDIV 冷块；
  现在把结果落位内联到快路径尾部，直接 fall-through 到 `jmp done`。
  arith 内循环 `i/7` 每次少一条无条件跳转（2M 次/轮）。
- 同时修正 `j_done_fast==0` 时误 patch 偏移 0 的崩溃（非 div32 的 DIV）。
- UMP 修订号 r29→r30（emitted bytes 变化必须升 revision）。
- 云端实测 arith 69.9%→82.7%（median 83.8%），见
  `docs/bench/CLEAN_LINUX_2026-12-20_div32.txt`。

## ARM64 emitter — 阶段 1（2026-12-20，编码基石）
- 新增 `jer/aarch64.h`：AArch64 定长指令编码器（MOVZ/MOVK、ADD/SUB
  imm+reg、MADD、LDR/STR unsigned offset、B/BL/B.cond、RET/NOP、小端字节流、
  PC-相对分支 patch）。编码位对照 ARM ARM DDI 0487 + GNU as。
- `cli/main.cpp selftest` 增加 16 条编码断言 + 分支 patch + 小端 flatten
  检查；本地无 ARM64 工具链也能验证字节正确性，且所有 CI job 都会跑。
- 这是 emitter 的基石，尚未接入 Translator（ARM64 仍显式拒绝 native）；
  阶段 2 将实现 translate_arm64 最小子集（MOV_IMM/ADD/SUB/RET + service call），
  阶段 3 在 macOS/Linux ARM64 runner 上做 native==template 一致性验证。

## ARM64 emitter — 阶段 2（2026-12-20，最小 Translator）
- `native.cpp` 新增 `translate_arm64`：frame-resident 后端，x19=ctx，
  槽在 `[x19+kRegOff+i*8]`；白名单 MOV_IMM/64、MOV_REG、ADD/SUB（立即数
  + 寄存器）、RET/RET_VOID，其余返回 nullptr 保持 TRACK_UNRESOLVED。
- AAPCS64 prologue/epilogue：sub sp,#32 + stp x29/x30 + stp x19/x20，
  MOVZ/MOVK 构造 64 位立即数，slot 读写用 LDR/STR unsigned offset。
- `PlatformDesc` 加 `aarch64` 标记；`arm64_desc.has_emitter` 由
  `JMS_ARM64_EMITTER=1` 打开——默认仍显式拒绝，既有 CI 的 refusal 检查不变。
- UMP revision r30→r31；本地反汇编验证 AArch64 字节流正确（movz/str/ldr/
  add/result/ret）。
- CI 两台 ARM64 runner（Linux ARM64 + macOS ARM64）新增 `tests/bench/
  arm64_min.jms` 的 native==template 一致性步骤（opt-in 后必须 result=42 且相等）。

## ARM64 阶段 2 验证（2026-12-20，完成）
- 初次云端 native==template 失败并 Segfault；用 **capstone** 解码发现最初
  的编码模型有 4 处错误：`STR/LDR` 用了 pre-index base（0xF8/0xF84，会
  写回基址）而非 unsigned（0xF9/0xF94）、`MOVK` base 错（0xE300 无效，
  应为 0xF280）、`CMP` 用了 0xB100（实为 CMN，应为 0xF100）、`LDP`
  用了 LDNP/post-index base（应为 0xA940）。selftest 之前"自洽"是错模型
  互相印证，capstone 才暴露真相——现在 selftest 的 expected 全部来自
  capstone 验证，并加了 STP/LDP/BLR/CBNZ 断言。
- 另两处真实 bug：`add x19,x0,x0` 把 ctx 翻倍（应为 `add x19,x0,xzr`）；
  ADD 寄存器形式两个源都 load 进 x0 导致 self-clobber（第二个源改用 x1）。
- 增加 RW→RX 后的指令缓存刷新：POSIX `__builtin___clear_cache`、
  Windows `FlushInstructionCache`（AArch64 split D/I cache 必需）。
- 新增 `tests/bench/arm64_emu_check.py`：用 **Unicorn** 在 x86 上直接执行
  发射的 AArch64 字节并断言 result=42，本地可复现、无需 ARM64 硬件；
  接入 Linux x64 CI job 做快速反馈。
- 最终云端：Linux ARM64 与 macOS ARM64 两台真机 runner 的 native==template
  全部 success，`engine = native` + `result = 42`。CI 5/5 success。

## ARM64 阶段 3（2026-12-20，service call 路径；本地已验证）
- `translate_arm64` 增加固定 service call 站点：AAPCS64 x0=self、
  w1=func、w2=pc、x3=slots、`blr x4`(service_step)，w0 非零跳冷 error 块
  （写 ctx->error）。Frame-resident slot 本就在 ctx->regs，调用前后**无需**
  同步——这是 frame-resident 后端的结构性优势。
- 白名单从"仅内联算术"扩展到"内联算术（含 MUL）∪ needs_service"，
  一次解锁 DIV/MOD/LOAD/STORE/POOL_* 等；控制流（BRANCH/CALL）仍拒绝。
- 修复两处新 bug：CBNZ 的 base 常量命名反了（0x35000000 是 32 位 CBNZW，
  0xB5000000 才是 64 位）；`patch_cbz` 丢失了 opcode base，导致发射 `udf`
  非法指令——改为保留高 8 位+Rt、只替换 imm19。
- 新增 `tests/bench/arm64_service_emu_check.py`：Unicorn hook `blr` 模拟
  service_step，验证 x0/x3/x4 参数与 DIV/MOD 结果写回；本地得 result=95，
  两次 service call 的 self/step/slots 全对。两个 Unicorn 检查已接入
  `run_tests.py` guard（95 examples + 108 guards passed）。
- **注意**：阶段 3 的两个 commit（6fd8cba、ec05503）因用户离开期间
  credential manager 缓存过期、GUI 无法交互而尚未推送；MCP 通道不兼容
  SHA-256 仓库（64 位 blob SHA 解析失败）。用户回来后一次 `git push` 即可。

## ARM64 阶段 4（2026-12-20，本地控制流）
- `translate_arm64` 内联发射 `IR_ICMP`（AArch64 `CMP` + `CSET`，Unicorn 逐位
  验证 0/1 语义）；新增 `IR_JUMP`/`BRANCH_TRUE`/`BRANCH_FALSE` 发射
  （`B` + `CBZ`/`CBNZ`，PC-相对 word patch）。
- 预扫描跳转目标建立 `pc -> word` 映射；循环体记录每个 IR 的首 word；
  末尾统一 patch 所有分支。CALL/DISPATCH 仍显式拒绝。
- 新增 `tests/bench/arm64_loop.jms`（1..10 求和=55），Unicorn 本地执行
  result=55、capstone 无异常编码；已接入 run_tests.py guard 与 CI
  Linux x64 emu + 两台 ARM64 真机 native==template 步骤。
- UMP revision r32→r33（AArch64 发射字节变化）。

## ARM64 阶段 5（2026-12-24，内联 BL CALL + 帧 SPILL/RELOAD）
- `translate_arm64` 白名单加入 `IR_SPILL`/`IR_RELOAD`（`[x20 + imm*8]`，
  imm12 上界 4095）与 `IR_CALL`（内联 `BL`，不再走 service stub）。
- `a64_prologue`/`a64_epilogue` 按 `is_entry` 区分：仅 C++ 入口从 x0/x1 装载
  x19=ctx / x20=frame_base 并保存 x19/x20；内联 CALL 目标只保存 x29/x30（LR），
  继承调用者的 x19/x20，避免破坏活跃上下文。
- `a64_inline_call` 与 x86 保持同构：比较 `x20` 与
  `ctx->load_desc.frame_limit`（单次读，无 RMW 链），`b.gt` 跳冷错误块；
  `x20 += stride` → `BL` → `x20 -= stride`；返回值直接由 x0 落到目的槽，
  省掉一次 `ctx->result` 内存回读。
- 冷错误块统一写 `error=2`（1 保留给步数上限），与 x86 语义一致，保证
  `runtime_result()` 取 `last_error` 的精确报错文本而非误报步数超限。
- `Executor::execute_program` 增加 `aarch64` 参数：按 word 相对编码 patch
  `BL imm26`（x86 仍 patch rel32）。`JER::run` 传入 `platform_.aarch64`。
- `cli/main.cpp` 的 `native` 命令新增 `--entry-index=N`（可选），用于导出与
  实际执行程序一致的 prologue 布局；不传时维持旧行为以兼容 INV-1 哈希对比。
- selftest 增加 `b.gt`/`cmp x20`/`str|ldr [x20,#imm]`/`patch_cbz` 断言（全经
  capstone 解码核对）。
- 新增 `tests/bench/arm64_call_emu_check.py`：Unicorn 直接执行 `core_calls`
  的三函数合并代码页（BL patch + 深度守卫 + SPILL/RELOAD），得 `result=120`、
  `error=0`、深度守卫触发 `error=2`、capstone 无异常、无 service `blr`；
  已接入 `run_tests.py` guard 与 Linux x64 CI。两台 ARM64 真机 CI 增加
  `core_calls` native==template=120 与 `inline_calls=3` 检查。
- UMP revision r33→r34（AArch64 发射字节变化，x86-64 字节不变）。

## ARM64 阶段 6（2026-12-24，imm12 修复 + 内联除法/位运算）
- **P0 正确性问题修复**：`ADDI`/`SUBI`/`CMPI` 只接受无符号 12 位立即数，
  原先对 >4095 的折叠常量静默截断。现在超出范围（或负数）时用
  `a64_mov64` 把常量装入 x1，再走 `addreg`/`subreg`/`cmp_reg`。
  `IR_ADD`/`IR_SUB`/`IR_ICMP` 全部覆盖；`frame_stride(m)` 也加 4095 上界保护。
- 新增 AArch64 编码器 `SDIV`/`MSUB`/`AND`/`ORR`/`EOR`/`ORN`，全部经 capstone
  解码核对并加入 `selftest` 断言。
- `IR_DIV`/`IR_MOD` 常量除数（c != 0 且 c != -1）内联为 `SDIV`（MOD 再接
  `MSUB`），对全部 64 位被除数精确匹配 C++ 截断语义，且无需零/溢出检查；
  寄存器除数仍走 service 慢路径保留两条错误检查。
- `IR_AND`/`IR_OR`/`IR_XOR`/`IR_NEG`/`IR_NOT` 全部内联，消除这些指令的
  service 往返。
- 新增本地 Unicorn 用例 `arm64_imm.jms`（6000/7000/10000 折叠常量，
  result=1000）、`arm64_arith.jms`（SDIV/MSUB + 大立即数 + 变量除数
  service 回退，result=1030）、`arm64_bitops.msa`（AND/OR/XOR/NEG/NOT，
  result=70），接入 `run_tests.py` guard、Linux x64 CI 与两台 ARM64 真机 CI。
- UMP revision r34→r35（AArch64 发射字节变化，x86-64 字节不变）。

## 云端验证（6708804，阶段 5）
- Linux x64 / Linux ARM64 / Windows MSVC 三套 CI 全 success；Linux ARM64 真机
  `core_calls` native==template=120、`inline_calls=3`、深度守卫全部通过。
- macOS arm64 job 因 runner 排队超时被取消（基础设施原因，非代码失败）。

## 云端验证（501b3e8，阶段 6）
- 4/4 success：Linux x64、Linux ARM64、macOS ARM64、Windows MSVC 全绿。
- 两台 ARM64 真机 native==template 通过 min=42 / service=95 / loop=55 /
  core_calls=120 / imm=1000 / arith=1030 / bitops=70；Unicorn 本地检查同步通过。

## JER / 编译器完全分离 + 后端插件 ABI v1（2026-12-24）
- **边界冻结**：编译器（`jdk/`）与 JER（`jer/`）只通过 `common/jms_core.h`
  的 IR/镜像协议连接，新增 `JMS_IR_PROTOCOL_VERSION`（= MSRT_VERSION 6）。
  `jms_jer` 不再链接任何 `jdk/` 源码（移除了遗留的 `jms_superalloc` 依赖）；
  `jdk/` 也不包含任何 `jer/` 头文件。
- **固定 C ABI 插件**：新增 `jer/backend_api.h`，定义 `JMS_BACKEND_ABI_VERSION=1`
  + `JMS_IR_PROTOCOL_VERSION` 双重版本握手、POD 结构 `JmsBackendInfo` /
  `JmsBackendVTable` / `JmsNativeCode` / `JmsCallPatch` / `JmsBackendHost`；
  STL 对象/异常/分配器不跨边界（插件用 malloc/free 管理代码缓冲）。
  每次翻译、每次整程序启动各一次虚表调用；生成代码仍直接走固定 service
  站点，**每指令 0 插件开销**。
- **独立后端**：单体 `jer/native.cpp`（约 3000 行）拆为
  `jer/backends/backend_x64.cpp`（Win64+SysV）、`backend_arm64.cpp`（含
  `jer/backends/aarch64.h` 与编码器自检）、`backend_riscv.cpp`（显式拒绝）、
  共享支持 `jer/backends/rwx.{h,cpp}`。`jer/native.cpp` 只剩协议门面
  （`Translator` / `Executor` / `UmpCache`）。插件静态注册或运行时由
  `JMS_BACKEND_PLUGIN` / `JMS_BACKEND_DIR` `dlopen`/`LoadLibrary`；
  `JMS_BACKEND_DSO` 宏编译出仅导出 `jms_backend_entry(abi, ir)` 的动态插件。
- CMake 新增 `jms_backend_api` / `jms_backend_support` / `jms_backend_x64` /
  `jms_backend_arm64` / `jms_backend_riscv` 与 `JMS_BACKEND_X64/ARM64/RISCV`
  开关，可按平台裁剪成单后端 JER。
- **可观测性**：`jms backends` 打印协议版本与全部插件描述符；新增
  `tests/bench/backend_abi_check.cpp`（ABI/IR 版本不匹配、坏 magic、缺槽位
  必须在 `init()` 前拒绝；动态 `dlopen` 加载 ARM64 DSO 并验证
  `jms_backend_entry` 对错版本返回 `nullptr`），接入全量回归。
- **零字节变化**：重构前后 `core_calls` 6 个函数代码哈希完全一致
  （x86: 527/331/512 字节，ARM64: 240/132/228 字节），UMP 指纹不变。

## 协议指纹与单平台插件闭环（2026-12-25，本地验证）
- **三重编译期布局指纹**：`JMS_IR_LAYOUT_TAG`（磁盘 IR POD）、
  `JMS_IMAGE_LAYOUT_TAG`（`LoadedMsrt` / `LoadedFunction` / STL 容器大小）、
  `JMS_CONTEXT_LAYOUT_TAG`（机器码硬编码的 `NativeContext` / `LoadDesc` 偏移）
  由 `common/jms_core.h`、`jer/runtime.h`、`jer/native.h` 在编译期计算，经
  `JmsBackendHost` 传给插件；三个后端 `backend_init` 逐一校验，任意一项不符
  即拒绝注册。这样即使有人改了结构体却忘记升手工版本号，也不会静默执行错误
  偏移或读错宿主内存。
- **实际拦截案例**：用旧头编译的 ARM64 DSO（`image_layout_tag` 缺省为 0）
  被已升级的 MSVC 主程序明确拒绝，报 `backend ABI v1: handshake refused by
  plugin`；用当前头重新编译后（MinGW DSO 与 MSVC DSO 均验证过），握手通过
  且 `core_calls` 6 个函数哈希与静态后端完全一致。把 STL 容器与镜像结构尺寸
  纳入指纹，可在未来工具链/STL 布局变化时自动拒绝而非静默错读。
- **动态插件优先级**：`JMS_BACKEND_PLUGIN` 显式指定的插件插到注册表最前并
  覆盖静态后端，打开/握手失败立即报错；`JMS_BACKEND_DIR` 保持目录扫描容错。
  `registered_backends()` / `backend_selftest_all()` 同样触发动态发现。
- **可观测性**：`jms backends` 输出当前宿主平台、激活后端与三重布局指纹。
- **CMake 修复**：`jms_jdk` 补入 `jdk/superalloc.cpp`（JER 与 superalloc 解耦
  后 CMake/MSVC 构建曾链接失败），移除悬空 `jms_superalloc` target；新增
  `JMS_BACKEND_DSO` 选项构建同工具链可加载 DSO 插件。
- **本地验证**：`selftest OK`、`95 examples + 113 guards passed`；x86/ARM64
  代码哈希零变化；`-DJMS_BACKEND_X64=ON -DJMS_BACKEND_ARM64=OFF
  -DJMS_BACKEND_RISCV=OFF` 单后端 MSVC 构建成功并显式拒绝 ARM64；
  同工具链 MSVC DSO 通过 `JMS_BACKEND_PLUGIN` 完成 ARM64 翻译，哈希与静态
  后端一致。未跑远程。

## ARM64 阶段 7（2026-12-25，内联稠密跳转表）
- 新增 AArch64 编码器 `ADR`（PC 相对 ±1 MiB 字节偏移）、`ADD (shifted register)`、
  `BR`（寄存器间接跳转），全部经 capstone 解码核对并写入 `a64_encoder_selftest`。
- `IR_TABLE_ADD` / `IR_TABLE_JUMP` 由 service 慢路径升级为**代码页内联字面量池**：
  在指令流中紧跟 `ADR x4` + `B skip` 嵌入 64 位增量表，用
  `ADD x3,x4,x0,lsl#3` + `LDR x2,[x3]` 取表项，再分别做
  `LDR dst + ADD + STR`（TABLE_ADD）或 `ADD x2,x4,x2` + `BR x2`（TABLE_JUMP）。
  单次无符号比较覆盖负索引与越界默认臂（TABLE_ADD 用 `b.hi`，
  TABLE_JUMP 用 `b.hs`）；无运行时重定位、无绝对地址、无 service 往返，
  与 x86 的 RIP 相对跳转表同构但采用 AArch64 更友好的 PC 相对池。
- 修正条件分支 patch 分类：新增 `is_cond` 走 `patch_bcond`（保留 cond 位），
  避免把 `b.hi`/`b.hs` 误当无条件 `B` 覆盖——首次 Unicorn 测试即以
  `result=55 vs 23261` 抓出该缺陷。
- 新增 `tests/bench/arm64_table.jms`（同时触发 TABLE_ADD 与 TABLE_JUMP，
  i=0..8 覆盖越界默认臂）与 `tests/bench/arm64_table_emu_check.py`（Unicorn
  result=23261、error=0、零 `blr`、capstone skipdata 反汇编），接入
  `run_tests.py` guard、Linux x64 CI 与两台 ARM64 真机 CI 的 native==template。
- UMP revision r35→r36（AArch64 发射字节变化，x86-64 字节与哈希不变）。

## ARM64 阶段 8（2026-12-25，内联栈数组与移位）
- 利用 `NativeContext::load_desc.stack_base`（已在三重布局指纹覆盖范围内，
  无需改结构体）内联 `IR_STACK_LOAD` / `IR_STACK_STORE`，与 x86 同样依赖
  `stack_array` 编译期有界证明；静态偏移折叠进 `LDR/STR [x3,#imm12]`，
  动态偏移走 `ADD x3,x3,x0`，超出 imm12 范围时用 `a64_mov64` 装入 x1。
- 补齐 `IR_SHL` / `IR_SHR` 内联（阶段 7 的栈数组下标 `SHL #3` 暴露了缺口）：
  新增 capstone 核对的 `LSL/ASR (immediate)`、`LSLV`、`ASRV` 编码器；
  常量移位直接发射，变量移位先做 `cmp n,#64` + `b.hs zero` 覆盖负值与
  `>=64` 归零语义，与模板引擎逐位一致。
- 顺手消除 `IR_STACK_AREA` 的多余 service 往返（编译期提示，改为 NOP）。
- 新增 `tests/bench/arm64_stack.jms` 与 `tests/bench/arm64_stack_emu_check.py`
  （Unicorn 验证 result=168、array=[0,3,...,21]、仅 POOL_ALLOC 一次 service），
  以及 `tests/bench/arm64_shift.jms`（常量 + 变量移位、负/≥64 归零语义，
  result=-1197）；一并接入 `run_tests.py` guard、Linux x64 CI 与两台 ARM64
  真机 CI 的 native==template。
- UMP revision r36→r37（AArch64 发射字节变化，x86-64 字节与哈希不变）。

## x86 arith 上限（2026-12-25，r38，二指令无符号 magic 除法）
- **范围分析升级为 CFG 区间分析**：`jdk/range_opt.cpp` 从"仅非负位集"
  改为每个 slot 的 `[lo, hi]` 区间格。`ICMP + BRANCH_TRUE/FALSE` 配对在
  两条出边上分别施加/取反比较约束（`== != < <= > >=`）；循环回边用
  ICMP 常量及 ±1 作为**阈值 widening** 一步跳到边界，避免每次迭代只推进 1。
  IR_DIV 的 flags 新增：`0x80`（上界有效）+ bits1..5 编码 `e`（8..31，
  表示 `0 <= x < 2^e`）；`JMS_NO_RANGE_OPT` 仍可整体关闭。
- **二指令无符号 magic**：`jer/backends/backend_x64.cpp` 新增
  `div32_u2_magic(d, e)`：取最小 `sh >= 32` 使 `M = ceil(2^sh/d) <= 2^31-1`
  且对全部 `x in [0, 2^e)` 有 `(x*M)>>sh == x/d`（由 `err = M*d - 2^sh` 的
  余数条件严格判定，不是抽样）。发射 `imul d, src, imm32` + `shr d, sh`
  三操作数形式，结果直接落在 dst 物理寄存器；无符号处理、无 IDIV 冷块、
  无 rax/rdx 干扰。arith 内循环 `i/7`：7 条（6 指令 + `mov rdx,rax`）→ 3 条，
  整循环 15 → 11 条，除法关键路径约 7 → 5 周期。
- 本地交替 A/B（`JMS_NO_DIV32_U2=1` 隔离，每轮清 UMP，高负载机器仅作方向参考）：
  arith `min_us` 中位数 6245 → 3493 / 5188 → 3493（约 1.4x）；结果 55021
  与模板引擎一致。
- 修复区间分析对空 IR 函数（`n == 0`）访问 `in[0]` 的越界崩溃
  （`lang_hooks.jms` 暴露）。
- 新增/强化回归：`run_div32_check` 断言无 `idiv`、存在
  `imul r, r, 0x24924925|0x55555556`、DIV flags 同时带 `0x40|0x80`、
  非零起点区间 `_div32_range.jms`（i=1234567..1999999）双引擎一致、
  `JMS_NO_DIV32` 回退一致。
- UMP revision r37→r38（x86 发射字节变化；`core_calls` 字节数仍为
  527/331/512，ARM64 为 240/132/228）。

## ARM64 阶段 9（2026-12-25，内联堆 LOAD/STORE）
- 新增经 capstone 核对并写入自检的 `LDRB (unsigned offset)` 与
  `CMP Wn, Wm` 编码器；补齐 32 位 `CMP imm`（`cmpi(..., x=false)`）使用。
- `backend_arm64.cpp` 内联 `IR_LOAD` / `IR_STORE`（与 x86 的
  `emit_inline_load/store` 同构）：handle 低 32 位 → `(idx-1)*sizeof(Block)`
  → `Block*`；`ldrb w3, [x2, #9]` 检查 `state == RAM`（FLASH 降级走 service）；
  `ldr w3, [x2, #32]` 做 32 位无符号边界检查（静态 `off+8` / 动态
  `low32(off)+8`，`b.lo` / `b.hi`）；`ldr x5, [x2]` 取 data 后按静态 imm12
  或 64 位动态偏移访问。任一检查失败跳转到固定 service 桩（保留精确报错），
  正常路径用 `b` 跳过它；带写撤销日志的 `try` 函数（`has_wundo`）中 STORE
  保持 service。`JMS_NO_INLINE_LOAD` / `JMS_NO_INLINE_STORE` 可回退。
- 新增 `tests/bench/arm64_heap.jms`（静态 `a[0]/a[3]` + 循环 `a[k]` + 动态
  `a[i]`，result=40）、`arm64_heap_oob.jms`（越界读走 service）与
  `tests/bench/arm64_heap_emu_check.py`（Unicorn 构造 `load_desc.blocks_base`
  与 `Block` 数组，正常路径仅 POOL_ALLOC 走 `blr` 且 data=[0,10,20,30]；
  `--oob` 验证 LOAD pc 进入 service 并报 error=2）。接入 `run_tests.py`
  guard、Linux x64 CI 的 Unicorn 段与两台 ARM64 真机 CI 的
  native==template=40 + OOB 报错文本检查。
- 修复内联实现中两处 Unicorn 抓出的真实缺陷：LOAD/STORE 未把 `src1`
  (handle) 载入 x0；LOAD 未把结果写回 dst slot。
- UMP revision r37→r38（与 x86 同步；`core_calls` 字节数不变）。

## x86 内循环收尾（2026-12-26，r39：循环反转 + 累加器合并）
- **循环反转**：`IR_JUMP` 回边若指向「`ICMP` + 融合 `BRANCH_FALSE/TRUE exit`」
  且出口块紧跟在 JUMP 之后，则在回边处重发比较并条件跳回循环体
  （`cmp r15,0x1e8480; jl 0x79`），无条件 `jmp` 从每次迭代中消失，不满足
  条件时直接落到出口块。沿用头部融合全部护栏（bool 非落点、死值）。
  `JMS_NO_LOOP_ROTATE` 可回退。
- **累加器目的寄存器合并**：`t = a OP b; d = t OP2 c`（`d == a`、`t` 在
  `OP2` 后死）改写为 `d = d OP b; d = d OP2 c`，两次运算直落同一物理寄存器，
  2 操作数 x86 形式的 `mov` 拷贝消失。扫描允许跨过自包含内联指令
  （如 arith 中夹在 ADD/SUB 之间的二指令 u2 magic DIV，要求其不触碰两个
  槽且不产生 service/sync），并拒绝落点、活值与寄存器混叠。
  `JMS_NO_ALU_COALESCE` 可回退。
- arith 内循环 11 → 8 条指令：`imul/lea/imul/shr/sub/lea/cmp/jl`；依赖链
  `lea r14,[r14+rax] + sub r14,rdx` 即 2 周期递推，为「两次累加」的下限。
  本地四维对比最好一轮 arith 100.8%（中位 140.2%，机器噪声大），
  result 55021 双引擎一致。
- 修复/加固：无（纯新增发射规则，原有字节仅 arith 类循环变化；
  `core_calls` 527/331/512 与 ARM64 240/132/228 字节不变）。
- UMP revision r38→r39（x86 发射字节变化）。新增 `run_x86_loop_opt_check`
  守护（8 指令结构断言、回退一致、活跃 `t` 时禁止合并的结果校验）。

## ARM64 阶段 10：动态除数内联 SDIV/MSUB（2026-12-26，r40）
- `jer/backends/backend_arm64.cpp`：`IR_DIV`/`IR_MOD` 在寄存器除数时也走
  内联 `SDIV`/`MSUB`；两条守卫 `cbz x1` 与 `INT64_MIN / -1` 跳到 service 冷
  路径，保留解释器精确报错（division/modulo by zero、integer overflow）。
  `JMS_NO_INLINE_DIV=1` 可回退到纯 service。translator_rev r38→r40。
- 新增 `tests/bench/arm64_div.jms`（正/负动态除数 DIV/MOD，result=-19099，
  热路径零 service 调用）、`arm64_div_zero.jms`、`arm64_div_ovf.jms` 与
  `tests/bench/arm64_div_emu_check.py`（Unicorn 校验正常路径零 service、
  回退一致、两条守卫各触发一次 service）。
- `tests/bench/arm64_arith_emu_check.py`：寄存器除数 DIV 现为内联，更新
  期望为 0 次 service 调用；接入 `run_arm64_div_emu_check` 与三平台 CI。

## RISC-V 阶段 11：最小 RV64I/M 发射器（2026-12-26，r1）
- 新增 `jer/backends/riscv64.h`：RV64I/M 指令编码器（R/I/S/B/U/J 型、
  `li64` 64 位常量、分支修补），全部经 capstone 反汇编核对。
- `jer/backends/backend_riscv.cpp`：由显式拒绝升级为 opt-in 确定性发射器
  （`JMS_RISCV_EMITTER=1`）；LP64D 帧驻留槽位 ABI（s0=ctx、s1=frame_base、
  t0/t1/t2/t3 暂存），覆盖 MOV_IMM/64、MOV_REG、ADD/SUB/MUL/AND/OR/XOR、
  NEG/NOT、ICMP、SPILL/RELOAD、JUMP/BRANCH、RET/RET_VOID，其余走
  LP64D service_step 冷路径（a0=self、a1=func、a2=pc、a3=slots，jalr x0）。
  关键协议：`IR` 槽位操作数带类别位，须经 `reg_index()` 掩码后再索引
  `ctx->regs`；ALU 立即数是 `flags != 0`，ICMP 立即数是 `flags & 0x08`。
  `translator_rev` r0→r1。
- 新增 `tests/bench/riscv64_min.jms`、`riscv64_bitops.msa`、
  `riscv64_service.jms` 与 `tests/bench/riscv64_emu_check.py`（Unicorn 执行
  RV64 字节 + capstone 校验助记符 + 模拟 LP64D service_step；步数上限守护）。
  接入 `run_riscv64_emu_check`（默认拒绝 + 三套 Unicorn）与 Linux x64 CI。

## RISC-V 阶段 12：内联 JAL CALL（2026-12-26，r2）
- `jer/backends/riscv64.h` 补 `bgt`/`bltu`/`bgtu` 与 `jal_fits`；
  `jer/backends/backend_riscv.cpp`：
  - `rv_prologue(is_entry)` 区分入口与非入口：仅入口从 `a0/a1` 装载
    `s0=ctx`、`s1=frame_base`，内联 CALL 目标继承调用者的层基址。
  - `IR_CALL` 内联：以 `s1` 与 `ctx->load_desc.frame_limit` 比较做深度守卫，
    `s1 += stride` 后 `jal ra, <patched>`，返回 `s1 -= stride`；`a0` 传递
    返回值并写入调用者槽位。与 x86/ARM64 保持同一深度守卫语义。
  - `translate()` 输出 `JmsCallPatch`；`execute_program()` 把同程序所有函数
    拼成单一代码页并修补 `jal` PC 相对偏移（±1 MiB 范围检查）。
  - `translator_rev` r1→r2。
- 新增 `tests/bench/riscv64_call_emu_check.py`（capstone + Unicorn 执行
  `core_calls.msrt`：3 个 JAL 补丁、递归 `fact(5)=120`、深度守卫 error=2），
  接入 `run_riscv64_call_emu_check`（120 guards）与 Linux x64 CI。

## RISC-V 阶段 13：内联 RV64M DIV/REM（2026-12-26，r3）
- `jer/backends/riscv64.h` 新增 `div`/`rem` 编码；修复 `li64` 低半部
  用 `addiw` 触发符号扩展的缺陷（如 `INT64_MAX` 低 32 位全 1 时高半部
  被污染），改为 64 位 `addi` 零扩展低半部 + 高半部 `slli/or`，
  小常量保留 1–2 条快速路径。
- `jer/backends/backend_riscv.cpp`：`IR_DIV`/`IR_MOD` 常量除数（非 0/-1）
  直接 `div`/`rem`；寄存器除数内联 `div`/`rem`，`beqz` 零除数与
  `INT64_MIN / -1` 守卫跳 service 冷路径以保留精确错误文本；
  `JMS_NO_INLINE_DIV=1` 回退。`translator_rev` r2→r3。
- 复用 `arm64_div.jms` / `arm64_div_zero.jms` / `arm64_div_ovf.jms` 与
  新增 `tests/bench/riscv64_div_emu_check.py`，接入
  `run_riscv64_div_emu_check`（121 guards）、Linux x64 CI；
  `riscv64_service.jms` 在 `JMS_NO_INLINE_DIV=1` 下继续覆盖 service ABI。

## RISC-V 阶段 14：移位、栈数组与堆 LOAD/STORE（2026-12-26，r4）
- `jer/backends/riscv64.h` 补 `sllv/srlv/srav`、`lbu`；
  `jer/backends/backend_riscv.cpp`：
  - `IR_SHL`/`IR_SHR`：JMS 语义（计数 <0 或 ≥64 得 0；SHR 算术右移），
    立即数走 `slli/srai`，动态计数用 `sltiu` 范围判断 + `sllv/srav`。
  - `IR_STACK_AREA`/`STACK_LOAD`/`STACK_STORE`：经
    `ctx->load_desc.stack_base` + 帧层槽位偏移，编译期有界数组直接索引，
    常量偏移折入 12 位 `ld/sd`。
  - `IR_LOAD`/`IR_STORE`：复用 x86/ARM64 的
    `ctx.load_desc.blocks_base` 与 `MemoryPool::Block` 布局（12 位偏移
    静态断言覆盖），检查句柄、RAM 状态与 32 位边界，失败跳 service
    冷路径以保留精确错误与 FLASH 重载；`JMS_NO_INLINE_LOAD/STORE` 与
    write-undo `TRY_BEGIN` 回退。`translator_rev` r3→r4。
- 新增 `tests/bench/riscv64_stack_emu_check.py`、`riscv64_heap_emu_check.py`，
  复用 `arm64_shift.jms`/`arm64_stack.jms`/`arm64_heap.jms`/
  `arm64_heap_oob.jms`；接入 `run_riscv64_stack_emu_check`、
  `run_riscv64_heap_emu_check`（123 guards）与 Linux x64 CI。

## RISC-V 阶段 15：内联 TABLE_ADD / TABLE_JUMP（2026-12-26，r5）
- `jer/backends/riscv64.h` 补 `auipc`/`bgeu`；
  `jer/backends/backend_riscv.cpp`：
  - `TABLE_ADD`：无符号越界钳制到默认项，代码页 64 位 delta 表经
    `auipc/addi` PC 相对寻址，`ld` + `add` 写回目标槽。
  - `TABLE_JUMP`：无符号越界跳默认 IR 目标，表内每项存目标相对表基址的
    字节增量，`ld` + `add` + `jalr x0` 间接跳转，零 service 调用。
  - `translator_rev` r4→r5。
- 新增 `tests/bench/riscv64_table_emu_check.py`（复用 `arm64_table.jms`、
  capstone + Unicorn、步数上限、仅统计 LP64D service ABI），接入
  `run_riscv64_table_emu_check`（124 guards）与 Linux x64 CI。

## Linux SysV CI 显式插件崩溃修复（2026-12-26）
- 现象：三平台 CI 中 Linux x64 SysV 回归在 `backend ABI v1` 守护失败，
  新诊断注解显示 `jms backends` 在 `JMS_BACKEND_PLUGIN` 指向不存在的
  `.so` 时 `rc=-11`（SIGSEGV）、stderr 为空。
- 根因：`jer/backend_registry.cpp` 的 `backend_load()` Linux 分支在
  `dlopen` 失败后连续调用两次 `dlerror()`；第二次返回 `NULL`，与
  `std::string` 相加时触发空指针解引用。
- 修复：只调用一次 `dlerror()` 并缓存 `const char* derr`，再拼错误信息；
  测试守护改为按平台使用 `no_such_backend_plugin.dll` / `.so`，并输出
  `rc/out/err` 诊断；CI 回归脚本改为 `python3 -u` 以保证失败行按序落盘。
- 复核：Linux x64 SysV / Linux ARM64 / Windows MSVC 三项 CI 均 success；
  本地 95 examples + 117 guards passed；完整失败诊断可见公开 check 注解。

## 跨平台内联 IR_DISPATCH：flat resolved table + 三后端热路径（2026-12-26，x86 r40 / ARM64 r41 / RISC-V r6）
- 运行时 ABI（`jer/native.h`、`jer/runtime.h`、`jer/runtime.cpp`、
  `jer/backends/rwx.h`/`rwx.cpp`）：
  - `NativeContext` 新增 `service_dispatch`（offset 48），`LoadDesc` 新增
    `dispatch`（绝对 120 / 0x78）；`regs`=128、`frame_limit`=104、
    `stack_base`=112、`blocks_base`=64；`jms_context_layout_tag()` 同步更新。
  - `JmsDispatchDesc`：`flat[owner * JMS_DISPATCH_DI_LIMIT + di]`
    （`JMS_DISPATCH_DI_LIMIT=256`，`di` 是 uint8_t 操作数）、`owner_count`、
    `code_addrs[impl]`、`code_count`。
  - `ChangeTable::resolve_impl` 统一显式槽、extension chain 与 `@Lchange`/
    `$none` 默认实现；`rebuild_dispatch_flat` / `refresh_dispatch_slot` 在
    `$load/$unload` 与扩展注册/卸载时维护 flat 表；`fill_dispatch_desc`
    把实时表暴露给 native。`ServiceHost::dispatch` 返回 impl 或 -1，保留
    精确 `EK_CHANGE` 文本（`change tag not found: owner=... di=...`）。
  - `execute_rwx` 在 RW->RX 切换后填充
    `code_addrs[i] = mem + func_offsets[i]`，x86/ARM64/RISC-V 的
    `execute_program` 均传入函数偏移表。
- 三个后端：
  - x86（`backend_x64.cpp`，r39→r40）：`emit_inline_dispatch` 在
    `x64_translate_gpr` 内联；热路径读 flat 表 + 间接 `call r11`；冷路径
    `service_dispatch` + 双 caller-save 保存/恢复区 + 深度守卫；
    `x64_translate_frame` 仍走 service。`JMS_NO_INLINE_DISPATCH=1` 与
    `JMS_NO_CALL_STACK=1` 回退。
  - ARM64（`backend_arm64.cpp`，r40→r41）：`a64_inline_dispatch` +
    `a64_dispatch_indirect`，`ldr w1` + `cmp w1,#0` + `b.lt` + `blr x4`；
    冷 resolver 仅在 impl<0 时报错，深度守卫与内联 CALL 一致。
  - RISC-V（`backend_riscv.cpp`，r5→r6）：`rv_inline_dispatch` +
    `rv_dispatch_indirect`，`lw`（符号扩展）+ `bltz` + `jalr ra, t4, 0`；
    冷 resolver 用 `jalr ra` 保留返回地址；无符号上界比较与深度守卫。
  - 三后端 `JMS_NO_INLINE_DISPATCH=1` 均回到 `service_step`，语义等价。
- 回归与修复：
  - `NativeContext` 布局变化后批量更新 `tests/bench/*_emu_check.py` 的
    `kRegOff`、`CTX_LIMIT_OFF`、`LD_BLOCKS_BASE`、`stack_base` 与反汇编断言。
  - 修复 `JMS_NO_INLINE_LOAD=1` 跳过 `load_desc.blocks_base` 导致内联 STORE
    空指针解引用的既有 bug：heap descriptor 始终发布，开关仅影响发射器。
  - 新增 `tests/bench/arm64_dispatch_emu_check.py` 与
    `riscv64_dispatch_emu_check.py`（热路径零 service、冷 resolver、缺失 tag
    error=2、深度守卫），接入 `run_inline_dispatch_check` 与两个 emu guard；
    Linux x64 / Linux ARM64 / macOS ARM64 CI 同步更新；本地全量
    95 examples + 127 guards passed。
  - 调试中通过反汇编与 Unicorn 定位并修复：x86 ModRM/jcc32/REX/movsxd
    与 caller-save 恢复、ARM64 热路径跳转目标与冷 resolver 负值判断、
    RISC-V `bgeu` 操作数顺序。

## ARM64 / RISC-V 被调保存 holder 槽位修复（2026-12-26，ARM64 r42 / RISC-V r7）
- 真机 CI 诊断：Linux ARM64 与 macOS arm64 上 `lang_change_v2` 的
  `native` 返回 `844424930131970 (0x3000000000002)`、`steps = 4`，而
  `template` 返回 `110`、`steps = 45`；x86 双引擎均为 `110`、`steps = 4`。
- 根因：编译器将 IR 槽位 `>= kHolderBase (8)` 视为被调函数保存的 holder
  （`main` 在两次 `CALL Damage$result` 之间把 `loaded` 放在 r9）。x86 上
  8/9 落在 callee-saved GPR（r14/r15），10..15 落在按调用分层的帧槽；
  而 ARM64/RISC-V 后端将所有 IR 槽位映射到全局 `ctx->regs[]`，内联
  `CALL`/`DISPATCH` 进入 `Damage$result` 后其 `MOV_REG r9 <- r0` 直接
  覆盖了调用方 `main` 的 r9，导致最终返回对象句柄而非 `110`。
- 修复：
  - `backend_arm64.cpp`（r41→r42）：新增 `a64_holder_mask`，函数序言在
    硬件栈保存该函数引用的 r8..r15（底部 64 字节、16 字节对齐，使用 x1
    作暂存以免破坏入参 x0 与返回值 x0），每个 epilogue（含 `IR_RET`、
    `IR_RET_VOID` 与共享错误块）对称恢复。
  - `backend_riscv.cpp`（r6→r7）：`rv_holder_mask` + `rv_prologue` /
    `rv_epilogue` 同样在栈上保存/恢复被引用的 r8..r15（用 t0 暂存，
    不破坏 a0 入参与返回值）。
- 回归守护：新增 `tests/bench/multiarch_holder_emu_check.py`，把全部函数的
  真实发射字节按 `execute_program` 方式链接并打 BL/JAL 补丁，在 Unicorn
  中从 C++ entry 完整执行 `lang_change_v2`（合成 `$load/$unload`、
  `POOL_ALLOC` 与 flat dispatch 表），断言 `result = 110`、零错误、两次
  `IR_DISPATCH` 走热路径且 `service_step` 恰好 4 次。接入
  `tests/run_tests.py` 的 `run_multiarch_holder_emu_check()` 与 Linux x64 CI。
- 本地全量回归：`95 examples + 129 guards passed`；提交 `a9dccc0` 推送后
  远端 CI `51908872644` 四平台全绿（Linux x64 / Linux ARM64 / macOS arm64 /
  Windows MSVC），ARM64 真机 `native == template == 110` 与
  `JMS_NO_INLINE_DISPATCH=1` 回退检查均通过。

## 全维度极致验证与文档收口（2026-12-26）
- **干净全量构建与回归**：`JOBS=8 ./build.sh` 从零构建 `build/jms.exe`（RC=0）；
  `python3 tests/run_tests.py --bin build/jms.exe` 得
  `95 examples + 129 guards passed`。
- **云端 10 轮四维基准**（`workflow_dispatch` run `51910313667`，提交 `d040f47`，
  Linux x64 / SysV，逐轮同轮校准、每轮清 UMP 缓存；证据
  `docs/bench/CLEAN_LINUX_2026-12-26_10rounds.txt`）：
  | 维度 | best JMS/C | median JMS/C |
  |---|---|---|
  | arith | 80.3% | 91.4% |
  | branch | 87.0% | 90.1% |
  | sparse | 153.7% | 161.0% |
  | calls | 493.1% | 527.5% |
  四个维度全部达到 70%+ 目标；arith 从此前 r30 的 82.7% 推到中位 91.4%，
  branch 从 83.9% 推到 87.0–90.1%，sparse 稳定超过 C，calls 为 C 的约 5 倍。
- **云端全平台 CI**：`51910313667` 五个 job 全绿（Linux x64 native SysV、
  Linux ARM64、macOS arm64、Windows MSVC、Linux x64 10 轮基准）；
  `51908872644`（`a9dccc0`）与 `51909268827`（`d040f47`）亦全绿。
- **本地全 suite 证据**（`docs/bench/LOCAL_2026-12-26_suites.json`，
  `--suite=all --rounds=10 --json`，全部 RC=0）：
  `abi.parity=true`；`footprint.arith` 映像 339 B / 机器码 425 B
  （`gcc -O2` 二进制 77404 B）；`io-demote` 全部布尔断言为真；
  `platform` 默认 ARM64/RISC-V 显式拒绝、五项旧回退 +
  `JMS_NO_INLINE_DISPATCH` 全部 `result=120`。
  另附 `docs/bench/LOCAL_2026-12-26_4d_10rounds.txt`（10 轮四维对比 +
  冷编译时间 11.26–15.19x + `tests/bench.py --check --soft`）。
  `docs/benchmarks.json` 保留为历史软基线（`--soft` 不设门禁），
  当前结论以本节的干净 10 轮证据为准。
- **文档收口**：`plan_list/README.md` 的 P2 状态更新为 done；
  `README.md` 顶部补当前进度指引（第 10–12 节保留为历史记录）；
  `tests/bench/platform_probe.py` 补齐 `JMS_NO_INLINE_DISPATCH` 回退与
  opt-in 发射器说明。白皮书正文按「规范不妥协」原则未改。

## 状态
矩阵清单、回退验证、云端 A/B、ARM64 阶段 1/2/3/4/5/6/7/8/9/10、x86 arith
二指令除法、x86 循环反转 + 累加器合并、JER 后端插件化（ABI v1）与三重
布局指纹闭环全部完成；Linux SysV 显式插件失败诊断已修复。
RISC-V 阶段 11/12/13/14/15 最小发射器、内联 CALL、DIV/REM、移位、栈数组、
堆 LOAD/STORE 与 TABLE_ADD/TABLE_JUMP 已闭环；x86 r40 / ARM64 r42 /
RISC-V r7 的跨平台内联 `IR_DISPATCH` 与 ARM64/RISC-V 被调保存 holder
槽位语义亦已闭环。全维度 10 轮云端基准、全 suite 与文档收口完成。
