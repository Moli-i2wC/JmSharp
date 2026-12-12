# JmSharp 用法（v0.1.0 预发布）

> 这份文档面向使用者：怎么编译、怎么跑、语法怎么写、库在哪、哪些坑。
> 内部设计见 `docs/DESIGN.md`，规划见 `docs/ROADMAP.md`。

---

## 1. 拿到可执行文件

`res/jms.exe` 是 Windows x64 的静态版本（免安装、无依赖）。
Linux / macOS 需要自己构建，见第 8 节。

---

## 2. 三步跑起来

```bash
jms build hello.jms hello.msrt     # 编译
jms run   hello.msrt               # 运行
```

`hello.jms`：

```jms
int main() {
    println("hello");
    return 0;
}
```

输出里 `result = 0` 就是 `main` 的返回值。

---

## 3. 命令参考

| 命令 | 作用 |
|---|---|
| `jms build <in.jms> <out.msrt>` | 编译源码 |
| `jms run <file.msrt>` | 运行映像 |
| `jms run <file.msrt> --trace` | 逐指令跟踪 |
| `jms run <file.msrt> --engine=native` | 强制 native 后端 |
| `jms run <file.msrt> --engine=template` | 强制解释器 |
| `jms dump <file.msrt>` | 反汇编 / 看函数表 |
| `jms native <file.msrt>` | 看机器码段与哈希 |
| `jms bench <file.msrt> --iters=N` | 进程内计时 |
| `jms stress <file.msrt> --threads=N` | 多线程并发引擎 |
| `jms selftest` | 内置冒烟测试 |

**双引擎**：`native`（发射机器码）与 `template`（解释 IR）必须给出相同结果。
调试时交替跑，能立刻区分"编译器错"还是"运行时错"。

---

## 4. 语法速查

### 4.1 入口

```jms
int main() { return 0; }                  // 最简，和 C 一样
```

带状态或多入口时用重型形式：

```jms
@entry
class App {
    int calls;
    @main
    int main() { calls = calls + 1; return calls; }
}
```

> 最简形式**不支持多入口**；多入口必须用 `@entry` + `@main(priority=N)`。

### 4.2 类型

| 类型 | 说明 |
|---|---|
| `int` | 64 位整数 |
| `bool` | 布尔（**不能**隐式转 int） |
| `f32` / `f64` | 单 / 双精度 |
| `full` | Q64.64 定点 |
| `str` | 字符串（UTF-8 字节，**≠ mpit**） |
| `mpit` | 池块句柄（int64 槽数组） |

### 4.3 字符串

`str` 与 `mpit` 是**两种句柄**（2026-12-12）：句柄带类型标签，混用在运行期报
`err_kind == type`。

```jms
str a = `反引号支持 ${x} 插值`;
str b = "双引号是纯文本";
int n = len(a);            // 字节数（len 只收 str）
int ch = a[0];             // 第 0 个字节，0..255（s[i] 逐字节读）
bool eq = (a == b);        // 内容比较（str_cmp），不需要 @logic 库
// L"..." / u"..." 前缀已取消：写它会报词法错误
```

`mpit` 是 **8 字节槽数组**：`p[i]` 读写第 i 个 8 字节槽，`alen(p)` 取槽数。
`len(p)` 是错的（`len` 只收 `str`，`alen` 只收 `mpit`）。

### 4.4 数组

```jms
int a[3] = {1, 2, 3};
int b[2];              // 自动清零
int c[4] = {};         // 全零
int d[5] = {7};        // 其余补 0
// 注意：int[3] a 是错的，长度写在名字后面
```

### 4.5 控制流

```jms
if (x > 0) { ... } else if (x == 0) { ... } else { ... }

for (int i = 0; i < 10; i = i + 1) { ... }
while (cond) { ... }

for (auto x : container) { ... }       // 见 4.8
```

### 4.6 类

```jms
class Point {
    int x;
    int y;

    int sum() { return x + y; }        // 方法内直接用字段
}

Point p = new Point(3, 4);             // 按字段声明顺序传参
```

### 4.7 运算符绑定：`@logic`

```jms
class Pair { int a; int b; }

@logic
bool same(Pair x, Pair y) {
    return x.a == y.a && x.b == y.b;
} ~> ["==", {}, <Pair>];               // 两个逗号；~> 在函数体之后

if (p == q) { ... }
```

**函数运算符**（名字不是符号的）住在 `logic` 命名空间：

```jms
@logic
It begin(C c) { ... } ~> ["begin", {}, <C>];

logic::begin(c);                       // 显式
using namespace logic;
begin(c);                              // 展开后
```

### 4.8 容器协议：`for (auto x : c)`

容器提供 `begin` / `end`，迭代器提供 `!=` / `++` / `*`：

```jms
class It { int pos; }

@logic It   begin(C c) { return new It(0); }      ~> ["begin", {}, <C>];
@logic It   end(C c)   { return new It(c.n); }    ~> ["end", {}, <C>];
@logic bool diff(It a, It b) { return a.pos != b.pos; } ~> ["!=", {}, <It>];
@logic It   step(It it) { it.pos = it.pos + 1; return it; } ~> ["++", {}, <It>];
@logic int  at(It it) { ... }                     ~> ["*", {}, <It>];
```

> `!=` 绑定必须返回**不等**。写反了循环一次都不进——这是最常见的坑。

### 4.9 lambda 与闭包

```jms
// 立即调用
int a = [](int x) { return x * 2; }(5);            // 10

// 捕获 + 立即调用
int base = 10;
int b = [base](int x) { return x + base; }(5);     // 15

// 逃逸：存进变量再调用
mpit f = [base](int x) { return x + base; };
f(5);                                              // 15
```

**捕获是创建时求值**：

```jms
int base = 100;
mpit f = [base](int x) { return x + base; };
f(5);        // 105
base = 0;
f(5);        // 仍是 105
```

同一个源码位置的 lambda 只生成**一份代码**，实例之间靠传入的环境块区分。

### 4.10 泛型：`@template`

```jms
@template
class box {
    T pick(T a, T b) { return a + b; }
    T twice(T a) { T t = a + a; return t; }
} ~> [typename T];

pick(3, 4);          // 生成 pick$int
twice(2.25);         // 生成 twice$f64
```

多参数：

```jms
@template
class pair2 { T first(U a, T b) { return a; } } ~> [typename T, typename U];
```

**限制（重要）**：

| 限制 | 说明 |
|---|---|
| 只能是**类模板** | 独立泛型函数（`@template T max(T a, T b)`）不支持 |
| **不支持字段** | 模板类只有方法；容器状态要由调用方用 `mpit` + 计数维护 |
| 只从**参数类型**推断 | 类型只出现在返回位置时无法推断（`get(a, 1)` 这种） |

现阶段的泛型容器写法（状态外置）：

```jms
@template
class VecOps {
    int push(mpit d, int n, T v) { d[n] = v; return n + 1; }
} ~> [typename T];

mpit buf = alloc(8);
int n = 0;
n = push(buf, n, 10);        // 推断出 T=int
```

### 4.11 热替换

```jms
@root::change
class Greeter {
    slot:
    str name;
    @main
    int result() { return run_change(); }
};

@change int polite(str n) { return 1; } ~> [Greeter, {n: name}, "polite"];

$load(Greeter, "polite");
int v = Greeter(`bob`);        // 1
```

> `$unload` 回落的是**默认实现**（有 `@Lchange` 就回它，否则 `$none`），
> 不是"上一次 `$load` 的那个"。来回切要用两次 `$load`。

---

## 5. 库

| 库 | 内容 | 用法 |
|---|---|---|
| `lib/mstring.msh` | 字符串 `+ < > ==` 绑定 | `$include <mstring.msh>` |
| `lib/map.msh` | `str -> int` 映射 | `$include <map.msh>` + `make_map()` |
| `lib/list.msh` | `int` 动态数组（固定 16） | `$include <list.msh>` + `make_list()` |
| `lib/vec.msh` | **泛型** `Vec<T>`（容量运行期给，满了翻倍） | `$include <vec.msh>` + `make_vec(cap)` |

```jms
$include <map.msh>
MapStrInt m = make_map();
m.put(`a`, 1);
for (auto e : m) { println(e.k); }
```

```jms
$include <list.msh>
List l = make_list();
l.push(3);
for (auto x : l) { sum = sum + x; }
```

两个库都是**纯库代码**，没有任何编译器特例——它们只依赖容器协议。

---

## 6. 内存

RAM 像 C++：**分配即定址，不搬移、不压缩**。`$Core::GC` 不是回收器，
它只做一件事——把长期滞留且不常用的数据**降级到闪存**，访问时透明载回。

```jms
mpit b = alloc(4);        // 4 个元素，每个 8 字节（RAM）
b[0] = 7;
alen(b);                  // 4

$Core::GC::track(b);              // 纳入冷热统计
int ok = $Core::GC::demote(b);    // 1：内容进闪存，RAM 缓冲释放
int v = b[0];                     // 7：访问自动载回，句柄一直有效
$Core::GC::flash_blocks();        // 0（已经载回）
```

| 操作 | 作用 |
|---|---|
| `track / untrack` | 纳入 / 退出冷热统计（不回收） |
| `pin / unpin` | 禁止降级（交 FFI、DMA 前必须） |
| `demote(x)` | 手工降级；`nofrag`、`pinned` 会被拒绝 |
| `collect()` | 跑一轮：tracked + 未 pin + frag + 冷度 ≥ 60 的块降级 |
| `ram_blocks / flash_blocks` | 两种状态的块数 |
| `demotions / loads` | 降级 / 载入次数 |

冷度是**指数衰减**：`100·(1−e^(−闲置/τ)) / (1+ln(1+访问次数))`，τ 默认 1 小时。

### 6.1 分配形态：`new ... ~> [frag|nofrag]`

```jms
class Box { int a; int b; }

Box p = new Box(3, 4);               // 缺省：frag（可碎片、可降级）
Box q = new Box(5, 6) ~> [nofrag];   // 连续、不降级
```

| 形态 | 含义 | 可降级 |
|---|---|---|
| `frag`（默认） | 允许从碎片空间切出，块可不连续 | ✅ |
| `nofrag` | 要求单块连续（FFI 缓冲、DMA、自引用） | ❌ |

**创建一律在 RAM**：闪存对象由磁盘系统载入，不经过 `new`。

- 没有裸指针，只有 `mpit` 句柄；
- 句柄失效时访问抛 `JmsError`，不是未定义行为；
- `alloc(n)` 的 `n` 可以是变量（运行期长度）；元素必须是 8 字节整数/句柄，
  浮点元素（`f64`）暂不支持（`data[i] = v` 走整数 STORE）；
- `leaks()` 与真实闪存设备尚未实现，`flash_` 目前是进程内模拟存储。

---

## 6.2 错误：`try / catch / again / break`

```jms
try {
    risky();
} catch (e) {              // e：错误码（int）
    if (e == 5) { again; } // 回到 try 开头重试
    break;                 // 放弃，继续 try 之后
}
```

| 关键字 / 函数 | 含义 |
|---|---|
| `fail(code)` | 抛出程序员自定义错误码 |
| `again` | 重跑 try 块；**回滚本次 try 内分配的内存**（写入不回滚） |
| `break` | 离开 try；**不回滚**（保留现场） |
| 走到底 | 等价 `break` |

- 运行期错误（越界、句柄失效）错误码为 **1**，可捕获；
- 被调函数里的错误会**跨越帧**，落到调用者的 catch；
- 不可捕获：**只有步数超限**——继续执行已无意义；
- 系统错误码统一 `-1`（池耗尽也在内，可在 `catch` 里 `free` 后重试），
  细节用 `err_kind(e)` 查，和 `$Core::err::<name>()` 比较；
- 用户 `fail(code)` 用自己的正数码（1..0x0FFF），catch 里 `e > 0` 即"自己的失败"；
- `again` 没有语言级次数上限，死循环最终由步数预算终止。

## 6.3 文件：`$Core::FS`

```jms
$Core::FS::kind();                  // 1 真实磁盘 / 2 虚拟（无驱动）
$Core::FS::write(`a.txt`, `hi`);    // 1 成功
str t = $Core::FS::read(`a.txt`);   // 缺失 -> 空串
$Core::FS::exists(`a.txt`);
$Core::FS::remove(`a.txt`);
```

有真实磁盘时用 `std::filesystem`；探针失败（虚拟磁盘、无驱动、无写权限）时
**自动降级为进程内存储**，此时数据不持久化。`JMS_FS=virtual` 可强制走降级路径。

## 6.4 模板容器

```jms
@template
class Vec {
    mpit data;
    int n;
    int push(T v) { data[n] = v; n = n + 1; return n; }
} ~> [typename T];

Vec v = new Vec(d, 0);
v.push(10);        // -> Vec$push$int
```

字段必须是**具体类型**（`T` 字段尚不支持）；签名里不含 `T` 的方法只生成一个实例。
泛型容器用**显式元素类型**迭代（脱糖成 `size()` / `get()` 索引循环）：

```jms
for (int x : v) { sum = sum + x; }     // v 需要 size() 与 get(int)
```
`T` 只出现在返回位置时（`T get(int i)`），由**变量声明的类型**反推：

```jms
int x = v.get(0);   // T = int
```

## 6.5 对象系统：`type` 与 cit

```jms
class Point { int x; int y; }

type t = Point;                    // 描述句柄（可以装类，也可以装 int 这类内建类型）
Point p = new t(3, 4);             // 等价于 new Point(3, 4)

$Core::type::name(t);               // "Point"
$Core::type::kind(t);               // 1 类 / 2 内建类型
$Core::type::size(t);               // 字节数（每字段 8）
$Core::type::fields(t);             // 字段个数
$Core::type::field_name(t, 0);      // "x"（索引必须是常量）
$Core::type::field_type(t, 0);      // "int"
```

`type` **不需要实例化**（不像 `@template`），但也不能参与运算：只能用于 `new` 和查信息。

### 6.5.1 类型列表 `type[]`

```jms
type[] kinds = {Point, Box};        // 编译期名字表，不占内存
Point p = new kinds[0](3, 4);       // 下标必须是常量
str   n = $Core::type::name(kinds[1]);

int sum(type[] kinds, int k) {      // 形参：按调用点的清单特化
    Point q = new kinds[0](k, k);
    return q.x;
}
```

| 规则 | 说明 |
|---|---|
| 元素 | 类型名，不是表达式 |
| 下标 | **必须是常量**（没有运行时描述表） |
| 形参 | 调用点必须传类型列表变量，函数被特化成 `f$tl$Point_Box` |
| 存储 | **没有**：不进栈、不进堆、不进映像 |

详见 `docs/CIT.md` §4.2。

## 6.5.2 释放与错误分类

```jms
mpit a = alloc(4);
a[0] = 7;
free(a);                       // 语言层唯一的释放手段（内存 v2：回收靠调用者）

try { int x = b[99]; }
catch (e) {
    // 系统错误恒为 -1；用 err_kind 分出是哪一类
    if (e == -1 && err_kind(e) == $Core::err::range()) { /* 越界 */ }
    if (e > 0) { /* 自己 fail(code) 的码 */ }
    break;
}
```

| 项 | 说明 |
|---|---|
| `free(h)` | 释放池块；重复释放/坏句柄 → `err_kind == handle` |
| 系统错误码 | 统一 `-1`（**包括池耗尽**，可在 catch 里 free 后重试） |
| `err_kind(e)` | 返回类别常量；用户码（正数）返回 `none` |
| `$Core::err::<name>()` | `none/range/handle/arith/pool/step/type/string/ffi/change/io/internal` |
| 不可捕获 | **只有步数超限**——继续执行已无意义 |

## 6.6 特性开关：`--features` / `--no-X`

高级子系统可以**在构建时关掉**：用到就报编译错误，运行时里那段代码也不生成。

```bash
jms build a.jms a.msrt --no-gc --no-try      # 关掉 GC 与异常
jms build a.jms a.msrt --features=none       # 全关（最小运行时）
jms build a.jms a.msrt --features=fs,ffi     # 只留这两个
```

| 特性 | 关掉后消失 |
|---|---|
| `gc` | `$Core::GC::*`、降级/载入 |
| `try` | `try / catch / again / break` |
| `cit` | `type`、`type[]`、`new t(...)`、`$Core::type::*` |
| `gen` | `@template` |
| `fs` | `$Core::FS::*` |
| `ffi` | `#extern` / FFI |

映像只记录**真正用到**的特性，`jms dump` 能看到：

```
  features=cit  host=gc,try,cit,gen,fs,ffi
```

运行时也能裁剪（`-DJMS_NO_GC` 等），缺特性时**加载即拒绝**并指名：

```
error: image requires feature(s) this runtime was built without: gc
```

详见 `docs/FEATURES.md`。

## 6.7 输出：bundle 与 `.irp`

默认输出是**文件夹**（一个 IR 文件 + 每个类一份布局文件）：

```
main/
  main.ir               IR（指令与静态偏移）
  classes/Point.cls     Point 的完整布局（字段、偏移、填充、CRC）
```

```bash
jms -build a.jms main        # 输出 ./main/（输出路径必填）
jms -run   main              # 从文件夹运行
jms -pack  main main.irp     # 压缩（两个路径都给：给构建系统用）
jms -run   main.irp          # 直接从压缩包运行（内存解包，不落地）
jms -build a.jms a.msrt      # 仍然可以只输出一个文件
```

`-build` 与 `-pack` 的路径都必填（面向构建系统，不猜默认位置）；
`-run` 的输入必填，其余是可选开关。`jms build/run/...` 是等价别名。
详见 `docs/BUNDLE.md`。

## 7. 已知限制

| 限制 | 影响 |
|---|---|
| 无调试器、无 LSP | 只能靠 `dump` / `--trace` / 编译报错 |
| 单线程执行 | 没有并发原语（`stress` 是给多实例用的） |
| `T` 类型字段 | 容器状态必须是具体类型 |
| `for (auto x : 泛型容器)` | 要写显式元素类型 |
| 泛型返回位 `T` | 声明/赋值/`return` 能反推，**作为实参**时不行 |
| 浮点元素容器 | 元素写入走整数 STORE |
| 闪存是进程内模拟 | 真实设备由磁盘系统负责，未接 |
| `try(wundo)` | 只有分配回滚，写入不回滚 |
| bundle 不带依赖 | 多模块 bundle 未做 |

---

## 8. 从源码构建

**Windows（MSVC）**：

```bash
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

**Windows（MinGW）**：`./build.sh`（并行，约 2 分钟）

**Linux**：

```bash
sudo apt-get install libffi-dev pkg-config
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

**macOS**：

```bash
brew install libffi pkg-config
export PKG_CONFIG_PATH=$(brew --prefix libffi)/lib/pkgconfig
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

---

## 9. 自检

```bash
cd res
run.bat            # Windows：27 组示例逐条比对
```

或从仓库根：

```bash
python tests/run_tests.py --bin build/jms.exe
```

---

## 10. 目录

```
jdk/      编译器（lexer / parser / codegen / assembler）
jer/      运行时（runtime / ffi / native）
common/   IR 与映像格式
cli/      命令行
lib/      .msh 库
examples/ 82 个示例（每个带 EXPECT 断言）
tests/    回归、防护、变异、远程
docs/     设计、规划、对比、入门
res/      发布自检包（本文件所在处）
```
