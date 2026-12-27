# P1 环境系统补全（入口环境列表 / 启动期环境对象 / 闭包环境对象）

- 级别：P1（语言与运行期完整性）
- 状态：done（三项已实现并接入全量回归；验收见文末）
- 关联：`docs/JMS_SYNTAX_AUDIT.html`（设计 08/09/11）、`docs/CLOSURE.md` §7.3/§10、
  `jdk/jms_lang.h::JEnv`、`jdk/parser.cpp::parse_env`、`jdk/codegen.cpp::emit_print`

## 目标

把分散在入口环境列表、`sp_logic` 环境属性与闭包 `__env` 中的环境语义统一为一套
**可校验、可实例化、可访问、可回收**的运行环境系统。

## 动机

1. `JEnv` 目前只有 `allow_io` 真正生效；`encoding` 与 `converter` 仅解析并打印在
   `env=[...]`，声明了却不做任何事，属于「看起来有、实际没有」的半实现。
2. `JSpLogic::Owner::Env`（含 `@entry class` 的「JmS标准Main入口逻辑」）目前只写入
   `m.sp_logics` 元数据，启动期没有真正的环境对象实例化与整合。
3. 闭包 `__env` 池块（`[0]=函数索引, [1..n]=捕获`）已按 `CLOSURE.md §10` 落地，
   但池块未纳入 GC 视野，逃逸闭包会泄漏；嵌套闭包（捕获本身是闭包）尚未验证。

## 范围与已确认决策

### A. 入口环境列表 `} ~> [allow_io, encoding, converter];`

| 项 | 决策 |
|---|---|
| `allow_io` | 编译期门禁扩展覆盖全部 I/O 路径（`print`/`println`/`cout`/`cin`/`IR_READ`），并在运行期环境对象中记录 |
| `encoding` | 表示**运行时需要 UTF-8 支持**，且入口包含的所有内容都按 UTF-8 输出；只接受 `"UTF-8"`，其它值编译报错；映像标注 UTF-8 需求，运行期为输出统一 UTF-8 字节并校验宿主能力 |
| `converter` | **创建运行环境的逻辑**：写模块内函数名（无参，返回 `valt` 环境对象）；启动期调用它创建/整合运行环境；写 `null` 或缺省时使用内建标准环境；函数不存在或签名不符编译报错 |
| 默认值 | `~> [null]` 等价 `[true, "UTF-8", null]` |

### B. `JSpLogic::Owner::Env` 与启动期环境整合

- 启动期按环境列表与 `Owner::Env` 的 `sp_logic` 属性实例化一个运行环境对象（`valt`）：
  记录 `allow_io`、`encoding`、converter 产出的环境内容及平台事实。
- 可编译期折叠的环境逻辑（如「JmS标准Main入口逻辑」）仍优化为直接 CALL / 常量，
  不引入额外运行期开销。
- 暴露 `$Core::env::*` 内建供 JMS 源码读取/访问启动期环境（具体 API 见下方「待确认」）。

### C. 闭包环境对象

- `__env` 池块采用 `HT_ENV` 类型并纳入 GC 视野，逃逸闭包不再泄漏；
- 验证并支持「捕获本身是闭包」（嵌套闭包）；
- IIFE 与逃逸闭包统一走 `__env` 环境对象路径；同步 `docs/CLOSURE.md` 状态表。

## 验收标准

1. `~> [false, "UTF-8", null]` 下 `print`/`cout`/`cin` 全部在编译期被拒绝并给出
   明确诊断；`allow_io=true` 时行为不变。
2. `~> [true, "GBK", null]` 等不支持编码报明确编译错误；UTF-8 输出字节正确，
   映像 `dump` 可见 UTF-8 环境需求；运行期能力不满足时拒绝加载并给出诊断。
3. 指定 `converter` 函数名时，启动期先调用它创建环境对象；`$Core::env::*` 能读到
   其结果；函数缺失/签名错误报编译错误；`null` 时使用内建标准环境。
4. `Owner::Env` 环境对象在启动期实例化，且「JmS标准Main入口逻辑」仍编译期优化掉，
   基准路径不回退（`steps=0` / code_hash 不变）。
5. 逃逸闭包 `__env` 块在分配时纳入 GC 视野（`HT_ENV` + `pool_.track()`，
   冷块可 `$Core::GC::collect()` 降级，本运行时的 GC 为冷降级而非内存回收），
   嵌套闭包结果正确，`examples/lang_closure*.jms` 与新增守卫全通过。
6. `python tests/run_tests.py` 全绿（95 examples + 既有 guards 不减，新增环境系统守卫），
   基准 `--check --soft` 无回退；文档与 `docs/JMS_SYNTAX_AUDIT.html` 同步。

## 已确认并落地

- `$Core::env::*`：`allow_io() -> bool`、`encoding() -> str`、
  `get(str key) -> int`、`set(str key, int val) -> void`、`has(str key) -> bool`；
  环境对象由 converter 返回的 `valt` 承载，键为 UTF-8 字符串，值为 int64 槽。
- 新增 `IR_ENV = 0xC5`（imm 选择 INIT/ALLOW_IO/ENCODING/GET/SET/HAS/ADOPT）与
  头部标志 `FLAG_ENV_UTF8 = 0x40000`；普通程序不发射 ENV_INIT，code_hash 与
  native 零步路径不变。

## 验收结果

- `python tests/run_tests.py`：`95 examples + 162 guards passed`（新增 10 项
  `run_env_system_guards`，总守卫 152 → 162）；基准 `--check --soft` 无回退。
- 覆盖：UTF-8 标志与中文输出、不支持编码硬报错、print/cin I/O 门禁、converter
  创建环境对象与 `$Core::env::*` 读写、缺失 converter 报错、嵌套闭包与
  `HT_ENV` GC 追踪。

## 实施顺序

1. 写计划条目（本文件）并更新 `plan_list/README.md`；
2. JEnv 校验与 UTF-8 输出门禁、I/O 门禁扩展；
3. converter 启动调用与环境对象实例化、`$Core::env::*` 内建；
4. 闭包 `HT_ENV` + GC 追踪、嵌套闭包验证；
5. 新增回归守卫、文档同步、全量回归与基准校验、提交推送。
