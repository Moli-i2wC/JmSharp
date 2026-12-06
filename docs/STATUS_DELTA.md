# 白皮书状态表差异（实现侧，非规范）

> 白皮书 13.1/13.2 的状态表写于阶段 1 之前，仍把「核心语法」「标准执行
> 框架」等标为未实现。按本轮约束**不改白皮书**，这里逐项记录实现现状，
> 供 v1.2 裁决。

| 白皮书条目 | 白皮书状态 | 当前实现 | 证据 |
|---|---|---|---|
| 13.1 核心语法（变量、运算、控制流） | 未实现 | 已实现：`.jms` lex/parse/类型检查/IR | `examples/*.jms` 10 例；`run_tests.py` 前端负例 |
| 13.2 阶段 2 `.jms` 前端 | 待办 | 已实现，含 `#useFFI` 源码声明 | `examples/ffi_source.jms` → 28 |
| 3.1 组件化 JER | 仅设计 | 已实现：pools/change/abi 注册在 JER 上 | `jer/runtime.h` `JerComponents` |
| 3.2 OS 只读映射 | 仅设计 | 已实现：Win64 COW→`PAGE_READONLY`、POSIX `PROT_READ` | `ReadOnlyImage`；远程 Linux 实测 |
| 3.3 全 opcode 发射 | 子集 A | 已实现：内联 + 3.3 服务桩；跨函数 CALL 为 rel32 + frame 分层 | `jms native` 的 `inline_calls=N` 断言 |
| 3.4 GPR 映射与多平台 | 仅设计 | Win64/SysV 有发射器；ARM64/RISC-V 明确拒绝 | `--platform=` 与 `run_platform_rejection_check` |
| 3.5 RW→RX 与 `frame_base` | 仅设计 | 已实现 | `Executor::execute_program` |
| 3.6 `.ump` 缓存 | 仅设计 | 已实现，40 B 头 + 五条件校验 | `.ump integrity` 断言 |
| 3.7 ExecutionTrack | 仅设计 | 已实现，模板桩作对照基线 | 双轨等价断言（26 例） |
| 4.6 `RS_RUNTIME` 槽绑定 | 部分 | 已实现，不回填 IR | `spec_slot.msa` |
| 5.1 六级池 | 仅设计 | 已实现降级链 | `spec_pool.msa` |
| 5.2–5.7 评定值/2-Base/Token/迁移/安全点 | 待验证 | 机制已实现；**参数未标定** | `spec_protocol_selftest()` |
| 7.3 句柄表 | 新条款 | 已实现，含 `FFI_HANDLE` 类型 | `handle_bridge.msa` |
| 10.1 `#useFFI` | 待办 | 已实现 | `examples/ffi_source.jms` |
| v0.1.0 `@root/@change/@Lchange` + `~> [tag(seq)]` | 新语法 | 已实现；`@change` 折叠为直接 CALL，`@Lchange` 保留运行期分派 | `lang_change.jms`、`lang_lchange.jms` |
| v0.1.0 `alloc(n)` + `a[i]` / 反引号字符串 | 新语法 | 已实现：动态下标走 `imm=-1`/`src2`，复用池 LOAD/STORE；字符串支持 `${}` 插值（见下） | `lang_array.jms`、`lang_string.jms`、`lang_dynindex.jms` |
| `for/break/continue`、`double`/f64 字面量 | 新语法 | 已实现：解糖到现有跳转；f64 字面量按位模式承载，算术/比较用专用 opcode（不再经 FFI 往返） | `lang_for.jms`、`lang_f64.jms`、`lang_f64_arith.jms` |
| 全精度 `full`（Q64.64）| 用户新增需求 | 已实现：128 位定点、寄存器对、四则运算、六种比较与取负；原生 f32/f64 算术与比较亦有专用 opcode | `lang_full.jms`、`lang_f32.jms`、`lang_f64_arith.jms` |
| `${}` 插值与嵌套块作用域 | 新语法 | 已实现：`STR_FMT`/`STR_APPEND` 拼接池字节块，按标量类型选格式（int/bool/f32/f64/full），并按第一个 0 字节裁剪对齐填充；嵌套块变量遮蔽 | `lang_interp.jms`、`lang_interp_scalar.jms`、`lang_scope.jms` |
| 单精度 `float`/`f32` | 用户新增需求 | 已实现：真正的 binary32（字面量 `1.5f`、专用 `F32_*` opcode、与 `FFI_F32` 同一表示、f32↔f64 隐式转换） | `lang_f32.jms` |
| `<<` / `>>`、浮点取负 | 新语法 | 已实现：`IR_SHL`/`IR_SHR`（算术右移）、`FNEG`/`FULL_NEG`；所有比较统一返回 bool | `lang_f32.jms`、`lang_full.jms` |
| `full` 作返回类型 | 用户新增需求 | 已实现：装箱返回（16 B 池块 + 句柄），调用方解箱并释放；`CALL`/`RET` 语义不变 | `lang_full_return.jms` |
| `to_int` / `to_f64` / `to_f32` / `to_full` | 新语法（白皮书无 cast 语法） | 已实现：`I2F64`/`F64_TO_I`/`I2FULL`/`FULL_TO_I`，向零截断 + 范围检查 | `lang_convert.jms` |
| `mpit`（资源池条目地址）一等类型 | 用户新增需求 | 已实现：`alloc`/字符串字面量产出 `mpit`，`p[i]` 只接受 `mpit`，仅 `==`/`!=`，`to_int` 为显式逃生口，可作参数；**直接地址化**（块头/边界/ pin）排在 P2 | `lang_mpit.jms` + 5 条护栏 |
| **变量贮存器**（局部变量进寄存器槽） | 用户新增需求（**有意偏离 2.7**） | 已实现：槽 8/9 为变量区（在调用窗口 0..7 之上，CALL 不会覆盖）；参数与局部变量从高往低分配、作用域用编译期栈回收，超出窗口回落帧槽；读变量不产生 IR | `tests/bench/hot_int.jms` 的 IR（13 条、零 spill）、45 个示例 |
| JER 内联整数除法与比较 | 用户新增需求 | 已实现：`IDIV/MOD`（`REX.W+F7 /7`，零除与商溢出守卫回落服务桩）、三路比较 `CMP`（`cmp`+`setg/setl`+`sub`）；`hot_int` 42 071→1 188 µs | `tests/bench/asm_ratio.py`、`run_tests.py` 的 `inline DIV/MOD/CMP` 检查 |
| 汇编相对速度目标 84.69% | 用户新增需求 | 已度量：`T_asm/T_jms = 0.0184`（差 54.5 倍），根因是服务桩；P2 收口，`--gate` 达标后启用 | `tests/bench/asm_ratio.py`、`docs/BENCHMARKS.md` §5 |
| 块作用域覆盖 `if`/`while`/`for` | 语言语义（13.4 待定义，按 C 惯例） | 已实现：每个分支/循环体与整个 `for` 语句各是一个作用域；修掉「块内新声明从不移除」的旧漏洞 | `lang_scope2.jms` + 3 条护栏 |
| 诊断位置与错误码 | 工程要求 | 已实现：`文件:行:列: error[EXXXX]: 消息` + 源码片段 + `^`；18 个码双向对齐 | `docs/ERRORS.md`、`tests/run_tests.py` |
| 11.4 进程内基准 | 白皮书标「未产出」 | 已实现：`jms bench`（一次加载、N 次执行、p50/p95）+ 线性自检 | `docs/BENCHMARKS.md`、`tests/bench.py` |
| `else if`、非 `void` 函数的缺 `return` 检查 | 新语法 / 新诊断 | 已实现：`else if` 解糖为嵌套 `if`；可达性检查（`return` 与两支皆返回的 `if/else`） | `lang_convert.jms`；`tests/run_tests.py` 负例 |
| 10.3 变长参数 / 结构体偏移 / 回调返回结构体 | 未列 | 已实现 | `ffi_variadic.msa`、`ffi_layout.msa`、`ffi_cb_struct.msa` |
| 10.4 加载期静态 thunk | 待办 | 已实现 | `static_thunks=N` 断言 |
| 11.4 性能报告 | 未产出 | 仍**未产出**，仅有基线与边界说明 | `docs/PERFORMANCE_BASELINE.md` |
| 13.4《JMS 语言规范》 | 待写 | 仍**待写**，仅有实现侧说明 | `docs/JMS_LANGUAGE_SPEC_NOTES.md` |
| INV-4 / 阶段 3 机制 | 待验证 | 机制已实现，参数标定与灵敏度分析未做 | 池自检 |

私有扩展（规范未定义，需裁决）：`flags.bit2..bit5` 四张追加段、
16 B `MsrtFfiCallbackRecord`（`target_func`）、`FFI_HANDLE=13`、
`type:name@offset` 结构体字段语法。
