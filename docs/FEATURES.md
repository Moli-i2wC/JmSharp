# 特性开关（Feature gates）

> JMS 的核心主张之一是「**高级功能可以通过定义关闭**」。
> 这份文档说明它具体怎么关、关掉之后发生什么、以及哪些东西**不**受它约束。

## 1. 为什么要有开关

一门语言把 GC、异常、模板、FFI 全塞进运行时，代价是所有程序都要付这笔钱：
更大的运行时、更多的分支、更难审计的行为。JMS 的立场是：

> 你不用的子系统，不应该出现在你的程序里，也不应该出现在你的运行时里。

所以开关分两层：

| 层 | 手段 | 生效时机 |
|---|---|---|
| **编译器** | `jms build ... --no-gc` | 编译期：用到了就报错 |
| **运行时** | `g++ -DJMS_NO_GC` | 构建期：那段代码根本不存在 |

两层是**独立**的：你可以编一个带 GC 的编译器，却只部署一个不带 GC 的运行时。
两者通过映像里的**需求位**（feature table）对上账。

## 2. 特性表

| 名字 | 位 | 关掉之后消失的东西 |
|---|---|---|
| `gc` | 0 | `$Core::GC::*`、降级/载入、`IR_GC` 指令 |
| `try` | 1 | `try / catch / again / break`、`IR_TRY_*`、`IR_RAISE` |
| `cit` | 2 | `type` 描述、`type[]`、`new t(...)`、`$Core::type::*` |
| `gen` | 3 | `@templete` 与单态化 |
| `fs` | 4 | `$Core::FS::*`、`IR_FS` |
| `ffi` | 5 | `#extern` 与 FFI 声明 |

## 3. 编译器：`--features` / `--no-X`

```bash
jms build a.jms a.msrt                     # 默认：全开
jms build a.jms a.msrt --no-gc --no-try    # 关两个
jms build a.jms a.msrt --features=none     # 全关
jms build a.jms a.msrt --features=fs,ffi   # 只要这两个
jms build a.jms a.msrt --features=all,-cit # 全开再去掉 cit
```

| 写法 | 含义 |
|---|---|
| `--features=all` | 全开（默认） |
| `--features=none` | 全关 |
| `--features=gc,fs` | **只**开这两个 |
| `--features=all,-gen` | 先全开，再减去 |
| `--features=+gc` | 在已有集合上加 |
| `--no-gc` | 等价于 `--features=all,-gc`（单独使用也有效） |

未知名字是**错误**，不是静默忽略：`--no-fss` 不会悄悄把 `fs` 留着。

### 用到了关掉的功能

```
a.jms:4:11: error[E0700]: $Core::GC needs the 'gc' feature, which is
          is disabled in this build
```

这是**编译期**错误，不是运行期惊喜。理由很简单：一个调用在源码里写下了，
就应该在编译时知道它有没有对应的运行时。

## 4. 运行时：`-DJMS_NO_*`

```bash
g++ -DJMS_NO_GC -DJMS_NO_FS ... jer/runtime.cpp
```

被关掉的子系统在解释器里是 `#ifndef` 包住的，**连分支都不生成**。
`host_features()` 由这些宏算出，映像加载时用来对账。

## 5. 映像里记录的是「需要」，不是「可用」

编译时全开、但程序一个 GC 都没用 → 映像的 feature 位是 **0**：

```
$ jms dump build/x.msrt
  features=-  host=gc,try,cit,gen,fs,ffi
```

只有真正用到的子系统才写进去。这样「最小运行时」不会被一个从没用过 GC 的程序挡住。

反过来，映像要求了宿主没有的特性，**加载时报名字**：

```
error: image requires feature(s) this runtime was built without: gc
       (image needs: gc,fs, host has: try,cit,gen,fs,ffi)
```

这比「跑到第 4000 步遇到未知 opcode」强得多：错误发生在**能修的时候**。

## 6. 不受开关约束的东西

| 项 | 为什么不门禁 |
|---|---|
| `alloc` / `valt` / `str` | 它们是语言的底座，不是「高级功能」 |
| `$include` | 纯文本拼合，编译期就结束了 |
| `@edit` / `@add` 钩子 | 它们的条件 `$ifdef(___windows___)` 是**运行期**判断，与编译期开关是两件事 |
| 变更分派（`@root`/`@change`） | 现阶段是 ABI 的一部分，拆开会让映像格式分叉 |

## 7. `#`（编译期）与 `$`（运行期）的区别

设计 09 已把两种时机彻底拆开，前缀不再双标：

| | 编译期 `#` 指令 / 开关 | 运行期 `$ifdef` / `$if` |
|---|---|---|
| 写法 | `#useFFI` `#ffi` `#extern` `#field` `#struct` `#callback`；`--features=` | `~> [目标, $ifdef(___windows___) && $if(___windows___ >= 7)]` |
| 求值时机 | lex 之前 / 编译时 | 程序启动前（钩子条件，JER 判定） |
| 关掉后 | 代码路径**不存在** | 钩子不应用，代码仍在映像里 |
| 典型用途 | 声明 ABI、裁剪运行时 | 平台适配 |

`~>` 列表里仍写旧 `#ifdef` / `#if` 会直接编译报错并提示改用 `$ifdef` / `$if`。

一句话：**`#` 与特性开关裁剪「语言能力」，`$ifdef` 选择「哪份实现」**。

## 8. 当前边界（诚实清单）

- `cit` / `gen` 的开关只作用于**前端**：它们不产生指令，所以运行时侧没有对应代码可裁。
- `ffi` 关掉只拦住前端声明；`jer/ffi.cpp` 仍然会被链接（桥接层还没做成可选目标文件）。
- `try` 关掉后，`JmsError` 的直接终止路径仍在——那是运行时错误处理，不是语言级异常。
- 特性位不进头部的 `flags` 之外的任何结构，旧映像（无此表）仍然可加载。
