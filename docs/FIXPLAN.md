# 修复计划（2026-12-12 定案）

> 针对 `docs/SUSPECTS.md` 的 30 条。**决定已定**，这里只记"按什么语义做、按什么顺序做"。
> 每条修完就在 `SUSPECTS.md` 对应条目上标 `[已修]` / `[已定，待做]`。

## 0. 已定的语义

| 编号 | 决定 |
|---|---|
| 错误码（C1/C2/E7） | 系统错误**统一 -1**；`err_kind(e)` 返回类别，`$Core::err::<name>()` 是具名常量；用户 `fail(code)` 保持 1..0x0FFF；**池耗尽保持可捕获**（文档改，不是实现改） |
| 句柄（A1/A2/A4） | `type指针槽id 8 位 + 类槽id 8 位 + index 48 位`；类 id 来自 bundle 的 `.cls` |
| 数组（D3） | 只留 `T a[N]`；`{...}` 作为**实参**接受（数组字面量）；`type[]` 只用于形参（无长度） |
| try/again（C3/C5/C6） | `again;` = 仅回滚分配；`again(wundo);` = 连写入回滚；again 有次数上限；回滚按**帧所有权**而非块数 |
| 语法收敛（D1/D2/D4/D5） | `@template` 为唯一拼写（`@templete` 保留为警告别名）；数组只留一种；三种输出**保留**（流语义正当）；`~>` **不改语义**（它就是跨段传参，之前是我读错）；range-for 按"`:` 继承来的数据"统一，不存在三路 |

## 1. 阶段

### P1 错误与回收基础（本次完成）

| 项 | 状态 |
|---|---|
| C1 系统错误码统一 `-1` + `ErrKind` | ✅ 126 个抛点全部带类别 |
| `err_kind(e)` + `$Core::err::<name>()` | ✅ 新 opcode `IR_ERR_KIND=0xB5` |
| C2 池耗尽保持可捕获 | ✅ 文档改为"可捕获"，实现不动 |
| A3 `free(h)` | ✅ 新 opcode `IR_FREE=0xB4`，重复释放报 `EK_HANDLE` |
| A5 `L"..."`/`u"..."` 前缀 | ✅ 改为词法错误（不再静默丢弃） |
| D1 `@template` | ✅ 唯一拼写；`@templete` 给 warning |
| E3 死枚举（REG_GPU/REG_CALLBACK） | ✅ 删除（从未被发出、从未被查询） |

验证：`examples/lang_errkind.jms`（EXPECT 7）覆盖 free / 重复释放 / 越界 / 错误码 / 具名常量；
新增 `wide string prefix` 词法守卫；93 examples + 86 guards 全绿。

### P2 句柄带 type（本次完成）

1. 句柄布局 `[type_slot:8][class_slot:8][index:48]`，`index==0` 表示空句柄。
2. 池块头记录 `type_slot`/`class_slot`，`get()` 校验种类；错用 → `EK_TYPE`。
3. 所有句柄操作（LOAD/STORE/ALEN/STRLEN/STR_CONCAT/SGET/SSET/GC/PRINT/FFI 传参）声明期望种类。
4. `str` 与 `mpit` 不再互认（`same_kind` 去掉那条特例）；`Obj` 用 `class_slot`。
5. 字面量：`IR_STR_LIT` 改为**每站点一次分配**（结果缓存在一个隐藏槽），循环里不再泄漏。
6. 映像版本 +1；`.cls` 的 id 与 `class_slot` 对齐（>255 个类要报错）。

### P3 数组与字面量（本次完成）

- 删除 `int[] a` 之外的多余写法（保持 `T a[N]`）；
- `{...}` 作为实参：按形参类型推断元素类型与长度，生成长度即时的池块；
- `type[]` 限定为形参写法，变量改 `type ts[N]`。

### P4 try/again（本次完成）

- 块记录分配者帧号；`again` 只释放"本 try 帧链上分配且未被带出"的块；
- 新句柄逃出 try 是编译错误；
- `again(wundo)` 开写日志（每条字段写记旧值），`again;` 不记；
- again 次数上限（默认 255），超限走 `break` 语义并回 `EK_STEP`。

**实现结果（2026-12-12）**：

| 项 | 结果 |
|---|---|
| `again;` 次数上限 | 64 次后退化为 `break`，catch 收到 `ERR_SYSTEM` + `err_kind=step` |
| `again(wundo)` | try 体里的每次 STORE 先记旧值（`Handler::undos`），again 时回放 |
| 回滚判据 | **块数水位**（`pool_.watermark()`），不是帧深度 |
| 帧深度为什么不用 | try 体与 try 前的代码在**同一帧**，深度无法区分；用深度会把 `try` 上方刚 `new` 的对象误释放（实测踩到，已回退） |
| 已知限制 | try 内分配、又被 `return` 带出的句柄仍会被释放。要彻底解决需要**编译期逃逸分析 + 自动 pin**，未做 |

### P5 `mpit` → `valt`：内存管理器与值类型分开（2026-12-12 定案）

> **`mpit` 不是类型，也不是关键字**，它是**运行时内核（JER）的内存管理器**。
> 它一直以"通用类型"的样子被使用（数组、句柄都写成 `mpit`），这是错位：
> 一个**管理内存的东西**不该同时是**被内存承载的东西**，更不该占用一个语言的保留字。

| 概念 | 新写法 | 说明 |
|---|---|---|
| 值类型（块/句柄） | `valt` | value type。原来作为类型的 `mpit` 全部改为 `valt` |
| 内存管理器 | `$Core::mpit::*` | `alloc` / `free` / `alen`——**JER 内核入口**，不是语言类型 |
| `mpit` 这个词 | **普通标识符** | 不占关键字；可以当变量名（`int mpit = 5;` 合法） |
| `mpit` 出现在类型位置 | 编译错误 | 提示"它是运行时内核的内存管理器，类型请写 `valt`" |

```jms
valt a = $Core::mpit::alloc(4);     // 4 个 8 字节槽（JER 内核分配）
a[0] = 7;                            // 下标是语法糖，不经过管理器
int n = $Core::mpit::alen(a);        // 4
$Core::mpit::free(a);                // 释放

int mpit = 5;                        // 合法：mpit 不是关键字
```

理由：把"分配地址"和"值住在哪里"分开之后，`type` 才能成为**唯一**的类型描述者，
内存管理器只是它的执行者（见 P6）。这也让 `mpit` 这个名字回到它该在的层次：
`$Core` 的机制，而不是用户的类型。

#### P5.1 `$Core` 是 `$` 系列标识符

- `$Core` 不是关键字、也不是特殊语法：它是**一类标识符**（`$` 开头）。
- `$Core` 下的每一个条目只有两种归宿，没有第三种：
  1. **编译器折叠成值** —— 例如 `$Core::err::range()` → 立即数；
  2. **JER 内核负责** —— 例如 `$Core::mpit::alloc` / `$Core::GC::demote`。
- 因此诊断**必须带完整包名**：

  ```
  error[E0201]: $Core::mpit::alen expects valt, got int
  error[E0002]: unknown operation '$Core::mpit::aloc' (alloc, free, alen)
  ```

  解析器保留全名（不再剥成裸 `alen`），codegen 对 `alloc/free/alen`
  同时认裸名与 `$Core::mpit::*` 全名，错误消息一律用调用点写的那个名字。

#### P5.2 「IR + 包名」：包名跟着指令进映像（已完成）

用户的模型是：`$Core::mpit::alloc` 被编译成 **IR 指令 + 包名**。落地方式：

| 位置 | 内容 |
|---|---|
| `IRInst.reserved[0..1]` | u16 来源 id（0 = 无）——指令大小不变，仍是 16 字节 |
| `Program::origins` / 映像新段 `FLAG_ORIGIN_TABLE` | id → `{全限定名, 行号}` |
| codegen | `OriginScope` 在 `$Core::mpit::*` 分支内设置；`emit()` 自动把 id 写进 reserved |
| JER | 未捕获的错误被重新包装：`<原消息>\n  at <全名>:<行号>` |

实测：

```
error: free on an invalid or already-freed handle
  at $Core::mpit::free:5
```

`dump` 会列出 `origins=N` 与每条 `[i] $Core::mpit::alloc:2`，指令行尾显示 `o=<id>`。
守卫 `origin table` 锁住这一契约（编译 → 重复 free → 断言报错含包名 + 映像含表）。

### P6 增强 `type`：模板 = 创建期固化 type（2026-12-12 定案）

> 模板/泛型在 JMS 里不是两套机制，而是**同一件事**：用 `type` 处理"任何类型"，
> 在**创建期**把类型参数固化下来。内部叫法：**创建期固化 type**。

#### P6.1 布局：用加减算大小，不重排

模板实例化时，对象大小不需要重新布局，只做一次增量运算：

```
new_size = base_size - Σ(被替换类型占用的总大小) + Σ(实参类型占用的总大小)
```

- `base_size` 来自模板的 `.cls`（每个字段的 offset/size 已经在里面）；
- 每个被替换的类型参数，其占用大小从它自己的 `.cls` 读；
- 于是实例大小是**若干次加法**，不是重新分配布局。

#### P6.2 创建：流式填充

```
1. 用 new_size 分配地址（一次分配）
2. 按 .cls 的字段偏移逐段写入实参的字节
3. 可变字段区域（被 type 参数化的部分）按实参类型填充
```

不构造中间对象、不复制整块、不重排内存。

#### P6.3 `.xcls`：高频实例的初始化 IR 缓存

编译期统计模板实例的使用频度。**被大量使用的实例**额外生成一个 `.xcls`：

- 它记录该实例的**初始化 IR 序列**（"分配 + 按偏移写入"的指令序列）；
- 运行时只需把**可变字段区域**填成实际值，其余指令直接执行；
- 等价于把"每个现场都要重新算偏移"变成"一次编译、多次复用"。

于是 bundle 里出现三类文件：

```
main/
  main.ir               IR
  classes/Point.cls     类型布局（每个类一份）
  xcls/Vec$int.xcls     高频模板实例的初始化 IR 序列
```

#### P6.4 与已有机制的关系

| 已有 | 关系 |
|---|---|
| `type ts[N]` / `type[]` 形参 | 创建期固化 type 的**入口**：类型表在编译期已知 |
| `.cls` + 布局指纹（P2 之前的 bundle） | 实例大小的**来源**：`base_size` 与各类型大小都从这里读 |
| `IR_POOL_ALLOC` 的 HandleType | 流式创建的结果仍是一个带类型标签的句柄 |

### P10 编译期优化：优先在编译期做完（2026-12-13 定案，用户要求）

> 原则：**任何能在编译期完成的优化，首选编译期**。理由不是"更优雅"，而是
> 一个 pass 同时喂养两个引擎：模板解释器少执行指令，native 发射器少发射字节。

#### P10.1 已落地

| 优化 | 做法 | 确定性效果 |
|---|---|---|
| 常量装载折叠（窥孔） | `MOV_IMM rX,k` + `MOV_REG rY,rX` → 常量直接写 rY；第二条变**自移动**标记，不删指令（标签是下标，删了全错位） | native 跳过自移动，省 2 条机器码 |
| 源头省略（更好） | `store_var` 里若上一条指令刚把值写进临时（`dst == v.reg` 且 opcode 属纯运算），直接把它的 dst 改指变量槽 | **IR 14 → 12**（标签自动正确，因为还没 mark） |

关键教训：第一版窥孔的存活判据写成了"扫到函数末尾看临时是否还被读"，
而 `r0` 是 scratch 会反复复用 → **pass 完全不生效**（IR 一个字节没变）。
改成"到下次定值为止"（标准 liveness cut）后才生效。
而"源头省略"比事后折叠更优：IR 真的少了两条，模板引擎同样受益。

#### P10.2 确定性指标（这次一并补上）

`bench --json` 现在输出 `code_bytes`（`translate()` 时记 `nf->code.size()`）。
**不随机器负载变化**。本机 wall clock 抖动 2–10 倍（同一程序 29ms / 72ms），
10% 级优化用时间根本测不出来；字节数是唯一可靠的"改没改好"的判据。

```
./build/jms.exe bench build/dim/arith.msrt --engine=native --iters=1 --json
{"code_bytes":883,"result":55021,...}
```

#### P10.3 剩下的编译期空间（按风险排序）

| 项 | 收益 | 风险 |
|---|---|---|
| 回边 step guard 用立即数比较（把 max_steps 编进翻译） | 1 条/17 | 低，但翻译缓存 key 要带上 max_steps |
| ~~有界循环免 guard~~ **已完成** | **4 条/17（23%）**，实测 arith 30% → **78%** | 溢出证明置入判定（`limit+step+1 <= INT64_MAX`） |
| 归纳变量（`i*3` 的乘法变增量加法） | 1–2 条 | 中：需要循环分析 + 变量可归纳性判定 |
| 常量除法在 IR 层展开为 MULHI 序列 | native 0（已有 div_magic） | **负收益**：IR 条数增加，模板更慢（模板的成本在每条 IR 的分派，不在运算周期） |

最后一项要特别说明：**把 DIV 在 IR 层展开成 magic 序列对模板是负优化**——
模板引擎每条 IR 有一次 switch 分派（约 5–10 周期），所以模板要的是**更少的 IR**，
而不是"每条 IR 更便宜"。这与 native 的优化方向相反。

### P8 ABI 插件槽：C ABI 做底座，C++ ABI 作为插件降级（2026-12-13 定案）

> 现有分层是 **`((JMS 内核) 插件层) 调试层`**。ABI 调用不兼容的根源是：
> 每一层都直接假设了"某个具体 ABI"。解法不是在 FFI 里加 if，而是在
> **插件层内部留一排 ABI 槽**，让"具体 ABI"成为可替换的填充物。

#### P8.1 槽的形状

```
((JMS 内核) 插件层[ abi_slot_0 | abi_slot_1 | ... ] 调试层)
```

每个槽是一个 `AbiPlugin`：

```cpp
struct AbiPlugin {
    const char* name;                     // "c" / "sysv" / "win64" / "cxx" ...
    int  priority;                        // 高者优先匹配
    bool (*matches)(const FfiSignature&); // 这个插件能否处理该签名
    bool (*lower)(const FfiSignature&,    // 降到 C ABI：改签名 + 改调用序
                  CAbiPlan& out);         //   返回 false = 不处理，交给下一个槽
};
```

匹配顺序：**按 priority 从高到低试**，第一个 `matches && lower` 成功的槽负责这次调用。
没有任何槽认领 → `EK_FFI` 报错，并列出"已注册的槽"，而不是静默按默认 ABI 调。

#### P8.2 底座：C ABI 兼容（必做，先做）

`libffi` 的 `ffi_cif` 本身就是 C ABI 的描述器，所以 C 槽几乎是直通：

| 需要规范化的事 | 规则 |
|---|---|
| 整型提升 | `i8/i16/i32` → `int`，`u8/u16/u32` → `unsigned int`（C 默认实参提升） |
| 小结构体按值 | ≤16 字节且字段都是标量 → 按寄存器传递；否则隐藏指针（各 ABI 不同，由槽内决定） |
| 浮点分类 | `f32`/`f64` 分别进 `ffi_type_float`/`ffi_type_double`，不混同 |
| 返回值 | 标量在 `rax/xmm0`；大结构体走 `sret` 隐藏首参 |
| 可变参 | `ffi_prep_cif_var`，且不施加默认提升之外的转换 |

这一层做完，"JMS ↔ C"就是**精确**的，不是"大概能跑"。

#### P8.3 插件：C++ ABI → C ABI

C++ ABI 有三处与 C 不兼容，插件逐个消化：

| C++ ABI 特性 | 降级后的 C ABI 形态 |
|---|---|
| **名字修饰**（Itanium `_Z3fooi` / MSVC `?foo@@YAHH@Z`） | 插件解析修饰名得到参数类型，再交给 C 槽；对外仍用修饰名 `dlsym` |
| **`this` 指针**（thiscall / 首个隐藏参数） | 变成 C 的**第一个显式参数**（`T* this`） |
| **非平凡返回值**（`std::string` 等） | 变成 `sret` 隐藏指针 + 调用方提供的 **copy/dtor 回调**（C 函数指针） |
| **引用**（`T&` / `const T&`） | 变成 `T*`，`const` 仅作编译期约束 |
| **异常** | 禁止跨边界：C++ 侧必须导出 `try/catch` 包装（`extern "C"` thunk），错误经**返回码 + thread_local 错误槽**传回 |

插件注册方式：

```jms
$Core::FFI::register_abi("cxx");                 // 启用 C++ 降级槽（默认关闭）

// 声明一次 C++ 方法调用，插件负责 this/修饰名/sret
$Core::FFI::cxx_call("_ZN3Foo3barEi", obj, 7);
```

#### P8.4 已落地部分（2026-12-13）

`jer/ffi.h` / `jer/ffi.cpp` 里现在有真正的槽表：

```cpp
struct AbiSlot {
    const char*      name;      // "cxx" / "c" / "cpack"
    int              priority;  // 高者先试
    const BridgeOps* ops;       // 字段/值转换（cxx 复用 C 的）
    bool (*accepts)(const std::string&);      // 能否认领这个符号名
    std::string (*demangle)(const std::string&);  // 降到 C 拼写
};
const AbiSlot kSlots[] = { {"cxx",30,...}, {"c",10,...}, {"cpack",5,...} };
```

| 已做 | 验证 |
|---|---|
| `cxx` 作为**已注册 ABI**（复用 C 的字段/值转换，只改符号解析） | `abi_slot` 守卫 |
| 修饰名识别（Itanium `_Z...` / MSVC `?name@@`），无需 demangler 库 | 同上 |
| **降级到 C 符号**：`_Z6addtwoll` → `addtwo`（并试最后一段，兼容 `Foo::bar` → `bar`） | 实测调用返回 42 |
| 解析失败列出**尝试过的槽**：`(ABI cxx; tried slots: cxx, c, cpack)` | `abi_slot` 守卫 |

**尚未做**（留到 P8.5）：`this` 首参、`sret` + copy/dtor 回调、引用→指针、异常→返回码。
这些需要改 libffi 的调用计划（`prepare()` 里的参数布局），风险高于符号层，单独一轮做。

#### P8.5 为什么放"插件槽"而不是"改 FFI"

- 新增 ABI（`fastcall`、`vectorcall`、未来某平台）只是**再插一个槽**，内核不动；
- 调试层可以**按槽名**开关/替换（"用 C 语义调这个 C++ 符号"用来定位 ABI 错位）；
- `lower` 失败时能列出候选槽，诊断从"段错误"变成"没有槽能处理 `std::string` 返回值"。

### P9 缓存行为：三处都做最优（2026-12-13 定案）

> "缓存行为该作最优" —— 指的是**数据布局**与**翻译缓存**，不是 CPU 频率。

#### P9.1 池块：从 `vector<unique_ptr<Block>>` 到 arena + 侧表

现状（`MemoryPool`）：

```
blocks_ : vector<unique_ptr<Block>>      // 三级间接
Block   : { vector<uint8_t> bytes; ... } // 每次 alloc 一次堆分配
一次 LOAD: 句柄解码 -> blocks_[i] -> unique_ptr -> Block -> bytes.data() -> memcpy
```

目标布局：

```
arena  : 一整块连续内存，按 8 字节对齐切分
side   : vector<Slot> { uint8_t* data; uint32_t len; uint8_t type; ... }  // 16 B
一次 LOAD: 句柄解码 -> side[i] -> data/len 一次读到 -> memcpy
```

收益：
- 从 **3 级间接**降到 **1 级**（`side[i]` 一次访存拿到 data+len+type）；
- 相邻分配在物理内存上相邻 → 顺序访问命中同一批 cache line；
- `alloc/free` 不再各自 malloc，arena 内用**空闲链表**（first-fit + 尾合并）。

这是 §9.5「稀疏访存」和 §3「每次访存过句柄层」的结构性解法。

#### P9.2 翻译缓存（`.ump`）：模块聚合

现状：`<指纹>-<revision>-<msrt hash>-<func index>.ump`，**每函数一个文件** →
一次加载要 N 次 `open`/`stat`，小模块被文件系统开销淹没。

改为：`<指纹>-<revision>-<msrt hash>.ump`（**一模块一个文件**，内含 index 段）。
收益：加载时 1 次 open，而不是函数数那么多。

#### P9.3 指令缓存布局

- `IRInst` 16 字节、`reserved[3]` 已被 origin 用掉 2 字节 → 保持 16 字节，指令流紧凑；
- native 翻译结果按"函数连续"落盘，入口跳转表前置（一次间接跳转进入函数，不线性找）；
- 热点循环体按 16 字节对齐发射（`nop` 填充），减少跨 cache line 的取指。

### P7 语法与命名空间

- range-for 按"`:` 继承的数据"统一（不再有三套脱糖）；
- `~>` 的文档从"六义"改成"跨段传参"（语义不动）；
- `$Core::` 三分收敛：GC/FS/type/err 统一走 intrinsics 表，新增子系统不改 codegen；
- `$Core::SystemMainWindow` 从编译器外置到配置。

### P6 其余

`.cls` 方法表、单个 `type` 作形参（按调用点特化）、`@edit` 改变量、函数索引稳定化、
`C=8` 预算、`IR_STORE` 双编码拆指令、`--platform` 在构建期绑定、`.msa` 前端去留、
`fail` 码命名空间。

## 2. 顺序理由

先把"**错误与回收**"做实（P1，已完成）：它不改映像、不动热路径，但让后面每一步都
更容易验证——出问题时 `err_kind` 直接说明是哪一类。

P2 动映像，是后面所有类型相关工作（P3 的数组元素、P6 的方法表）的前提。
P4 依赖 P2（句柄要能区分种类才谈得上所有权）。P5/P6 是表面与工具链，最后做。


#### P10.4 有界循环免 guard（已落地）

`while (i < N) { ...; i = i + k }` 满足下列**全部**条件时，回边不发射 step guard：

1. 条件形如 `i < N` / `i <= N`，`N` 是字面量，`i` 是变量；
2. `i` 的初值是**字面量**（`int i = 0`，由 `const_int_` 追踪；任何赋值都清除该事实）；
3. body 里对 `i` 的写**恰好一次**，且形式是 `i = i + k`（`k > 0` 字面量）；
4. body 里没有 `break` / `continue` / `return`；
5. `i` 没有被**传给任何调用**（读是允许的——第一版把"读"也当成逃逸，证明从未触发）；
6. 不溢出：`N + k + 1 <= INT64_MAX`。

第 5、6 条是必须的：`i` 溢出成负数后 `i < N` 仍成立，会变成**真死循环**；
而 `i` 传进函数可能被别名改写，迭代次数就不再由我们掌握。

守卫 `bounded-loop proof` 同时验证三点：**无增量的循环必须仍被步数上限拦住**、
**有界循环必须标记**、**含 break 的循环不能被标记**。

实测（干净轮 load≈1.0x）：arith **30% → 78%**。收益远超"4 条指令"的算术预期，
因为 `inc dword [r13+20] / mov / cmp mem` 这条链每次迭代都在同一个地址上做读改写，
store-forwarding 的延迟把流水线卡住了。
