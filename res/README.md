# JMS 运行包（res）

这是 JMS 语言的可运行包：编译器 / 解释器合一的可执行文件、运行时依赖、以及一组能直接跑的示例。

## 目录

```
res/
  jms.exe            可执行文件（已静态链接，只依赖 libffi-8.dll）
  libffi-8.dll       运行时依赖（外部函数调用用）
  README.md          本文件
  run.bat            一键编译并运行全部示例（Windows）
  examples/          示例
    01_hello.jms         基础输出
    02_input.jms         基础输入
    03_branch.jms        分支：if / else if / else、逻辑运算、嵌套
    04_switch.jms        switch 分支
    05_loop.jms          循环：while / for / 嵌套 / 提前返回
    06_string.jms        字符串：拼接、长度、比较
    07_object.jms        对象：class + 字段 + 方法
    08_library/          库（mdll）：库与使用方两个文件
    09_change.jms        change v2：本体 + 子 change + $load/$unload
    lib/mstring.msh      字符串运算符绑定（示例 06 / 08 会 $include 它）
  lib/
    mstring.msh          同一份库，供其它示例引用
    mathx.msh
```

## 三个命令

所有操作只有三个动词：**build**（编译）/ **run**（执行）/ **link**（链接库）。

```bat
rem 编译
res\jms.exe build examples\01_hello.jms examples\01_hello.msrt

rem 执行
res\jms.exe run examples\01_hello.msrt

rem 直接一步到位：run 会自动编译吗？不会——先 build 再 run。
```

`build` 的产物是 `.msrt`（程序映像）。**它不是机器码**：里面是 JMS IR，由 `run`
在加载时翻译成本地代码（翻译结果按映像内容哈希缓存，改一个字节就重新翻译）。

## 标准入口形式

入口是"多入口"的：`@entry` 标在类上，`@main` 标在方法上。一个程序里可以有多组，
用 `--entry=<名字>` 选择要跑哪一个。

```jms
@entry
class HelloMain {
    @main
    int main() {
        cout << `Hello, JMS!\n`;
        return 0;
    }
}
```

辅助函数放在同一个类里即可（没有字段的类只是声明容器，它的函数就是普通函数）。

## 跑示例

```bat
cd res
run.bat                      rem 编译并运行 01..07，以及 08 的库示例
run.bat 03                   rem 只跑 03
```

单独跑某个示例：

```bat
res\jms.exe build examples\03_branch.jms examples\03_branch.msrt
res\jms.exe run   examples\03_branch.msrt
```

带输入的示例（02）：

```bat
(echo JMS & echo 7 & echo 3 & echo 5) | res\jms.exe run examples\02_input.msrt
```

## 库（mdll）怎么用

库与程序是两种文件：

| 文件 | 说明 |
|---|---|
| `.msrt` | 程序：有入口，可以直接 `run` |
| `.mdll` | 库：没有入口，被程序 `$import` |

```bat
rem 1) 编译库（--lib，库不需要 main）
res\jms.exe build examples\08_library\greeter.jms examples\08_library\greeter.mdll --lib

rem 2) 编译使用方（$import 只读库的签名表）
res\jms.exe build examples\08_library\app.jms examples\08_library\app.msrt

rem 3) 运行：加载器会在同目录找到 greeter.mdll 并自动装载，不需要手动 link
res\jms.exe run examples\08_library\app.msrt
```

也可以显式链接成一个独立映像：

```bat
res\jms.exe link examples\08_library\app.msrt examples\08_library\greeter.mdll -o app_all.msrt
```

## 语言速览（示例里用到的部分）

```jms
// 字符串用反引号
str s = `hello`;

// 输出：<< 接到 cout
cout << `s=` << s << `\n`;

// 输入：两种写法
str name << cin;          // 声明同时读入
int n = 0; cin >> n;      // 读入已有变量

// 分支
if (n > 0 && n < 10) { ... } else if (n == 10) { ... } else { ... }

// switch：一个 case 一个值，else 是默认
switch (n) {
    case 1: { ... },
    case 2: { ... },
    else:   { ... }
}

// 循环
while (n > 0) { n = n - 1; }
for (int i = 0; i < 3; i = i + 1) { ... }

// 对象：有字段的 class 是记录
class Point {
    int x; int y;
    int sum() { return x + y; }
}
Point p = new Point(3, 4);
cout << p.sum() << `\n`;     // 7
p.x = 10;                    // 写字段

// 字符串比较需要 $include 一个提供绑定的库
$include <mstring.msh>
if (a == b) { ... }
```

## 运行时目录与环境变量

| 变量 | 作用 |
|---|---|
| `JMS_UMP_DIR` | 把翻译缓存指到别处（默认 `<jms.exe 所在目录>/ump/`） |
| `JMS_NO_UMP` | 设为 1 时完全不写缓存，适合只读安装位置或干净环境 |
| `JMS_NO_AUTOLINK` | 设为 1 时关闭 `run` 的自动装载（用来观察"未解析导入"的原始行为） |

`ump/` 里是按"映像内容哈希 + 函数序号"命名的翻译结果，删掉无副作用，下次运行会重建。

## change v2（09_change.jms）

`@root::change` 声明一个**本体**：`slot:` 区是它的参数，`@main` 是调度函数。

```jms
@root::change
class Damage {
    slot:
    int amount;

    @main
    int result() { return run_change(); }    // 交给子 change
};

@change
int hit(int x) { return x + 100; } ~> [Damage, {x: amount}, "v2"];
//                                        本体  参数←槽位   标签

@entry class Main {
    @main int main() {
        $load(Damage, "v2");
        int a = Damage(10);       // 走 hit → 110
        $unload(Damage, "v2");
        int b = Damage(10);       // 回到 @main 自身 → run_change() 返回 0
        return a;
    }
};
```

要点：

- 子 change 的名字**不出现在调用点**，`Damage(10)` 由编译器按参数类型挑实现。
- `$load/$unload` 改的是一张**可写槽**，所以之后随时能换（`@Lchange` 走同一条路）。
- 没有实现时 `run_change()` 返回零值并把错误码写进本体，用 `error()` 读、`switch` 分支兜底。

## 已知边界（示例里也标注了）

- `str` 的下标按 8 字节"字"寻址（底层是 mpit 视角），**不是按字符**。逐字符处理请用
  `str_cmp` 这类运行时原语，不要写 `s[i]`。
- `str` 没有 `!=` 绑定，用 `!(a == b)` 表达。
- `switch` 的 `case` 不能写多个值（`case 1, 2:` 不支持），需要合并时写多个 case。

## 验证这个包是否完整

```bat
res\jms.exe run examples\01_hello.msrt
```

正常应输出 `Hello, JMS!` 并以 `result = 0` 结束。若提示缺少 `libffi-8.dll`，说明 DLL 没跟着
`jms.exe` 放在同一目录。
