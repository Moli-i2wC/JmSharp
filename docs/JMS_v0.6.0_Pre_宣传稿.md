# JmSharp v0.6.0-Pre 宣传稿

> 可直接用于 Release 正文、技术社区、公众号与社交平台；文内数据均可由
> `docs/bench/CLEAN_LINUX_2026-12-26_10rounds.txt` 与
> `docs/bench/LOCAL_2026-12-26_suites.json` 复现。

---

## 标题候选

1. **JmSharp v0.6.0-Pre：把「运行中换实现」写进语法，四维度跑赢 C -O2 的 70% 线**
2. **自由、速度、占用：一个自己发射 x86-64 / ARM64 / RISC-V 机器码的语言原型**
3. **不用重启就能换实现，还能和 C 正面比速度 —— JmSharp v0.6.0-Pre 发布**
4. **95 个示例 + 129 项防护 + 四平台 CI 全绿：JmSharp v0.6.0-Pre 预发布**

---

## 主宣传文（长版）

### 改一行逻辑，为什么一定要重启？

游戏服务器、交易网关、工业控制里，停一次就是事故。主流答案通常是再叠一层
热部署工具或脚本引擎：多一套工具链、多一种语言、多一层边界。

JmSharp 换了个思路：把**运行中替换实现**直接做成语言语法。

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

$load(Damage, "heavy");      // 运行中换实现，无需重启
int b = Damage(10);          // 30
```

`$load` 不是工具行为，是语言语义：槽位级实现切换、extension chain 最新注册优先、
`@Lchange` 默认回退、缺失 tag 精确报错。

### 今天发布的 v0.6.0-Pre，把这条主线推到了哪里

**① 自由：三平台机器码，热替换内联到调用链**

x86-64（Win64 / SysV）、ARM64、RISC-V 三个后端都能发射真实机器码；
`IR_DISPATCH` 在三个后端全部内联为「查 flat resolved 表 → 间接调用」。
无发射器后端按 INV-1 **显式拒绝**，绝不静默降级成假 native。
后端以插件形式通过固定 C ABI v1 接入，三重布局指纹握手。

**② 速度：四维度全部越过 70% 线，arith 追平并超过 C -O2**

云端 Linux x64 10 轮同轮校准基准（每轮清 UMP 缓存）：

| 维度 | 最好一轮 JMS/C | 中位数 JMS/C |
|---|---|---|
| arith 纯整数循环 | 80.3% | **91.4%** |
| branch 分支预测 | 87.0% | **90.1%** |
| sparse 不规则访存 | 153.7% | **161.0%** |
| calls 调用/递归 | 493.1% | **527.5%** |

背后是一串可复现的工程工作：编译期 CFG 区间分析、严格证明的二指令无符号
magic 除法（替代 6 指令链与硬件 IDIV）、循环反转 + 累加器合并（arith 内循环
11 → 8 条指令）、三后端内联 CALL / LOAD / STORE / TABLE_JUMP / 动态除数，
以及修复跨内联调用的 ARM64 / RISC-V 被调保存 holder 槽位语义。

**③ 占用：编译快一个数量级，映像按字节计**

冷编译 `jms build` 比 `gcc -O2` 快 **11.26–15.19 倍**；`arith` 映像仅
**339 B**、发射机器码 **425 B**（`gcc -O2` 二进制 77404 B）。
OS 只读映射 + 确定性 Translator + RW→RX 执行器 + UMP 缓存：同 IR 与同平台
描述符，逐字节得到相同机器码。

### 不是只跑几个 demo，是整套可自证

* **95 个示例 + 129 项防护检查**，双引擎（native / template）逐条对拍；
* Linux x64、Linux ARM64、macOS arm64、Windows MSVC **四平台 CI 全绿**；
* 统一测评器覆盖 core / ffi-blackbox（真实 libffi 动态库冷/热双测）/
  io-demote / platform / abi / footprint 六套；
* 每项优化都有环境变量回退开关与 guard 守护，不靠"调一次刚好快"过关。

### 诚实的边界

这是预发布，不是 1.0，也不能用于生产：没有调试器、LSP、异常运行时、
完整标准库与包管理；白皮书 v1.1 按「规范不妥协」原则未改。
它的价值是证明**这套设计能落地、能量化、能跨平台复现**。

### 现在就试

发布包 `JmSharp-v0.6.0-Pre-win64.zip` 内含 Windows x64 双工具链可执行文件
（MSVC + MinGW）、97 个回归示例 + 40 个编号入门示例、库模块、回归/基准工具
与完整文档：

```bat
tools\run_examples.bat 09        :: 跑热替换示例
python tests\run_tests.py --bin bin\jms-win64-msvc.exe
python tests\bench\bench_suites.py --suite=all --rounds=10 --json
```

仓库：https://github.com/Moli-i2wC/JmSharp
许可：GPL-3.0-or-later（含 `NOTICE` 署名条款）。

---

## 社交平台短版

> **JmSharp v0.6.0-Pre 发布｜自由 · 速度 · 占用**
>
> 把「运行中换实现」做成语言语法：`$load(Damage, "heavy")` 直接切换槽位实现，
> 无需重启。x86-64 / ARM64 / RISC-V 三后端内联 `IR_DISPATCH`，无发射器显式拒绝。
>
> 云端 10 轮对标 C -O2：arith 中位 91.4%、branch 90.1%、sparse 161.0%、
> calls 527.5%，四维度全部过 70% 线；冷编译快 11–15 倍，arith 映像仅 339 B。
>
> 95 示例 + 129 防护 + 四平台 CI 全绿，双引擎逐条对拍。
> 预发布，不能用于生产；欢迎来提设计问题 👉 github.com/Moli-i2wC/JmSharp

---

## 一页海报 / 要点卡

| 主线 | 一句话 | 硬数字 |
|---|---|---|
| 自由 | `$load` 槽位级热替换是语言语义；三后端内联 `IR_DISPATCH` | `@Lchange` 回退 / 精确 `EK_CHANGE` |
| 速度 | CFG 区间分析 + 二指令 magic + 循环反转 + 内联发射 | arith 91.4% / branch 90.1% / sparse 161.0% / calls 527.5%（中位） |
| 占用 | OS 只读映射 + 确定性发射 + UMP 缓存 | 编译快 11.26–15.19x；映像 339 B；机器码 425 B |
| 可信 | 双引擎对拍 + 四平台 CI + 回退开关 | 95 examples + 129 guards；4/4 平台绿 |

---

## 使用提醒

* 所有百分比均为「C 耗时 / JMS 耗时」的同轮校准结果，越高越快；100% 表示持平。
* 墙钟基准受机器负载影响，数据为 2026-12-26 云端 Linux x64 10 轮实测；
  复现命令与原始输出随发布包附带。
* 仓库 Yank/版本号以 `v0.6.0-Pre` tag 为准；源码与发布包同时提供。
