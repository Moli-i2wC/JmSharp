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

### P4 try/again

- 块记录分配者帧号；`again` 只释放"本 try 帧链上分配且未被带出"的块；
- 新句柄逃出 try 是编译错误；
- `again(wundo)` 开写日志（每条字段写记旧值），`again;` 不记；
- again 次数上限（默认 255），超限走 `break` 语义并回 `EK_STEP`。

### P5 语法与命名空间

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
