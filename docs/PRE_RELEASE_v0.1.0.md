# JmSharp v0.1.0 预发布

**一个把「运行中替换实现」做成语言语法的系统级语言。**

这不是 1.0，也不是能用在生产上的东西。它是一个**能跑通、能自证**的原型：
82 个示例、84 项防护检查、9 个变异用例，全部在 Windows 上通过；
Linux / macOS 的 CI 已经配好，但还没在真机上跑过。

---

## 它解决什么问题

长驻系统最难受的两件事：

1. **改一行逻辑要重启。** 游戏服务器、交易网关、工业控制，停一次就是事故。
2. **出错就死。** 一个越界访问带走整个进程，而你可能只想跳过那一条数据。

主流语言的答案通常是"热部署工具"或"外挂脚本引擎"——多一套工具链、多一种语言。
JmSharp 把这两件事直接做进语言：

```jms
@root::change
class Damage {
    slot:
    int amount;
    @main
    int apply() { return run_change(); }
};

@change int light(int a) { return a; }      ~> [Damage, {a: amount}, "light"];
@change int heavy(int a) { return a * 3; }  ~> [Damage, {a: amount}, "heavy"];

$load(Damage, "light");
int a = Damage(10);          // 10

$load(Damage, "heavy");      // 运行中换实现
int b = Damage(10);          // 30
```

`$load` 是**语言语义**，不是工具行为。Java 的 HotSwap 改不了方法签名，JS 的 HMR 换的是模块
——这里换的是**一个槽位级别的实现**，还能按库卸载。

---

## 三个已经成立的东西

**① 热替换**：上面那段代码能跑，`@Lchange` 还能做运行期分派与回退。

**② 闭包：同一份代码，不同的环境**

同一个源码位置的 lambda **只生成一个函数**，实例之间靠传入的环境块区分：

```jms
int helper(int base, int x) {
    return [base](int y) { return y + base; }(x);   // 一个源码位置
}

helper(10, 5);    // 15
helper(100, 5);   // 105
```

`jms dump` 里 `__lambda@...` 只出现一次。捕获在**创建时**求值：

```jms
int base = 100;
mpit f = [base](int x) { return x + base; };
f(5);        // 105
base = 0;
f(5);        // 仍是 105
```

**③ 双引擎对拍**

同一份映像有两个后端：`native`（发射机器码）和 `template`（解释 IR）。
每条用例都要求两者给出一致结果。这不是为了"多一个引擎"，是为了**在不写差分测试框架的前提下
区分"编译器错"和"运行时错"**。

```bash
jms run x.msrt --engine=native
jms run x.msrt --engine=template
```

---

## 2026-12 的三次实质变化

| 能力 | 之前 | 现在 |
|---|---|---|
| 内存 | 六层纸面 | **两层**（RAM/闪存）+ `$Core::GC` 降级接口 + `new ~> [frag/nofrag]` |
| 错误 | 一律终止 | **`try / catch / again / break`**，分配水位回滚，可跨帧传播 |
| 泛型 | 只能方法、无状态 | **字段 + 单态化方法 + `T` 反推 + `Vec<T>` 库**，容量运行期给、可增长 |
| 对象系统 | 无 | **`type` + `$Core::type::*`**（静态描述，`new t(...)` 等价 `new Class(...)`）|
| 文件 | 无 | **`$Core::FS::*`**，真实磁盘 / 虚拟磁盘自动降级 |

## 它现在是什么样

- **82 个示例 + 84 项防护**，g++ 与 MSVC 双编译器通过；
- 变异检查 9/9：证明用例真的能抓到它该抓的 bug；
- `res/` 是免安装的自检包，双击 `run.bat` 就能复现全部结果。

语法上，最简入口和 C 一模一样：

```jms
int main() {
    println("hello");
    return 0;
}
```

重型入口（`@entry class` + `@main`）只在需要多入口或带状态时才用。

---

## 它现在不是什么

诚实列清楚：

| 没有 | 后果 |
|---|---|
| 调试器、LSP | 只能靠 `dump` / `--trace` / 编译报错 |
| 异常运行时 | 出错即终止（规划中：回调式可逆） |
| 并发 | 单线程（规划中：库 + 运行时双级） |
| 标准库 | 只有 `mstring` / `map` / `list` 三个手写库 |
| 泛型字段 | 模板类只有方法，容器状态要外置 |
| 包管理 | 无 |
| 生产验证 | **零** |

**别拿它写任何重要的东西。** 它的价值是证明"这套设计能落地"，不是提供生产力。

---

## 接下来

按 `docs/ROADMAP.md`：调试器与标准库优先（不补这两样，后面的能力没人用得上），
然后是异常运行时、6 层内存、并发，最后才是包管理。

---

## 怎么参与

- 读 `docs/GETTING_STARTED.md`（十分钟跑起来）
- 读 `docs/DESIGN.md`（为什么长这样）
- 跑 `res/run.bat`（看它现在到底能干什么）
- 提 issue 说"这里的设计有问题"——比夸奖有用得多

许可：GPL-3.0-or-later，`NOTICE` 里附加了署名条款（用了源码或 JmS 语法体系都要注明来源）。

**v0.1.0 预发布，未完工，随时可能改到不兼容。**
