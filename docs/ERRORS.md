# 诊断错误码目录（实现侧）

> 对应实现：`jdk/diag.h`（权威定义）+ `jdk/lexer.cpp` / `jdk/parser.cpp` /
> `jdk/codegen.cpp`（抛出点）。本文件与 `jdk/diag.h` 的一致性由
> `tests/run_tests.py` 的 `diagnostics catalogue` 检查保证——两边任一方向
> 多一个或少一个码都会失败。

## 输出格式

```
<file>:<line>:<col>: error[E0103]: duplicate variable 'x' in this scope
  int x = 1; int x = 2; return x;
                    ^
```

- `file` 是传给 `compile_jms()` 的路径（CLI 传真实源文件路径，测试里是
  `<source>`）。
- `line` / `col` 从 1 开始；表达式与语句级诊断用**节点自身的起始列**，
  函数级事实（重复函数、缺 `main`、`#extern` 签名）回落到第 1 列。
- 片段取该行源码，制表符按 4 列展开后 `^` 对齐；`\r` 结尾的 CRLF 源不会
  把回车打进输出。
- 运行时/加载器错误不带错误码，CLI 仍加 `error: ` 前缀；前端诊断已自带
  `error[...]`，不再重复加。

## 码表

| 码 | 常量 | 含义 | 典型触发 |
|---|---|---|---|
| `E0001` | `ec::kLex` | 词法层：字面量/记号非法 | 未闭合字符串、未闭合块注释、`0xZZ`、超 64 位整数 |
| `E0002` | `ec::kSyntax` | 语法层：记号序列不合法 | 缺 `;`、缺 `)`、缺 `{`、`else` 后接非 `{`/`if` |
| `E0101` | `ec::kDecl` | 声明冲突或形状非法 | 重复函数名、超过 8 个参数、`#extern` 与函数同名 |
| `E0102` | `ec::kEntry` | 入口点问题 | 没有 `main`、`main` 带参数或返回非 `int` |
| `E0103` | `ec::kScope` | 同一作用域重复声明 | `int x = 1; int x = 2;` |
| `E0104` | `ec::kUndecl` | 名字不在可见作用域 | 用了块内变量、拼错变量名 |
| `E0201` | `ec::kType` | 类型不匹配 | `bool b = 1;`、`if (1)`、`float x = 1.5full;`、`int a = alloc(2)`（`valt` 不是 `int`）、`p + 1`（`valt` 与 `int` 不能混用） |
| `E0202` | `ec::kOper` | 运算符不适用 | `1.5 << 2`、对浮点用 `%`、`valt + valt` / `p < q`（地址只有 `==`/`!=`） |
| `E0301` | `ec::kCall` | 未知函数 | 调用未声明的函数名 |
| `E0302` | `ec::kArgs` | 参数个数不符 | `f(1, 2)` 而 `f` 只收 1 个 |
| `E0303` | `ec::kBudget` | `C = 8` 公共寄存器预算耗尽 | 深层嵌套表达式、`full` 值无处安放、参数寄存器不够 |
| `E0401` | `ec::kReturn` | 返回规则 | `void` 函数 `return 1;`、非 `void` 函数所有路径都不返回 |
| `E0402` | `ec::kControl` | 循环外跳转 | 循环外 `break` / `continue` |
| `E0501` | `ec::kDir` | `#` 指令与 FFI 声明 | 未知指令、`#ffi` 未声明、ABI 未 `#useFFI`、`#callback` 目标不存在 |
| `E0502` | `ec::kDispatch` | `@root` / `@change` 分派 | `@change` 没有 `@root`、`tag(seq)` 越界 |
| `E0601` | `ec::kConvert` | 显式数值转换 | `to_f64(true)`、对 `void` 值转换 |
| `E0602` | `ec::kBuiltin` | 内建函数参数 | `alloc(0)`、`alloc` 传非常量 |
| `E0700` | `ec::kFeature` | 特性在本构建中被关闭 | `--no-gc` 下调用 `$Core::GC`、`--no-try` 下写 `try`、`--no-cit` 下写 `type` |
| `E0701` | `ec::kInternal` | 内部不变量 | 未展开的插值、未知 AST 种类、未解析标签 |

## 加码规则

1. 先在此表登记（码 + 常量 + 含义 + 典型触发），再加到 `jdk/diag.h`；
2. 码段不复用：`E00xx` 词法/语法、`E01xx` 声明与作用域、`E02xx` 类型与
   运算符、`E03xx` 调用与预算、`E04xx` 控制流、`E05xx` 指令与分派、
   `E06xx` 内建、`E07xx` 内部；
3. 每个码至少有一个抛出点，否则 `diagnostics catalogue` 检查会报"未使用"；
4. 不许把已有码改义——诊断是脚本可见接口（护栏按子串匹配）。
