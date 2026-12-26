# JmSharp v0.6.0-Pre 预发布

**自由 · 速度 · 占用** —— 一个把「运行中替换实现」做进语言语法、并且能自己发射
x86-64 / ARM64 / RISC-V 机器码的系统级语言原型。

> 这是预发布，不是 1.0，也不能用于生产。它是一份**可复现、可自证**工程证据：
> 95 个示例 + 129 项防护检查全绿，Linux x64 / Linux ARM64 / macOS arm64 /
> Windows MSVC 四平台 CI 全绿，10 轮云端 C 对标基准四个维度全部达到 70%+。

---

## 1. 从 v0.1.0 到 v0.6.0：发生了什么

v0.1.0 证明了「`$load` 热替换 + 双引擎对拍」能跑通；v0.6.0-Pre 把这条主线
推进到了**跨平台真实机器码 + 内联调用链 + 速度硬指标收口**。

### 自由：热替换成为运行时一等能力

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

`$load` 是语言语义，不是外挂工具。`ChangeTable::dispatch(owner, di)` 支持
writable slot page、extension chain（最新注册优先）与 `@Lchange` 默认回退；
三后端均把 `IR_DISPATCH` 内联为「查 flat resolved 表 → 间接调用」，缺失 tag 时
保留精确 `EK_CHANGE` 诊断。

### 速度：四维度全部达标，x86 arith 追平并超过 C -O2

| 维度 | 10 轮云端 best JMS/C | 10 轮云端 median | v0.6.0 计划目标 |
|---|---|---|---|
| arith（纯整数循环） | 80.3% | **91.4%** | ≥70% |
| branch（分支预测） | 87.0% | **90.1%** | ≥70% |
| sparse（不规则访存） | 153.7% | **161.0%** | ≥70% |
| calls（递归/调用帧） | 493.1% | **527.5%** | 无硬指标 |

关键机制（全部环境变量可关、有 guard 守护、严格 A/B 验证）：

* **编译期 CFG 区间分析**：由非负位集升级为 `[lo, hi]` 区间格，回边阈值 widening；
  `IR_DIV` 携带上界编码 `flags = 0x80 | (e << 1)`。
* **二指令无符号 magic 除法**：`div32_u2_magic(d, e)` 严格证明 `imul + shr` 对
  整个 `[0, 2^e)` 成立，替代 6 指令有符号链与硬件 IDIV。
* **循环反转 + 累加器合并**：arith 内循环 11 → 8 条指令，2 周期循环携带依赖链。
* **内联发射**：x86-64 / ARM64 / RISC-V 三后端均内联 CALL、DISPATCH、堆
  LOAD/STORE、栈数组、TABLE_ADD/TABLE_JUMP、动态除数 SDIV/MSUB；
  UMP 缓存按发射字节 revision 指纹失效（当前 x86 r40 / ARM64 r42 / RISC-V r7）。
* **被调保存 holder 槽位语义**：编译器把 IR 槽位 8..15 视为被调保存；ARM64
  (`a64_holder_mask`) 与 RISC-V (`rv_holder_mask`) 在硬件栈保存/恢复调用方
  holder，修复了跨内联 CALL/DISPATCH 的槽位覆盖缺陷。

### 占用：编译更快、映像更小

* 冷编译时间 `jms build` 比 `gcc -O2` 快 **11.26–15.19x**（10 轮最小中位数）。
* `arith` 静态占用：`.msrt` 映像 **339 B**、发射机器码 **425 B**
  （`gcc -O2` 可执行文件 77404 B）。
* OS 只读映像映射 + 确定性 Translator + RW→RX 执行器 + UMP 缓存；
  同 IR + 同 `PlatformDesc` → 逐字节相同机器码（INV-1）。

### 跨平台与工程化

* 四份 `PlatformDesc`（x64/Win64、x64/SysV、ARM64、RISC-V）；无发射器后端
  按 INV-1 **显式拒绝**（`TRACK_UNRESOLVED`），不静默降级。
  ARM64 / RISC-V 可通过 `JMS_ARM64_EMITTER=1` / `JMS_RISCV_EMITTER=1` opt-in。
* JER 后端插件化：固定 C ABI v1 / IR protocol v6 / 三重布局指纹；
  显式 `JMS_BACKEND_PLUGIN` 加载失败诊断。
* 回退开关：`JMS_NO_INLINE_LOAD` / `JMS_NO_INLINE_STORE` /
  `JMS_NO_INLINE_DISPATCH` / `JMS_NO_DIV32` / `JMS_NO_CALL_STACK` / `JMS_NO_UMP`。
* 统一测评器 `tests/bench/bench_suites.py --suite=all`：core / ffi-blackbox /
  io-demote / platform / abi / footprint 六套；含真实 libffi 动态库冷/热双测、
  I/O 降级与 `nullptr` 指针语义、ABI 边界与占用测量。

---

## 2. 验证证据

| 项目 | 结果 |
|---|---|
| 干净全量构建与回归 | `95 examples + 129 guards passed` |
| 云端 10 轮四维基准 | `docs/bench/CLEAN_LINUX_2026-12-26_10rounds.txt` |
| 本地全 suite（10 轮） | `docs/bench/LOCAL_2026-12-26_suites.json` |
| 本地 10 轮四维 + 冷编译 | `docs/bench/LOCAL_2026-12-26_4d_10rounds.txt` |
| 多平台矩阵与决策记录 | `plan_list/P2_platform_abi_matrix.md` |
| 远端 CI | `51910313667`（dispatch，五 job 全绿）、`51908872644`、`51911498618` |
| 双引擎等价 | 每条用例 `--engine=native` 与 `--engine=template` 结果一致 |

---

## 3. 发布包内容

`JmSharp-v0.6.0-Pre-win64.zip`：

| 目录 | 内容 |
|---|---|
| `bin/` | `jms-win64-msvc.exe`（MSVC/CMake 主路径）、`jms-win64-mingw.exe`（g++ 交叉验证路径）、`libffi-8.dll`、`ffi_sample.dll`、`jms_backend_arm64.dll`（ABI v1 插件样例） |
| `examples/` | 97 个 `.jms`/`.msa` 回归示例；`tutorials/` 40 个编号入门示例；`lib/` 与 `res/*.msh` 库模块 |
| `tools/` | `run_examples.bat`、`bench_all.bat`、`speed_check.exe` |
| `tests/`, `build/`, `native/`, `third_party/`, `jer/` 等源码 | 完整回归与基准工具链（`run_tests.py`、`bench.py`、`bench_suites.py`、`compare_dims_clean.py`、`compile_time.py`、`platform_probe.py`、`mutation_check.py`、ABI/FFI 探针源码、C++ 源码与 `CMakeLists.txt` / `build.sh`）；`build/jms.exe` 与 `bin/jms-win64-msvc.exe` 相同 |
| `docs/` | 用法、白皮书 v1.1、特性/错误码/平台/路线文档、基准证据、宣传稿 |
| `README.md` / `LICENSE` / `NOTICE` | 发布包导读与许可（GPL-3.0-or-later + 署名条款） |

### 三步跑起来

```bat
cd JmSharp-v0.6.0-Pre
tools\run_examples.bat 09        :: 编译并运行热替换入门示例
bin\jms-win64-msvc.exe build examples\tutorials\01_hello.jms build\hello.msrt
bin\jms-win64-msvc.exe run   build\hello.msrt --engine=native
bin\jms-win64-msvc.exe run   build\hello.msrt --engine=template
```

想复现基准与回归：

```bat
tools\run_examples.bat
python tests\run_tests.py --bin bin\jms-win64-msvc.exe
python tests\bench\bench_suites.py --suite=all --rounds=10 --json
```

Linux / macOS 用户可从源码构建：`./build.sh`（g++）或 CMake，逐平台 CI 配置见
`.github/workflows/ci.yml`。

---

## 4. 它现在不是什么

诚实的边界：

| 没有 | 后果 |
|---|---|
| 调试器、LSP | 只能靠 `dump` / `--trace` / 带行列的诊断 |
| 异常运行时 | 出错即返回错误码；规划回调式可逆 |
| 并发 | 单线程执行；`jms stress` 仅用于多引擎一致性压测 |
| 完整标准库 | 只有 `mstring` / `map` / `list` / `mathx` 等手写库 |
| 包管理、生产验证 | 无；**不要用它写任何重要的东西** |

白皮书 `JMS_技术白皮书_v1.1.md` 按「规范不妥协」原则未改；实现侧状态差异见
`docs/STATUS_DELTA.md`，规范状态更新留待 v1.2 裁决。

---

## 5. 怎么参与

1. 下载 `JmSharp-v0.6.0-Pre-win64.zip`，跑 `tools\run_examples.bat`；
2. 读 `docs/USAGE.md`（用法）、`docs/GETTING_STARTED.md`（十分钟上手）、
   `docs/BENCH_VS_C.md`（对标方法）；
3. 在 GitHub 仓库提 issue："哪里设计有问题" 比夸奖更有用。

许可：GPL-3.0-or-later，`NOTICE` 含署名条款（使用源码或 JmS 语法体系需注明来源）。

**v0.6.0-Pre 预发布，未完工，接口/语法/映像格式随时可能变得不兼容。**
