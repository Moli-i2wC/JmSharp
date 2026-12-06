# 第 0 章：十分钟跑起来

> **目标**　十分钟内写出并运行第一个程序。**不要求理解任何注解**——本章出现的所有写法都可以照抄。
>
> **前置**　有一个 `jms` 可执行文件（`res/jms.exe` 是免安装的静态版本）。

---

## 0.1 第一个程序：和 C 一样

新建 `hello.jms`：

```jms
int main() {
    return 7;
}
```

**没有注解，没有类，和你写 C 时一模一样。** 这是 JmSharp 最短的入口。

编译并运行：

```bash
jms build hello.jms hello.msrt
jms run   hello.msrt
```

输出：

```
result = 7
steps = 0
```

`result` 就是 `main` 的返回值。**到这里你已经能跑程序了。**

> **一个限制**：用这种最简入口（顶层 `int main()`）时，**无法使用多入口功能**。
> 多入口（多个 `@main` 按优先级排序、带状态的入口）必须使用 §0.4 的重型写法。
> 单入口场景用哪种都行，但两者**不要混用**。

---

## 0.2 输出与输入

```jms
int main() {
    println(`hello, jms`);     // 反引号是字符串字面量

    int n = 0;
    cin >> n;                  // 读一个整数
    println(n * 2);

    return 0;
}
```

| 写法 | 作用 |
|---|---|
| `print(x)` | 输出，不换行 |
| `println(x)` | 输出并换行 |
| `` `文本` `` / `"文本"` | 字符串字面量（两种引号都行） |
| `L"文本"` / `` L`文本` `` | 宽字符串前缀（**语法兼容**：编码仍是 UTF-8，`len` 是字节数） |
| `${x}` | 在字符串里插入变量（**只在反引号里生效**） |
| `cin >> n;` | 读入到变量 |

> 反引号支持插值，双引号是纯文本。需要拼变量时用反引号。

---

## 0.3 变量与循环

```jms
int main() {
    int sum = 0;
    int i = 1;
    while (i <= 10) {
        sum = sum + i;
        i = i + 1;
    }
    println(sum);              // 55
    return 0;
}
```

类型有 `int` / `bool` / `f32` / `f64` / `full` / `mpit` / `str`。

数组：

```jms
int a[3] = {1, 2, 3};          // 长度写在名字后面
int b[2];                       // 自动清零
for (auto x : a) { ... }        // 遍历
```

---

## 0.4 什么时候才需要 `@entry`

上面那种写法已经够做**所有单入口程序**。只有下面三种情况才需要换重型写法：

1. **入口要带状态**（字段）；
2. **多个入口**，需要指定优先级；
3. **要读取环境**（`env` 列表）。

这时写成：

```jms
@entry
class App {
    int calls;

    @main
    int main() {
        calls = calls + 1;
        return calls;
    }
}
```

**背这一句就够**：`@entry` 标类，`@main` 标方法，方法名叫 `main`。这三者的含义不需要理解。

**只有这种写法才支持多入口**：一个程序里有多个 `@entry` 类、每个类里一个 `@main` 方法，
由 `@main(priority = N)` 决定谁先跑。顶层 `int main()` 无法参与这套机制。

---

## 0.5 三个真实错误（照抄报错原文）

**① 忘了写 `main`**

```
error[E0102]: no @entry or 'main' function defined
```

**② 写了两个 `main`**

```
error[E0101]: duplicate function 'main'
```

**③ 在表达式位置写了 `@`**

```
error[E0002]: expected an expression (near '@')
```

（`@` 只出现在注解里，不能当运算符用。）

---

## 0.6 下一步

| 你想做什么 | 去哪里 |
|---|---|
| 学语法（if/for/函数/类） | 第 1 章（待写） |
| 用数组和容器 | 第 2 章（待写） |
| 内存、6 层、`@wfail` | 第 3 章起（待写） |
| 热替换 | `docs/CHANGE_V2.md` |
| 完整能力清单 | `docs/ROADMAP.md` |

**记住一件事**：本章的所有写法都**不需要注解**。注解是"想要更复杂能力时"才出场的东西——
这就是 JmSharp 的「想要 / 不想要」（`ROADMAP §6.12`）。

---

# 第 1 章：语法基础

> 本章所有示例都可以单独编译运行。学完能写"只有函数和循环"的程序。

---

## 1.1 类型

| 类型 | 含义 | 字面量 |
|---|---|---|
| `int` | 64 位整数 | `42`、`-7` |
| `bool` | 布尔 | `true`、`false` |
| `f32` / `f64` | 单/双精度浮点 | `1.5` |
| `full` | Q64.64 定点 | — |
| `str` | 字符串 | `` `abc` ``、`"abc"`、`L"宽字符"` |
| `mpit` | 池块句柄（数组/字符串底层） | `alloc(4)` |

`bool` **不能**隐式转 `int`。`if (x)` 要求 `x` 是 `bool`。

---

## 1.2 条件

```jms
int classify(int x) {
    if (x < 0) { return 0 - 1; }
    else if (x == 0) { return 0; }
    return 1;
}
```

注意 `else if` 中间没有分号，`else` 后接块。

逻辑运算是 `&&`、`||`、`!`，结果是 `bool`。

---

## 1.3 循环

```jms
int main() {
    int s = 0;
    for (int i = 0; i < 10; i = i + 1) {
        if (i == 5) { continue; }
        if (i == 8) { break; }
        s = s + i;                // 0+1+2+3+4+6+7 = 23
    }

    int k = 0;
    while (k < 3) { k = k + 1; }  // while 和 for 等价

    return s;                     // 23
}
```

`for` 的三段都可以省：`for (;;) { ... }` 是死循环（配 `break` 用）。

---

## 1.4 函数

```jms
int fact(int n) {
    if (n <= 1) { return 1; }
    return n * fact(n - 1);       // 支持递归
}

int add(int a, int b) { return a + b; }

int main() {
    return add(fact(3), 1);       // 6 + 1
}
```

- 返回类型写在函数名之前；
- 没有返回值的函数写 `void`；
- **没有 `return` 的路径会被编译器拒绝**（不会静默返回 0）。

---

## 1.5 作用域

```jms
int main() {
    int x = 1;
    {
        int x = 2;                // 块级作用域：内层遮蔽外层
        print(x);                 // 2
    }
    return x;                     // 1
}
```

变量在所属块结束时失效。同名变量可以遮蔽，但同一块内**不能重复声明**。

---

## 1.6 常用内建

| 写法 | 作用 |
|---|---|
| `print(x)` / `println(x)` | 输出（不换行 / 换行） |
| `len(s)` | 字符串长度 |
| `alen(b)` | 池块元素数 |
| `alloc(n)` | 分配 n 个元素的池块 |
| `cin >> x` | 读入 |
| `` `v=${x}` `` | 字符串插值（只在反引号里） |

---

# 第 2 章：类与容器

---

## 2.1 类

```jms
class Point {
    int x;
    int y;

    int sum() { return x + y; }
    int scaled(int k) { return (x + y) * k; }
}

int main() {
    Point p = new Point(3, 4);     // 按字段顺序传参
    return p.sum() * 10 + p.scaled(2);   // 70 + 14 = 84
}
```

- `new C(args)` 按**字段声明顺序**初始化；
- 方法内可以直接用字段名（隐式 `this`）；
- 字段访问用 `p.x`。

---

## 2.2 数组

```jms
int main() {
    int a[3] = {10, 20, 30};
    int b[2];                     // 自动清零
    int i = 1;
    a[i] = a[0] + a[2];           // 运行期下标

    int s = 0;
    for (auto x : a) { s = s + x; }   // 60
    return s + b[0];                   // 60
}
```

**长度写在名字后面**（`int a[3]`），不是 `int[3] a`——后者会报错。
初始化元素可以少于长度，其余清零；**不能多于长度**。

`for (auto x : a)` 对定长数组是**编译期展开**，零开销。

---

## 2.3 池块与字符串

```jms
int main() {
    mpit b = alloc(4);            // 4 个元素
    b[0] = 7;
    b[1] = 8;
    println(alen(b));             // 4

    str s = `a=${b[0] + b[1]}`;    // a=15
    println(s);
    return 0;
}
```

`mpit` 是**池块句柄**：一个连续块，元素是 8 字节。`alloc(n)` 申请 n 个元素。
它既能装整数（`b[0] = 7`），也能装字符串句柄（`sset(b, 0, s)` / `sget(b, 0)`）。

---

## 2.4 map（`lib/map.msh`）

```jms
$include <map.msh>

int main() {
    MapStrInt m = make_map();
    m.put(`a`, 1);
    m.put(`b`, 2);
    m.put(`a`, 3);                 // 覆盖

    int sum = 0;
    for (auto e : m) { sum = sum + e.v; }   // 3 + 2
    return sum;                     // 5
}
```

`map` 是**纯库代码**（`lib/map.msh`），不是编译器特例。迭代产出 `MapEntry`，用 `e.k` / `e.v` 取值。

---

# 第 3 章：内存与热替换

---

## 3.1 池块的生命周期

```jms
int main() {
    mpit a = alloc(8);
    a[0] = 42;
    int v = a[0];
    // 没有 free：块归池管理，由回收策略处理
    return v;
}
```

JmSharp **没有 `malloc/free` 的裸指针**，只有 `mpit` 句柄。句柄失效时访问会抛
`JmsError`，而不是未定义行为——这是它和 C 最本质的区别。

> 6 层内存（寄存器级 / L1 / L2 / 正常 / 降速 / 磁盘）是**规划中**的能力（`ROADMAP §6.11`），
> 本章不涉及。

---

## 3.2 热替换：`@root::change`

一个"可替换实现"的类，用 `@root::change` 标记：

```jms
@root::change
class Greeter {
    slot:
    str name;

    @main
    int result() { return run_change(); }
};

@change
int polite(str n) { return 1; } ~> [Greeter, {n: name}, "polite"];

@change
int casual(str n) { return 2; } ~> [Greeter, {n: name}, "casual"];

@entry
class App {
    @main
    int main() {
        $load(Greeter, "polite");
        int a = Greeter(`bob`);        // 1

        $load(Greeter, "casual");
        int b = Greeter(`bob`);        // 2

        $load(Greeter, "polite");      // 切回来
        int c = Greeter(`bob`);        // 1

        return a * 100 + b * 10 + c;   // 121
    }
}
```

- `@root::change` 定义"可替换的根"，`slot:` 之后是它传递给实现的参数；
- 每个 `@change` 是一份实现，`~>[根, {形参: 槽位}, "标签"]` 声明它属于哪个根；
- `$load(根, "标签")` 切换实现；
- `run_change()` 调用当前实现。

> **`$unload` 的语义容易误解**：它回落的是**默认实现**——有 `@Lchange` 就回到它，
> 没有就回到 `$none`（返回 0），**不是**回到"上一次 `$load` 的那个"。
> 要在两个实现间来回切，用两次 `$load`。

这是 JmSharp 独有的能力：**换实现是语言语义**，不是工具技巧。

---

## 3.3 下一步

| 想深入 | 文档 |
|---|---|
| 热替换的完整规则（`@Lchange`、附表、按库卸载） | `docs/CHANGE_V2.md` |
| 编译器/运行时架构 | `docs/ARCHITECTURE.md` |
| 全部能力与规划 | `docs/ROADMAP.md` |

---

# 第 4 章：运算符与容器协议（进阶）

## 4.1 给类定义运算符：`@logic`

```jms
class Pair { int a; int b; }

@logic
bool same(Pair x, Pair y) {
    return x.a == y.a && x.b == y.b;
} ~> ["==", {}, <Pair>];       // 名字是运算符字符串，类型写在 <> 里
```

契约必须**两个逗号**（中间空花括号），且 `~>` 写在**函数体之后**。

## 4.2 函数运算符：`begin` / `end`

名字不是符号的，叫**函数运算符**，调用时住在一个内建命名空间里：

```jms
logic::begin(c);        // 显式
using namespace logic;
begin(c);               // 展开后
```

编译期就知道绑的是哪个函数，所以编成**直接 CALL**，没有运行期分派。

## 4.3 自定义容器：`for (auto x : c)`

容器提供 `begin`/`end`，迭代器提供 `!=`/`++`/`*`，`for` 就能用：

```jms
class Arr { mpit data; int n; }
class ArrIt { Arr a; int pos; }

@logic ArrIt begin(Arr a) { return new ArrIt(a, 0); }      ~> ["begin", {}, <Arr>];
@logic ArrIt end(Arr a)   { return new ArrIt(a, a.n); }    ~> ["end", {}, <Arr>];
@logic bool  diff(ArrIt x, ArrIt y) { return x.pos != y.pos; } ~> ["!=", {}, <ArrIt>];
@logic ArrIt step(ArrIt it) { it.pos = it.pos + 1; return it; } ~> ["++", {}, <ArrIt>];
@logic int   at(ArrIt it)  { ... }                         ~> ["*", {}, <ArrIt>];

for (auto x : a) { sum = sum + x; }    // 展开成一串直接 CALL
```

> 注意：`!=` 的绑定要返回**不等**（`x.pos != y.pos`）。写反了循环会一次都不进。
