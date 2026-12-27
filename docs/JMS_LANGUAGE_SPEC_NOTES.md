# `.jms` 语言实现说明（实现侧，非规范）

> 白皮书 13.4 把《JMS 语言规范》列为待写；本文件只是**当前实现的事实
> 记录**，不是规范条款，也不修改白皮书。若出 v1.2，应由规范侧裁决。
>
> 同步基线：v0.6.0-Pre + 全语法修复版（设计 09 / 11 已落地）。完整语法清单与
> 审查结论见 `docs/JMS_SYNTAX_AUDIT.html`。本文件已清除旧版重复条目与过时的
> `mpit` 类型描述。

## 1. 程序结构

```
program   := directive* func+
directive := '#useFFI' '(' block ')' | '#ffi' | '#extern' | '#field'
           | '#struct' | '#callback'
func      := type ident '(' params ')' '{' stmt* '}'
type      := 'int' | 'bool' | 'void'
           | 'float' | 'f32'          // IEEE-754 binary32
           | 'double' | 'f64'         // IEEE-754 binary64
           | 'full'                   // Q64.64 定点
           | 'valt' | 'tab_valt' | 'str'
           | type '*' | 'const' type '&'
           | $typename 别名 | 类名
```

注：完整语法（注解、`~>` 复式列表、语句、表达式优先级、内建表）以
`docs/JMS_SYNTAX_AUDIT.html` 为准；本文件仅记录实现侧事实。

`#useFFI` 块形如 `#useFFI({ { abi: "c", lib: "ffi_sample" } })`；`lib` 可省略
（栈解析在加载期按平台补全扩展名）。`#extern` 与 `#ffi` 都登记 ABI 符号，
前者另外注册为 `.jms` 可调用名。`#callback c name sig -> jms_func` 把目标
函数写入 callback 表，由 10.4 在加载期预生成静态 thunk。

## 2. 已定义的语义

| 主题 | 当前实现 |
|---|---|
| 整数 | `int64_t` 补码；`+ - *` 自然回绕，不抛溢出错误 |
| 除法/取模 | `/` 与 `%` 检查除零及 `INT64_MIN / -1`，按 JmsError 报错；前端**不**常量折叠（`10/0` 仍生成 `DIV`） |
| 比较 | `< <= > >= == !=` 由 `CMP`（-1/0/1）合成；`<=> ` 直接返回 `CMP` |
| 短路 | `&&`/`||` 折成条件分支，不生成逻辑栈指令（6.5） |
| 求值顺序 | 二元表达式：左操作数先求值，其结果在右操作数求值前**显式 spill 到帧槽**（2.7），浮点路径同样如此（否则右操作数中的 `CALL` 会把自己的实参装入 r0.. 覆盖左值，`full` 更是整对）。调用参数从左到右求值后依次入帧槽，再按宽度装入 r0.. |
| 赋值/作用域 | 与 C 一致：`{}`、`if`/`else if`/`else` 分支、`while` 体、`for` 体（含 init/update）各是一个作用域；内层可遮蔽外层，退出即恢复。名字解析全在编译期完成，运行时零开销；局部变量与参数一律显式 `SPILL`/`RELOAD` |
| 调用约定（前端） | 参数按宽度装进 `r0..`：普通类型 1 个寄存器，`full` 占一对 `(r, r+1)`；callee 序言成对 SPILL |
| `full` 返回值 | **128 位寄存器对返回**：`IR_RET flags=1, src1=hi, src2=lo`；`IR_CALL flags=1` 的调用方从 `NativeContext::full_ret_lo` 取低半，`x64/ARM64/RISC-V` 三后端与解释器一致。消除旧版每次调用的 16 字节池装箱、两次 LOAD 与 POOL_FREE |
| 控制流 | `if/else if/else`、`while`、`for`、`switch`（支持 `break` 跳出）、`try/catch`；非 `void` 函数必须有必然返回的路径，落空报 `E0101`；无 `break` 的 `while(true)` / `for(;;)` 视为必然返回 |
| 复合赋值 | `+= -= *= /= %= <<= >>=`，词法为单一记号，解析期解糖为 `x = x <op> expr` 后折叠为既有 IR（包括 `x /= 2^k` 的有符号偏置快路径） |
| 块内函数 | 块内可定义函数，发射时以 `__blk<N>$<ns::name>` 改名，仅在当前块及其嵌套块可见；注解参数按 `key = value` 解析并保留，`@main` 仅接受 `priority = N` |
| 字符串内建逻辑 | `str + str` 走 `IR_STR_CONCAT`，`str < <= > >=` 走 `IR_STR_CMP`；显式库 `@logic` 绑定优先。`print/println` 支持多参；裸名 `alloc/free/alen` 与 `$Core::mpit::*` 为同一内建别名 |
| 多参数ABI（E4） | 超过 8 参数的函数自动把第 7 字之后的参数打包进一个 `valt` 池块，句柄经第 8 个参数槽传入；上限 64 参数，后端 ABI 不变 |
| 引用捕获 | `[&x](...)` 在 `__env` 保存栈指针，通过 `IR_ADDR_LOAD`/`IR_ADDR_STORE` 读写共享变量；按值捕获仍走直接寄存器路径 |
| 平台绑定（E6） | `build --platform=NAME` 将 16 字节平台指纹写入 `FLAG_PLATFORM_FP`，运行期拒绝错平台（可 `--platform=` 显式覆盖） |
| FFI 值 | 整数按 IEEE-754 位模式承载 `f64/f32`（VM 内部只有整数）；指针与句柄是整数 ID |
| 异常 | JmsError 从解释器/服务桩冒泡到 CLI；FfiRuntime 把宿主错误转成 JmsError；**C++ 异常绝不跨过机器码服务调用边界** |
| 并发 | 单一执行线程；5.7 的安全点临界区用互斥模拟短 STW，尚**没有**并发 mutator、读屏障或内存模型 |
| Change（change 篇） | `@root` 标记本体；`@change`/`@Lchange` 的 `~> [tag(seq), {binding}]` 契约生成 4.6 主表。`f[seq](x)` 中 **`@change` 编译期折叠为直接 `CALL`**（热路径 O(0)、无查表，native 步数 0），`@Lchange` 保留 `IR_DISPATCH` 以便运行期替换。`tag(0)` 是默认重载 |
| 字符串（符号篇 5） | 反引号字面量编译为池字节块（句柄是 int64），`\n` / `\t` 转义；`${}` 插值与主表达式共享编译期作用域（const、别名、命名空间）及真实行列诊断，编译为 `STR_FMT`/`STR_APPEND`，按标量类型选格式：`int`→`%lld`、`bool`→`true/false`、`f32`→`%.9g`、`f64`→`%.17g`、`full`→`%.20Lg`。池块按 8 字节取整，逻辑文本在**第一个 0 字节**结束；`s[i] = "A"` 可写单个字符（`IR_STORE_BYTE`） |
| 下标/列表（符号篇 7） | `alloc(n)` 分配 n 个 int64 元素；`a[i] = v` 与 `a[i]` 复用 ABI 无关 `IR_STORE`/`IR_LOAD`。常量下标走立即数快路径；动态下标令 `imm=-1`、偏移放 `src2`（STORE 的值移到 dst），**不新增 opcode、不改 .msrt 格式**；越界由服务桩原有边界检查拒绝 |
| `for/break/continue` | 解糖为标签 + `IR_JUMP`/`IR_BRANCH_FALSE`；循环外使用在编译期报错。`for(init;cond;update)` 的 init/update 支持变量声明与赋值 |
| `f64` 字面量 | `double` 局部与 `1.5` 字面量编译为 IEEE-754 位模式（`MOV_IMM64`）；经 `#extern` 与真实 C double 互操作 |
| 原生 f64 算术 | `FADD/FSUB/FMUL/FDIV/FCMP`（opcode 0x8C..0x8F/0x97）直接在 int64 位模式上运算，比较结果经 flags 编码为布尔 |
| **`float` / `f32` 单精度** | 真的 binary32：字面量 `1.5f` 在词法阶段就舍入成 32 位模式，寄存器里是**零扩展的 32 位位模式**。`F32_ADD/SUB/MUL/DIV/CMP`（0x9A..0x9E）在 `float` 上运算，`F32_FROM_F64`/`F32_TO_F64`（0x9F/0xA0）做隐式加宽/窄化（C 式通常算术转换）。`#extern` 的 `f32` 参数/返回值就是这套表示，和 `FFI_F32` 的 4 字节编组逐位一致 |
| 浮点取负 | `FNEG`（0xA1，按 `flags` 区分 f64/f32 的符号位翻转，精确无舍入）与 `FULL_NEG`（0xA2，128 位补码取负） |
| 内建 | `alloc(n)`、`to_int/to_f64/to_f32/to_full`、`len(s)`、`print(x)` / `println(x)`。`print` 接受 `int`/`bool`/`f32`/`f64`/`full`/字符串，文本格式与 `${}` 插值一致；`len` 只接受 `str`，按 NUL 计长 |
| `valt` / `tab_valt` / 指针 | `valt` 是池块句柄的一等值类型（由 `alloc(n)` 产出，支持 `p[i]`）；`tab_valt` 只能读取池条目信息；`T*` 为指向栈/标量变量的独立指针类型（64 位地址，C 风格 `&x` / `*p`）；`tab_valt*` 为池句柄专用高级类型（直接持有池句柄，`*` 取首槽）。`mpit` 类型全位置禁用，仅保留 `$Core::mpit::*` 内存管理器；编译期 mpit 仅是编译器内部临时万能类型 |
| `@valt` / class ABI（设计 11） | 所有 `class` 隐式即 `@valt`：`this` 是 `valt` 句柄的逻辑形式，方法统一带隐式 valt 首参，不再随字段有无切换 ABI；`@valt class` 显式声明容器，允许字段与 `new`；`obj.m(args)` 隐含 valt 体，`C::m(body, args)` 必须显式带 valt 体（漏写报 `E03xx`），两者编译为同一直接 CALL。`@entry class` 概念上绑定内建「JmS标准Main入口逻辑」，该逻辑编译期优化掉后 valt 体被消除 |
| `#` / `$` 时机（设计 09） | 编译期指令用 `#`（`#useFFI/#ffi/#extern/#field/#struct/#callback`）；`~>` 列表中的运行期钩子条件用 `$ifdef(sym)` / `$if(sym >= n)`，`&&` 连接；旧 `#ifdef` / `#if` 在 `~>` 内为硬报错 |
| 比较结果 | **所有**比较（`int`、`bool`、`f32`、`f64`、`full`）都产生 `bool`；`<=>` 产生 `-1/0/1` 的 `int` |
| 汇编层 | 浮点/字符串/定点 opcode 同样有 `.msa` 助记符（`FADD`、`F32_MUL`、`FULL_CMP`、`STR_FMT` 等），`flags` 作为第四个操作数（比较关系 0..6、`STR_FMT` 格式 0..4）；`dump` 在 `flags` 非 0 时打印 `f=N` |
| 移位 | `<<` / `>>` 为整数专用（`IR_SHL`/`IR_SHR`，右移显式算术移位），优先级与 C 一致：比较 < 移位 < 加减 |
| 显式数值转换 | `to_int` / `to_f64` / `to_f32` / `to_full`（白皮书没有 cast 语法，按 `alloc(n)` 的内建风格）。`I2F64`（0xA3）、`F64_TO_I`（0xA4，向零截断 + 范围检查）、`I2FULL`（0xA5）、`FULL_TO_I`（0xA6）。`to_int` 拒绝 `bool`（先 `to_int` 的是数值，不是真假）；`f32`/`f64` 之间的转换复用 `F32_FROM_F64`/`F32_TO_F64` |
| 逐零截断语义 | `F64_TO_I` 用 C 语义（向零截断），超出 `int64` 范围抛错而不是 UB；`FULL_TO_I` 必须看 `hi` 的符号判断「负的非整数」，因为 Q64.64 的负值以补码保存，`-1.75` 是 `hi = -2, lo = 2^62`，而正数 `1.75` 的 `lo` 同样 `>= 2^63` |
| 诊断 | `文件:行:列: error[EXXXX]: 消息` + 该行源码 + `^`。码段：`E00xx` 词法/语法、`E01xx` 声明与作用域、`E02xx` 类型与运算符、`E03xx` 调用与 `C=8` 预算、`E04xx` 控制流、`E05xx` 指令与分派、`E06xx` 内建、`E07xx` 内部。表达式/语句用节点起始列，函数级事实回落第 1 列 |
| 控制流可达性 | 非 `void` 函数必须有一条必然返回的路径：`return`、两支皆返回的 `if/else`、以及无 `break` 的 `while(true)` / `for(;;)` 均视为终止 |
| `else if` | 语法糖：`else` 后若是 `if`，把该 `if` 语句作为 else 分支的单条语句，不新增 IR 形状 |
| **`full` 全精度定点** | Q64.64：一个 int64 整数部分 + 一个 uint64 小数部分（单位 2^-64），共 128 位，比 f64 的 53 位尾数高得多。字面量 `12.34full` 在词法阶段由十进制直接转 Q64.64（二进制长除法 + 四舍五入，不经 f64，所以 `0.1full != 0.10000000000000001full`），发射 hi/lo 两条 `MOV_IMM64`；`FULL_ADD/SUB/MUL/DIV/CMP` 用寄存器对 `(r, r+1)`；乘法用 32 位 limb 实现 128 位精度，除法用 long double 归一化；`FULL_CMP` 的 flags 直接输出六种关系的布尔 |

## 3. 尚未定义 / 明确缺口

- 尚未定义：`full` 溢出语义（当前静默回绕）、字符串插值的非标量类型（引用/列表没有文本形式）、反射与 GC 交互
- `full` 返回值走池块，是「IR 结果寄存器只有 64 位」的权宜之计；若规范侧定义 128 位返回约定（`rax:rdx` 或返回槽对），这里应改成零开销方案
- 可达性检查为保守判定：识别 `return`、两支皆返回的 `if/else` 与无 `break` 的无限循环，不识别更复杂的常量条件
- `f32` 的文本化只有 9 位有效数字（`%.9g` 是能唯一还原 binary32 的最短长度）；`full` 的文本化在 MSVC 上退化为 `double` 精度（`long double` == `double`），仅用于显示，不参与运算
- 溢出语义是否应改为「报错」还是「回绕」：白皮书未定，本实现选回绕
- 并发内存模型、读屏障、低延迟 GC 模式（5.7 标为【待验证】）
- `#useFFI` 的 ABI 名重复声明、`lib` 多候选优先级尚未在规范层定义

本文件的任何条目都**不反向写进** `JMS_技术白皮书_v1.1.md`。

## 4. 架构不适配时的性能取舍（本轮决策）

两份 v0.1.0 文档是设计草案，部分语法与现有 IR / 执行框架没有直接对应。
取舍原则是**保持语义可检验，并在同一语义下选性能最佳路径**：

| 文档语法 | 取舍 | 理由 |
|---|---|---|
| `@change`（编译期重载） | 编译期把常量 tag 折叠成 `IR_CALL` | 与文档「编译期 change / JIT 可完全常量折叠」一致；热路径不查表、不进服务桩 |
| `@Lchange`（加载/运行期扩展） | 保留 `IR_DISPATCH` 查 4.6 冻结槽 | 运行期可替换是它的语义；若也折叠会破坏扩展性 |
| 反引号字符串插值 | 池字节块 + `STR_FMT`/`STR_APPEND`（格式种类编码在 `flags`） | 复用现有池句柄表示字符串，不为字符串引入新 IR 类型；插值限定标量。池块按 8 字节取整，所以 `STR_*` 以第一个 0 字节作为逻辑结尾——否则拼接会夹带对齐填充 |
| `a[i]` 任意下标 | `imm=-1` + `src2` 寄存器偏移 | 常量仍走立即数快路径；动态路径复用同一 opcode 与服务桩边界检查，既不改映像格式也不牺牲安全性 |

实测：`lang_change.jms` 的 native 轨道 `steps=0`（全内联），而等价的
`lang_lchange.jms` 因走服务桩 `steps=8`；两者结果与模板轨一致。

## 5. 动态下标的实测

`lang_dynindex.jms`（`alloc(3)` + 变量下标 `i=2`）native 与 template 都得 32；
`lang_for.jms` 用 `for/break/continue` 求 0..9 跳过 3、在 8 停止，得 25
（native 43 步 vs template 488 步）；`lang_f64.jms` 经 C 的 `mix_f64` +
`f64_bits` 往返 4.0 位模式，两轨都得 1。越界下标在**运行期**由服务桩拒绝。

## 6. 单精度与插值的实测

`lang_f32.jms` 用三条互相独立的证据锁定「f32 不是 f64 的别名」：

1. `16777216.0f + 1.0f == 16777216.0f` 为真（binary32 只能精确表示到 2^24），
   同样算式在 `double` 上保留 `2^24 + 1`，再窄化回 `float` 又舍回 2^24；
2. `2.5f * 3.0f` 与经 C 的 `float mul_f32(float,float)` 返回的 `7.5f` 相等
   —— 说明语言层的 32 位位模式与 `FFI_F32` 的 4 字节编组是同一套表示；
3. `-a + a == 0.0f`，取负走符号位翻转（`FNEG`），不产生舍入。

`lang_interp_scalar.jms` 直接把池块当字节读（`s[k]`），逐字节断言五类标量的
文本：`a=42`、`d=1.5`、`g=2.5`、`h=12.75`、`b=true`。在没有插值格式化之前，
`${f64}` 会打印位模式整数；在池块裁剪修复之前，`a=42` 会变成 `a=` 后跟 6 个
NUL 再跟 `42`（用未修复的 `runtime.cpp` 编译的对照二进制返回 2，证明这条
断言确实卡在修复点上）。

## 7. 装箱返回与显式转换的实测

`lang_full_return.jms` 用五条互相独立的断言锁定 `full` 返回值：

1. `half(9.0full) == 4.5full`，装箱后的对子在调用方被成对读出；
2. `avg(1.0full, 2.0full) == 1.5full`，两个 pair 实参 + 一个 pair 返回值同时存活；
3. `q = 1.25full; q = 2.5full` 之后 `q == 2.5full`——修前只 `SPILL` 整数半，得 `2.25`；
4. 2000 次 `acc = acc + twice(0.5full)` 累加到 `2000.0full`，证明池块在每次调用后都被释放；
5. `twice(twice(1.5full)) == 6.0full` 与 `to_int(twice(2.25full)) == 4`，装箱结果可以再进调用与转换。

`lang_convert.jms` 锁定转换语义：`to_int(±1.75)` 得 `±1`、`to_int(±2.5)` 得 `±2`、`to_int(-0.5)` 得 `0`；
`to_f32(16777217.0)` 舍回 `16777216.0f` 而 `to_f64(to_f32(0.1)) != 0.1`（binary32 不可表示）；
`to_full(2) * 1.5full == 3.0full` 说明整数转定点是精确的。同一文件里 `classify()` 用 `else if` 链分档。
`test/run_tests.py` 里另有 `to_int` 越界（`1e20`）的运行期负例、`to_f64(true)` 与 `to_int(1, 2)` 的编译期负例。
