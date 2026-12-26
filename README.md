> # ⚠️ 未完工声明
>
> 这是一个**进行中的**语言实现，**不能用于生产**。
> 已实现：编译器前端、IR、双引擎运行时、热替换、类与运算符绑定、迭代器协议、基础库、
> LSP Layer（JLSF 短文件 + 自研跨平台命名管道，见 `docs/LSP_LAYER.md`）。
> 未实现：调试器、闭包、异常运行时、6 层内存、并发、包管理（见 `docs/ROADMAP.md`）。
> 接口、语法与映像格式**随时可能变动**。
>
> 用法速查与完整细节见 `res/USAGE.md`；预发布说明见 `docs/PRE_RELEASE_v0.1.0.md`。
>
> **当前进度（2026-12-26）**：下方第 10–12 节为对应阶段的历史记录；最新的多平台
> 机器码/ABI 状态、内联发射与四平台 CI 结论见 `plan_list/P2_platform_abi_matrix.md`，
> 实测证据见 `docs/bench/CLEAN_LINUX_2026-12-26_10rounds.txt` 与
> `docs/bench/LOCAL_2026-12-26_suites.json`。

# JmSharp — JMS 最小架构实现（标准执行框架）

**状态**：阶段 1 最小闭环 + **阶段 2 核心语法**（真正的 `.jms` 源码前端）均已跑通；执行框架为白皮书第 3 章的 **组件化 JER → 3.2 OS 只读映射 → 3.3 确定性 Translator → 3.4 GPR 物理映射 → 3.5 RW→RX Executor → 3.6 `.ump` → 3.7 ExecutionTrack**，解释器仅作正确性对照基线与无发射器后端的模板桩；2.7 的 C=8 编译期分配器、10.1 的 `#useFFI` 源码声明、10.4 的加载期静态 thunk 均已落地（见第 10/11/12 节）。侵入式指针主导的 C FFI 是 **libffi 3.8.0 驱动的真实桥接**。
**构建**：CMake 4.4.2 + Visual Studio 18 2026 生成器（MSVC 19.51 / 工具集 14.51.36231）为主路径；MinGW g++ 11.5 作为交叉验证路径，两者均通过全部回归。
**对应规范**：`JMS_技术白皮书_v1.1.md`（下文简称「白皮书」）。
**本次约束**：复杂优化一律不加；规范符合性对标见第 10 节、标准框架见第 11 节、本轮补齐清单见第 12 节（**白皮书正文未作任何妥协性修改**）。
**源码后缀**：`.jms`（阶段 2 源码）/ `.msa`（底层 IR 汇编文本，由 `.jmsa` 更名）；两条路径都产出同一份 `.msrt v2`。

---

## 1. 这一版要证明什么

跑通一条完整闭环：

```
.jms (阶段 2 源码) --#useFFI/lex/parse/类型检查/C=8 分配/IR--┐
                                                              ├--> .msrt v2 (只读二进制)
.msa (底层 IR 汇编文本) ---------- assemble --------------------┘            │
                                                                            ▼
   3.2 加载器：OS 只读映射 + 内容哈希 + 占位符只回填 work 副本 + 加载期静态 thunk
                                                                            │
   3.3 Translator：每个 opcode 一条固定 emit 规则（内联机器码 / 3.3 服务调用桩）
   3.4 槽 0..7 → phys_of_slot 的 GPR；3.5 EntryFn(JmsContext*, frame_base) → RW→RX 执行
                                                                            │
   3.6 .ump 缓存（40B 头 + 五条件命中）；3.7 ExecutionTrack（无发射器后端才落模板桩）
                                                                            │
                            ┌── 加载期准备 libffi 调用计划 → 侵入式指针访问外部对象
                            └── 10.4 静态 thunk → 外部 C 反向回调 JMS
```

三条硬约束：

| 约束 | 落地方式 | 对应白皮书 |
|------|----------|------------|
| 确定性 | 发射规则只由 IR + `PlatformDesc` 决定；跨编译器机器码哈希逐字节相同；无 profiling、无特化、无去优化 | INV-1 / 3.3 |
| 最小化 | 只保留让闭环成立所必需的机制 | 阶段 1「最小闭环」 |
| 无复杂优化 | 编译期不做内联 / 逃逸分析 / DCE / 循环优化；运行时不做任何特化 | 2.6 全部暂缓 |

`common/` 层只定义平台无关槽号；`PlatformDesc::phys_of_slot` 在加载期注入 ISA 寄存器编号，属于「映射」而非「优化」，因此 IR 里永远不出现物理寄存器（2.7 / 3.4）。

**FFI 的定位**：白皮书第 7–10 章原来列在「有意省略」中，本版把它变成可运行代码，且是**真正的桥接**——不是把 C 调用硬编码成几个函数指针，也不是让内核照着声明偏移自己读内存。关键不变量是 **2-ABI 视图共存**：外部 C 对象的内存布局一个字节都不改，JMS 侧只持有句柄 ID 和侵入式指针，元数据全部放在侧表；字段名、布局、值编码、调用约定、生命周期与异常全部由桥接层拥有。

---

## 2. 快速开始

**主构建路径：CMake + MSVC 2026**

```bash
cmake -S . -B build/msvc2026 -G "Visual Studio 18 2026" -A x64
cmake --build build/msvc2026 --config Release
ctest --test-dir build/msvc2026 -C Release --output-on-failure
```

产物为 `build/msvc2026/jms.exe`、`build/msvc2026/ffi_sample.dll`，以及由 CMake 自动拷贝的 `build/msvc2026/libffi-8.dll`。`ctest` 注册了 `e2e` 测试，等价于用该产物执行 `python tests/run_tests.py --bin build/msvc2026/jms.exe`。主要 target：`jms_core`（INTERFACE，共享 IR 定义）、`jms_libffi`（INTERFACE，libffi 头与导入库）、`jms_jdk`、`jms_jer`、`jms_backend_api` / `jms_backend_support` / `jms_backend_x64` / `jms_backend_arm64` / `jms_backend_riscv`（C ABI v1 后端插件，可由 `JMS_BACKEND_*` 开关裁剪，`JMS_BACKEND_DSO=ON` 另出可加载 DSO）、`jms`（CLI）、`ffi_sample`（C ABI 动态库）。JER 与编译器（`jdk/`）完全分离，仅通过 `common/jms_core.h` 的冻结 IR 协议连接；后端与 JER 核心通过 `jer/backend_api.h` 的固定 C ABI + 三重编译期布局指纹握手。

```bash
# 基本用法：build 按输入扩展名自动分派 .jms / .msa
./build/msvc2026/jms.exe build examples/core_calls.jms build/core_calls.msrt  # 阶段 2 源码
./build/msvc2026/jms.exe build examples/arith.msa      build/arith.msrt       # 底层 IR 汇编
./build/msvc2026/jms.exe dump  build/core_calls.msrt
./build/msvc2026/jms.exe run   build/core_calls.msrt   # result = 120, engine = native|template
./build/msvc2026/jms.exe native build/arith.msrt        # 轨道、机器码哈希、static_thunks
./build/msvc2026/jms.exe run   build/arith.msrt --engine=native    # 强制真实机器码
./build/msvc2026/jms.exe run   build/arith.msrt --engine=template  # 强制对照基线
./build/msvc2026/jms.exe run   build/loop.msrt --trace --engine=template
./build/msvc2026/jms.exe run   build/arith.msrt --platform=arm64 --engine=template  # 无发射器后端
./build/msvc2026/jms.exe native build/arith.msrt --platform=sysv                  # 全部 UNRESOLVED
./build/msvc2026/jms.exe selftest          # libffi + 4.6/5.1/INV-2 自检

# 10.1：#useFFI 源码声明直接生成四张声明表，#extern 用普通调用语法访问 C 符号
./build/msvc2026/jms.exe build examples/ffi_source.jms build/ffi_source.msrt
./build/msvc2026/jms.exe run   build/ffi_source.msrt   # result = 28

# 真实桥接全流程示例（需要 ffi_sample.dll 与 libffi-8.dll 与 jms.exe 同目录）
./build/msvc2026/jms.exe build examples/ffi_bridge.msa build/ffi_bridge.msrt
./build/msvc2026/jms.exe run   build/ffi_bridge.msrt   # result = 1
```

**备选路径（交叉验证）**：MinGW g++ 11.5 直接编译，产物 `build/jms.exe`。

```bash
g++ -std=c++17 -O2 -Wall -Wextra -I. -I third_party/mingw64/include \
    jdk/assembler.cpp jdk/lexer.cpp jdk/parser.cpp jdk/codegen.cpp \
    jer/runtime.cpp jer/ffi.cpp jer/native.cpp jer/backend_registry.cpp \
    jer/backends/rwx.cpp jer/backends/backend_x64.cpp \
    jer/backends/backend_arm64.cpp jer/backends/backend_riscv.cpp \
    cli/main.cpp third_party/mingw64/lib/libffi.dll.a -o build/jms.exe
g++ -std=c++17 -O2 -shared native/ffi_sample.cpp -o build/ffi_sample.dll
cp third_party/mingw64/bin/libffi-8.dll build/
python tests/run_tests.py --bin build/jms.exe
```

### libffi 从哪里来

`third_party/mingw64/` 是上游 **libffi 3.8.0** 的 MSYS2 `mingw-w64-x86_64-libffi-3.8.0-1-any.pkg.tar.zst` 解包结果（下载源 `https://mirror.msys2.org/mingw/mingw64/`，系统自带 `bsdtar` 可解 zstd）。其中：

| 文件 | 用途 |
|------|------|
| `include/ffi.h`, `include/ffitarget.h` | 官方头，含 `_MSC_VER` 分支与 `__declspec(dllimport)`，MSVC 原生可用 |
| `bin/libffi-8.dll` | 运行时 DLL，必须与 `jms.exe` 同目录 |
| `lib/libffi.dll.a` | MinGW g++ 的 GNU 导入库 |
| `lib/libffi_msvc.lib` | 由 `gendef libffi-8.dll` 生成 `.def` 后用 MSVC `lib.exe /DEF /MACHINE:X64` 生成的导入库 |

非 Windows 平台由 CMake 的 `find_path(ffi.h)` / `find_library(ffi)` 回退到系统 libffi；`.msa` 里的 `.abi c ffi_sample` 不带扩展名，运行时按平台补全 `.dll/.so/.dylib` 并从**可执行文件所在目录**优先查找，所以同一份源文件跨平台可用。测试脚本会自动检测并按需编译示例动态库、拷贝 libffi DLL。

> **环境注意（本机已踩过）**：环境里 `HTTP_PROXY`/`http_proxy`、`HTTPS_PROXY`/`https_proxy` 成对存在。MSBuild 18 用大小写不敏感字典收集环境变量，遇到重复键会抛 `error MSB6001 ... System.ArgumentException: 已添加项`，外部表现是 CMake 报 `No CMAKE_CXX_COMPILER could be found`（`CompilerIdCXX.vcxproj` 编译失败），很容易误判成 CMake 或 VS 安装损坏。配置/构建前清掉重复项即可：
>
> ```bash
> env -u HTTPS_PROXY -u HTTP_PROXY -u https_proxy -u http_proxy \
>     cmake -S . -B build/msvc2026 -G "Visual Studio 18 2026" -A x64
> ```
>
> 诊断依据在 `build/<dir>/CMakeFiles/CMakeConfigureLog.yaml` 的 `message-v1` 段。本机 VS 2026 的 C++ 工具集位于 `D:\Program Files\Visual Studio Communtity 2026\VC\Tools\MSVC\14.51.36231`，另有 BuildTools 实例在 `C:\Program Files (x86)\Microsoft Visual Studio\18`；CMake 通过前者完成识别，工具集本身完好。

---

## 3. 目录结构

| 路径 | 职责 |
|------|------|
| `common/jms_core.h` | `.msrt` v2 POD 格式、opcode 集（含 FFI 扩展段）、槽编码与 **C=8 公共预算**、占位符、FFI 类型/签名解析、结构体布局、FNV-1a 哈希、Program 模型 |
| `jdk/assembler.h/.cpp` | `.msa` → `Program`；解析 `.abi` / `.ffi` / `.callback` / `.field` / `.struct`；序列化四张声明表 |
| `jdk/jms_lang.h`, `jdk/lexer.cpp`, `jdk/parser.cpp`, `jdk/codegen.cpp` | **阶段 2 `.jms` 前端**：词法（含 **10.1 `#useFFI` 指令预处理**）、递归下降 parser + AST、类型检查 + **2.7 C=8 线性扫描分配器** + IR 生成（门面 `compile_jms()`） |
| `jer/runtime.h/.cpp` | **3.2 OS 只读映射加载器**、`ReadOnlyImage`、占位符回填、`step_once()` 共享执行体（模板桩 / 3.3 服务桩同一份语义）、逻辑栈、六级内存池、4.6 Change 分派槽、**3.1 组件化 `JER` 门面** |
| `jer/ffi.h/.cpp` | 动态库层、句柄表、侧表、侵入式指针、ABI 无关内核、**桥接注册表**、libffi 调用计划/编组/闭包、**10.4 加载期静态 thunk** |
| `jer/platform.h`, `jer/native.h/.cpp` | **标准执行框架（第 11 节）**：四份 `PlatformDesc`（x64/Win64、x64/SysV、ARM64、RISC-V）、`Translator` / `Executor` / `UmpCache`（3.3/3.5/3.6）薄门面与 `ExecutionTrack`（3.7）；具体指令选择由 `jer/backends/` 插件实现 |
| `jer/backend_api.h`, `jer/backend_registry.h/.cpp`, `jer/backends/` | **JER 后端插件 ABI v1**：固定版本 C ABI + `JMS_IR_LAYOUT_TAG` / `JMS_IMAGE_LAYOUT_TAG` / `JMS_CONTEXT_LAYOUT_TAG` 三重编译期布局指纹握手；`backend_x64.cpp`（Win64+SysV）、`backend_arm64.cpp`（含 `aarch64.h`）、`backend_riscv.cpp`（显式拒绝）、`rwx.cpp`（W^X 执行） |
| `native/ffi_sample.cpp` | 导出 `Rect` / `Vec2` / 标量 / 回调 / `cpack` 对象等 C 函数的示例动态库（`extern "C"`） |
| `third_party/mingw64/` | libffi 3.8.0 头、DLL 与两套导入库 |
| `docs/` | **实现侧文档**：`STATUS_DELTA.md`（13.1/13.2 状态差异）、`PERFORMANCE_BASELINE.md`（11.4 测量边界）、`JMS_LANGUAGE_SPEC_NOTES.md`（13.4 语言说明）；均不修改白皮书 |
| `cli/main.cpp` | `build`（按扩展名分派）/ `dump` / `run`（`--engine=auto\|native\|template`、`--platform=...`）/ `native`（轨道、code_hash、static_thunks）/ `selftest` |
| `examples/*.msa` | 20 个底层 IR 示例，首行 `; EXPECT <n>`；`spec_pool.msa` / `spec_slot.msa` 专测规范协议 |
| `examples/*.jms` | 25 个阶段 2 源码示例，首行 `// EXPECT <n>`：变量 / 控制流 / 递归调用 / 短路与 `<=>` / 显式 spill（整数与浮点）/ `#useFFI` / **`@root`+`@change` / `@Lchange` / `alloc`+`[]` / 反引号字符串与 `${}` 插值 / `f32`+`f64`+`full` 算术、参数与装箱返回 / 显式数值转换 / `for-break-continue`** |
| `docs/ERRORS.md` | **诊断错误码目录**（`E0001`…`E0701`），与 `jdk/diag.h` 双向一致，由 `run_tests.py` 的 `diagnostics catalogue` 检查保证 |
| `docs/BENCHMARKS.md` | **进程内基准**（`jms bench`）的方法与首批数据；基线为 `docs/benchmarks.json` |
| `tests/bench.py` | 基准驱动：矩阵测量、线性自检（证明启动开销已排除）、`--check` 基线比较 |
| `tests/bench/asm_ratio.py`、`asm_hot.cpp`、`hot_int.jms` | **汇编相对速度**测量：同内核的手写 x86-64 基线（`idiv`，偏悲观）对比 native 轨道，给出 `T_asm/T_jms` 与 84.69% 目标的差距 |
| `tests/run_tests.py` | 57 个示例比对 + 76 项防护检查 + 双轨等价 / INV-1 机器码哈希 / `.ump` 完整性 / C=8 分配器 / 多平台拒绝 / 10.1+10.4 声明与静态 thunk 断言；`--bin <exe>` 指定被测产物 |
| `tests/mutation_check.py` | 变异测试：注入 3 处缺陷、断言回归会失败、逐字节恢复，证明测试本身有效 |
| `tests/remote/` | 免登录云端 Linux 核心验证：上传核心运行时到 gcc-head，实测 SysV 机器码 / POSIX 只读映射；`remote_check.py` + 仅远程使用的 `ffi_stub.cpp` |
| `tests/verify_ci_jobs.py` | 三条 CI job 的本地/远程等价验证入口（Linux x64 云端、ARM64 模板桩与拒绝路径、Windows MSVC） |
| `tests/review_mutation_check.py` | 源级回退验证：编译「未修复」对照二进制，确认 5 项新增防护对其修复敏感（可选运行，需要 `g++`） |
| `CMakeLists.txt` | C++17 构建、libffi 集成、`ffi_sample` 动态库、CTest `e2e` 入口 |

### 3.1 阶段 2：`.jms` 最小语言子集

> **定位声明**：白皮书 13.4 把《JMS 语言规范》列为「待编写」，13.3 第 9 条也明确「类型系统、求值顺序、并发内存模型、异常语义不在本文范围」。因此本节定义的**只是阶段 2 演示用的最小语法子集**，不是白皮书意义上的语言规范；凡子集未规定之处，一律留待正式规范，不擅自替白皮书定义语义。

**语法**（C 风格，与白皮书 4.6 的示例写法一致）：

```jms
// 期望返回值由测试脚本读取
int fact(int n) {
    if (n <= 1) { return 1; }
    return n * fact(n - 1);
}

int main() {
    int x = 5;
    bool ok = true;
    while (x > 0) { x = x - 1; }
    if (ok && (3 <=> 5) < 0) { return fact(5); }
    return 0;
}
```

| 类别 | 支持范围 |
|---|---|
| 类型 | `int`（i64）、`bool`、`float`/`f32`（IEEE-754 binary32）、`double`/`f64`（binary64）、`full`（Q64.64 定点）、`valt`（资源池条目地址）、`void`（仅返回类型） |
| `valt` | **资源池条目的一等类型**：`alloc(n)` 与反引号字符串的结果类型。`p[i]` 读写一个 8 字节条目（静态/动态下标均可），只定义 `==`/`!=`（地址同一性）；与 `int` 混用、算术、排序、`${}` 格式化一律编译期拒绝；可作参数与局部；`to_int(p)` 是唯一显式逃生口（FFI/诊断） |
| 隐式转换 | 只在浮点族内部：`f32 → f64/full`、`f64 → f32`（C 式通常算术转换）；`int` ↔ 浮点**不**隐式转换，避免静默精度变化 |
| 显式转换 | `to_int(x)`（向零截断，越界运行期报错）、`to_f64(x)`、`to_f32(x)`、`to_full(x)`；与 `alloc(n)` 同属内建，白皮书没有 cast 语法 |
| 函数 | `type name(type p, ...) { ... }`，入口必须是 `int main()`，最多 8 个参数；返回类型含 `full`（以 16 字节池块装箱返回，调用方解箱并释放） |
| 语句 | `type v = expr;`、`v = expr;`、`return [expr];`、`if (...) {...} [else if (...) {...}] [else {...}]`、`while (...) {...}`、`for (init; cond; update) {...}`、`break;`、`continue;`、`{ ... }` 嵌套块、`expr;`；分支体必须带 `{}` |
| 表达式 | 十进制/`0x` 整数、`1.5`（f64）、`1.5f`（f32）、`1.5full` 字面量、`true`/`false`、反引号字符串与 `${}` 插值（均为 `valt`）、`alloc(n)` 返回 `valt` 与 `p[i]`、`len(s)`、`print`/`println`、`len(s)`、`print`/`println`、`f[tag(n)](...)` 分派、变量、调用、`()`、一元 `-` `!`、二元 `+ - * / %`、移位 `<< >>`、比较 `== != < > <= >=`、`<=>`（三路比较，返回 int）、`&&` `\|\|` |
| 优先级 | `\|\|` < `&&` < 比较 < `<< >>` < `+ -` < `* / %` < 一元 < 原子（`<=>` 与其余比较同级） |
| 声明 | 函数注解 `@root` / `@change` / `@Lchange` 与 `~> [tag(n), {binding}]` 契约；`#useFFI` / `#ffi` / `#extern` / `#field` / `#struct` / `#callback` 编译期指令 |
| 注释 | `//` 行注释、`/* ... */` 块注释 |
| 作用域 | 与 C 一致：每个 `{}`、`if`/`else if`/`else` 分支、`while` 体、`for` 体（连 init/update）各是一个作用域；内层可遮蔽外层，退出即恢复。名字解析全在编译期完成，运行时零开销 |

**类型检查**在代码生成过程中一次完成：未声明变量、参数个数/类型不符、条件不是 `bool`、`void` 函数返回值、非 `void` 函数的每条路径都可能不返回、初始化/赋值类型不符、重复函数与同一作用域内的重复变量、超过 8 个参数、表达式超出临时寄存器预算——全部在**编译期**拒绝，不会留到解释执行阶段。

**诊断格式**（P0 起）：每条前端错误都是

```
build/app.jms:2:16: error[E0103]: duplicate variable 'x' in this scope
      int x = 1; int x = 2;
                 ^
```

即 `文件:行:列` + 稳定错误码 + 该行源码与 `^` 指示（制表符按 4 列展开）。
表达式/语句级诊断用节点**起始列**；函数级事实（重复函数、缺 `main`、
`#extern` 签名）回落到第 1 列。错误码目录见 `docs/ERRORS.md`，与 `jdk/diag.h`
双向一致并由 `run_tests.py` 的 `diagnostics catalogue` 检查。

**编译策略**（严格对应白皮书，且不做任何优化，遵守 INV-1）：

- **2.7 公共寄存器预算**：`C = 8`，`r0..r7` 既是调用参数窗口也是表达式窗口，**所有局部变量都显式存放在帧槽**，通过 `IR_SPILL` / `IR_RELOAD` 读写。二元表达式求值前先把左值显式 spill，所以嵌套调用不会覆盖仍然存活的左操作数；浮点/`full` 运算把结果写回左操作数寄存器（所有浮点 opcode 都先读两个源操作数再写结果），使 128 位的 `full` 比较也能在 `C = 8` 内完成。没有隐式寄存器分配，也没有需要推迟到加载期的映射决策；预算耗尽在编译期报错，而不是悄悄溢出。
- **2.3 / 3.4**：`.jms` 生成的仍是同一套平台无关槽号 IR，与 `.msa` 汇编走同一个 `Program` 模型和 `write_msrt()`；`.msrt` 格式一个字节都没变。
- **6.5 短路裁剪**：`&&` / `||` 被折叠成条件分支（`BRANCH_FALSE` / `BRANCH_TRUE` + 合并标签），**不发射任何逻辑栈指令**。`core_logic.jms` 用 `false && (10/0)` 与 `true || (10/0)` 验证：一旦短路失效就会触发除零错误。
- **附录 A `<=>`**：直接编译为 `IR_CMP`（返回 -1/0/1）；其余六种关系由 `CMP` + `AND`/`XOR` 推导，未新增 opcode。
- **调用编组**：参数逐个求值后立即 `SPILL` 到帧槽，再依次 `RELOAD` 到 `r0..r(n-1)`，最后 `IR_CALL`。这样嵌套调用（如 `n * fact(n - 1)`）不会覆盖 `r8..r15` 中仍然存活的临时值。

**有意省略**（最小子集之外）：结构体/联合/泛型/模板、全局变量与常量、类型推导、引用与指针语法（指针只经 FFI 句柄暴露）、`int` ↔ 浮点的隐式转换，以及一切编译期优化（常量折叠、内联、DCE 都未启用，故 `10 / 0` 会真的生成 `DIV`；唯一例外是 `@change` 的常量 tag 折叠，见第 4 节）。

**遗留边界**：① 有符号整数溢出仍是 UB，与上一次审查修复的 `DIV`/`MOD` 同族，需《语言规范》先定义溢出语义；② 「缺 return」检查是**保守**的：只把 `return` 与两支都必然返回的 `if/else` 认作终止，`while (true) { ... }` 这类不写 `return` 的函数会被拒绝，需显式补一个；③ 8 个寄存器是硬上限，深层嵌套表达式需手工拆分；④ 浮点除法检查除零（`f64`/`f32` 各一条），`0.0/0.0` 按错误处理而不是产生 NaN；⑤ `full` 的 128 位乘法/除法依赖 64 位 limb 与 `long double` 归一化，溢出仍是静默回绕，未定义饱和/抛错语义；⑥ `full` 作返回类型时每次调用有一次 16 字节池分配 + 两次 `LOAD`，是「无 128 位返回约定」的代价，不是最优解；⑦ 插值只支持标量（`int`/`bool`/`f32`/`f64`/`full`），`valt` 没有文本形式（先 `p[i]` 取值）；⑧ `valt` 目前以 64 位池句柄承载，**直接地址化**（块头 + 边界检查 + pin 规则）排在 P2，是达到汇编 84.69% 的必要条件之一。

---

## 4. 与白皮书章节的对应

| 实现 | 白皮书 | 完成度 |
|------|--------|--------|
| `.msrt` v2 二进制布局、哈希、扩展段标志位 | 2.1 / 附录 B | 完整实现 |
| opcode 集（数据移动 / 算术 / 位运算 / 比较 / 控制流 / 短路 / 池 / 逻辑栈 / FFI / 桥接扩展 / NOP） | 2.2 | 全部实现 |
| 虚拟寄存器 = 平台无关槽号，类别仅作提示；C=8 预算 + 加载期 `phys_of_slot` 映射 | 2.3 / 2.7 / 3.4 | 完整实现（GPR 驻留发射） |
| 占位符：文件级表、绝对偏移、RS_LOAD 回填 | 2.4 / 3.2 | 实现 RS_LOAD / RS_FIRST_CALL；RS_RUNTIME 仅登记不回填 |
| `POOL_ALLOC` 级别提示 | 2.5 / 5.1 | 六级池 + 逐级降级链，`POOL_EVAL` 返回实际落位级别 |
| 加载器校验（magic / version / hash / 边界 / 段顺序）、OS 只读映射、work 副本 | 3.2 / INV-2 | 完整实现，映像由 OS 只读页映射 |
| 加载期确定性翻译 + RW→RX 机器码执行 | 3.3 / 3.5 | **全 opcode 发射**（内联 + 3.3 服务桩，第 11/12 节）；22/22 入口 `TRACK_TRANSLATED` |
| `PlatformDesc` / `map_register` / `.ump` / `ExecutionTrack` | 3.4 / 3.6 / 3.7 | **已实现**（第 11 节） |
| Change 主表 + 分派槽 | 4.2 / 4.4 / 4.6 | 主表 + 运行期可写槽；无附表/卸载 |
| 逻辑栈、短路标志、子表达式作用域帧 | 6.1–6.4 | 完整实现（含溢出/下溢检查） |
| 短路标记 = 写布尔常量 + 跳合并标签 | 3.3 修正 / 6.5–6.6 | 完整实现 |
| `IntrusivePtr`（成员地址 + FieldInfo → 反推对象基址） | 7.1 / 7.2 | 完整实现 |
| 句柄表（ID → target、ref_count、`on_migrate`） | 7.3 | 完整实现 |
| 2-ABI + 侧表（C 布局零改动，JMS 元数据外置） | 8.1 / 8.4 | 完整实现；C 侧 `rect_check_layout` / `packed_check_layout` 实证 |
| `JmsKernel`（只见桥接给出的地址、宽度与不透明调用计划） | 8.3 / INV-3 | 完整实现 |
| 桥接注册表 + 桥接强制性（未知 ABI 拒绝访问） | 9.1 / 9.2 | **两个真实桥接** `c` / `cpack`；有防护用例 |
| `.abi` / `.ffi` / `.callback` / `.field` / `.struct` 声明 + 加载期符号解析 | 10.1 / 10.2 | 完整实现；库路径平台无关 |
| 标量/结构体编组、反向回调 | 10.3 | **libffi 通用编组**：11 种标量、最多 16 参数、结构体按值与返回、`ffi_closure` 回调 |
| retain / release 边界、异常翻译 | 10.4 / 7.2 | 引用计数 + ABI 侧 `jms_release`；`jms_last_error` → JMS 异常；回调异常不穿越 C 栈 |
| `JER` 门面（`init` / `execute`） | 3.1 | 简化版 |
| `.jms` 源码前端：词法 / 语法 / 类型检查 / IR 生成 | 13.2 阶段 2 / 1.3 | **本版新增**；产出与 `.msa` 相同的 `.msrt` |
| 显式帧槽与公共预算 C=8 | 2.7 | 原型覆盖：变量全走 `SPILL`/`RELOAD`，预算上限编译期强制 |
| 短路折叠为条件分支 | 6.5 | 原型覆盖：`&&`/`\|\|` 不发射逻辑栈指令 |
| `<=>` 三路比较 | 附录 A | 原型覆盖：直接编译为 `IR_CMP` |
| 分派槽协议（主表定长冻结 / 槽可写 / 注册卸载 / 不扩容） | 4.6 | **本轮补齐**：`ChangeTable` 三层结构 + C++ 协议自检 |
| RS_RUNTIME 占位符只绑槽、不写 IR | 2.8 / 4.6 | **本轮补齐**：`RuntimeSlotSpec` + `spec_slot.msa` |
| 六级驻留/局部性池与降级链 | 5.1 | **本轮补齐**：`LevelStat` + `try_alloc` + 实际落位 `POOL_EVAL` |
| 运行期映像不可变的可检验守卫 | INV-2 / 2.8 | **本轮补齐**：`JER::verify_image_immutable()` |

---

## 5. 执行框架的语义约定

**寄存器 / 槽**：`r0..r15` 编码为 `类别<<4 | 槽号`（默认算数类，`lN` 为逻辑栈类）。解释器只用低 4 位作为 `regs[]` 下标，高 4 位忽略——与白皮书 3.4「类别不参与槽分配」一致。公开预算 `C=8` 在解释执行时**不强制**，因为不存在物理寄存器压力；`IR_SPILL` / `IR_RELOAD` 仍可用，写入独立帧槽数组。

**操作数解释表**（二进制 IR 中没有类型标记，完全依赖 opcode 语义）：

| 指令 | `dst` | `src1` | `src2` | `imm` |
|------|-------|--------|--------|-------|
| `MOV_IMM` / `MOV_IMM64` | 寄存器 | — | — | 立即数 |
| `ADD` / `SUB` / `CMP` 等 | 寄存器 | 寄存器 | 寄存器 | — |
| `LOAD` / `STORE` | 寄存器 / — | 基址句柄寄存器 | 值寄存器（STORE） | 字节偏移 |
| `BRANCH_TRUE/FALSE` | — | 条件寄存器 | — | 指令索引 |
| `CALL` / `DISPATCH` | 返回值槽 | 数值 dispatch_index（DISPATCH） | — | 目标函数索引 |
| `POOL_ALLOC` | 句柄槽 | **数值** 级别提示 | — | 分配字节数 |
| `SC_TRUE/SC_FALSE` | 结果槽 | — | — | 合并标签指令索引 |
| `FFI_CALL` | 返回值槽 | **数值** 参数个数 | — | 符号索引；参数取 `r0..r(n-1)` |
| `PTR_BIND` / `PTR_FIELD` | 句柄/结果槽 | 成员地址或句柄寄存器 | — | 字段索引 |
| `PTR_STORE` / `PTR_QUERY` / `PTR_RELEASE` | —（QUERY 为结果槽） | 句柄寄存器 | 值寄存器（STORE） | 字段索引 / 查询类型 |
| `FFI_CLOSURE` | trampoline 地址 | **数值** JMS 函数索引 | — | 回调签名索引 |
| `FFI_CB_FREE` / `FFI_BOX_FREE` | — | trampoline / box 寄存器 | — | — |
| `FFI_BOX` | box 句柄 | — | — | 结构体声明索引 |
| `FFI_BOX_SET` / `FFI_BOX_GET` | 结果槽（GET） | box 寄存器 | 值寄存器（SET） | **数值** 结构体内字段序号 |

`dump` 对数值型 `src1` 显示为 `#n`。汇编文本里 `FFI_CALL` / `PTR_*` / `FFI_BOX` / `FFI_CLOSURE` 的 `imm` 可直接写符号名、字段名、结构体名或回调名，汇编器第二遍解析时换成索引。

**调用**：`CALL` / `DISPATCH` 复制当前 `regs` 到新帧（按值传参），返回时只把 `RET` 的单个值写回调用帧的 `dst` 槽。调用栈上限 512 帧，单步上限 1000 万步。反向回调进入一个**新的 Interpreter 实例**，因此外部 C → JMS → 外部 C 的重入不会破坏调用方帧与逻辑栈。

**短路标记**：`SC_TRUE/SC_FALSE` 写 1/0 后跳到合并标签，**不是函数返回**（白皮书 3.3 的修正）。

**占位符与 INV-2**：`?PH_IMM(99)` 在 `.msrt` 中把 `imm` 留 0 并生成一条 `MsrtPlaceholderRecord`。加载器校验 offset 合法性后，**只把值写进 work 副本**，原始 `raw` 映像从不修改。篡改任一字节会因 FNV-1a 校验失败被拒绝。FFI 符号地址同理：`.msrt` 只存符号名与签名，地址在加载期由桥接层解析，绝不写回 IR。

### 5.1 什么才是「真正的桥接」

上一版的桥接是**假的**：`AbiBridge::get_field` 只算出一个地址，内核随后仍用声明里的 `f->offset` 自己读内存；调用则靠 `Fn0..Fn4` 四个静态函数指针 thunk，只支持 4 个整数/指针参数，`f64` 直接拒绝。桥接层既没有决定物理寻址，也没有参与值编码，更无法表达浮点或结构体。

这一版把三件事彻底交给桥接与 libffi：

```
.msa: .abi cpack ffi_sample / .field cpack h 5 4 i32 / .ffi cpack vec_add $Vec2(...)
              │
JDK ── 四张声明表（编译期事实，随 .msrt 分发，受哈希保护）
              │
JER 加载 ── 桥接注册表 → os_dlopen → os_dlsym → ffi_prep_cif（调用计划）
              │
解释执行 ── FFI_CALL / PTR_* / FFI_BOX_* / FFI_CLOSURE
              │
   ┌──────────┴──────────┐
   │ BridgeOps（寻址 + 值编解码 + ABI + 生命周期 + 异常） │
   └──────────┬──────────┘
              │ 只交出 (地址, 宽度) 或 (cif, fn, ret, avalue)
   ┌──────────┴──────────┐
   │ JmsKernel（ABI 无关；INV-3）→ libffi ffi_call / ffi_closure │
   └─────────────────────┘
```

- **内核不再知道字段名或偏移**：`read_field` 只调用 `bridge.get_field(object, field)` 得到地址，然后 `JmsKernel::load(addr, 0, width, raw)`；值转换由 `bridge.to_jms` 完成。内核对布局零知识。
- **两个真实桥接**：`c`（自然对齐 + 本机小端标量）与 `cpack`（`pack(1)` 布局 + 大端整数字段）。`examples/ffi_bridge.msa` 对**同一 4 字节**分别用两个桥接读取：`cpack` 得到 `3`，`c` 得到 `50331648`；写入也按各自编码。`ffi_bridge` 还有 `packed_check_layout` 证明 C 侧布局未被插入对象头。
- **调用编组由 libffi 完成**：`ffi_prep_cif` 在加载期一次性准备调用计划，`ffi_call` 执行；支持 `void/i8/u8/i16/u16/i32/u32/i64/u64/f32/f64/ptr/$Struct` 与最多 16 个参数。JMS 寄存器只存 `int64_t` 位模式（浮点是 IEEE-754 位），解释器本身仍是纯整数。
- **结构体按值双向流动**：`.struct c Vec2 natural f64:x f64:y` 生成 `ffi_type(FFI_TYPE_STRUCT)`；`FFI_BOX*` 在 JMS 侧提供 box 句柄，桥接在 ABI 边界解析为真实缓冲区；结构体返回自动创建新 box。natural 布局会与 libffi 计算出的 `size/alignment` 校验，不一致直接拒绝；packed 布局改用字节数组 `ffi_type` 表达。
- **反向桥接**：`.callback` + `FFI_CLOSURE` 用 `ffi_closure_alloc` / `ffi_prep_closure_loc` 生成 trampoline，外部 C 调用时经 trampoline 进入 JMS 函数。`examples/ffi_callback.msa` 覆盖整数与 `f64` 两种回调。C++ 异常在 trampoline 内被捕获并转成 JMS 错误，**绝不穿越 libffi 的汇编栈**。
- **异常翻译与生命周期**：桥接自动解析 `jms_last_error` / `jms_release` / `jms_retain` 钩子；每次外部调用后检查错误码并转成 `JmsError`，`PTR_RELEASE` 归零时经 libffi 调用 ABI 侧释放函数。
- **侵入式指针 / 句柄 / 侧表保持不变**：`PTR_BIND` 收到成员地址（示例用偏移 4 或 5 的成员），反推对象基址；JMS 侧只存 `0x4000_…` 句柄 ID；结构体 box 用独立的 `0x5000_…` 编号空间；`PTR_QUERY ..., 4` 返回拥有该对象的桥接 id。

### 5.2 已知边界

- 结构体最大 `FFI_MAX_STRUCT_SIZE`（`common/jms_core.h`，当前 256 B）；加载器的布局校验与 `FfiRuntime::call` 的固定对齐返回缓冲共用这一个常量，放宽上限时两处必须同步修改。
- 回调签名不支持结构体参数或结构体返回（trampoline 只做标量编解码）。
- 回调的 `ptr` 参数以裸地址传给 JMS，不自动句柄化。
- `cpack` 与 `c` 在 Windows x64 共享同一个调用约定（`FFI_DEFAULT_ABI`）；两者的差异体现在**字段布局与值编码**，而非寄存器规则。
- `.msrt` 的四张声明表全部追加在文件尾，旧解析器读到自己认识的段落即停止，向后兼容；`flags.bit4/bit5` 指示新增的 struct / callback 段。

---

## 6. 实现过程中发现的规范缺口

这些是实现倒逼出来的、白皮书 v1.1 未覆盖或需澄清之处，建议纳入 v1.2：

1. **Change 主表缺少持久化段落**。附录 B 没有携带编译期确定的 `(owner, dispatch_index, impl)` 绑定。本实现用 `flags.bit2` 追加 **ChangeDeclTable**，旧解析器读到文件尾自然忽略。
2. **操作数解释表缺失**。2.2 只列 opcode 与注释，`src1` 在 `POOL_ALLOC` / `DISPATCH` / `FFI_CALL` / `FFI_CLOSURE` 中是数值，在其他指令中是寄存器编码；二进制里没有标记区分。建议把第 5 节的表写进 2.2。
3. **FFI 声明缺少持久化段落**。10.2 直接遍历 `abi_decls`，但附录 B 的 `AbiDecl` 只有 ABI 名与库名，没有符号名/签名/字段偏移。本实现用 `flags.bit3` 追加 **FfiDeclTable**。
4. **结构体与回调声明同样需要持久化**（本次新增）。真实桥接还要求 `.msrt` 携带结构体布局（字段类型/偏移/size/align）与回调签名，否则加载期无法构造 `ffi_type` 与 `ffi_closure`。本实现追加 `flags.bit4` **StructTable** 与 `flags.bit5` **CallbackTable**。建议 v1.2 在附录 B 补齐这两段，并明确「符号地址、`ffi_cif`、闭包代码地址都属于平台映射，不得进入 IR」。
5. **7.3「外部 ABI 只拿到 id」在 C ABI 下需要澄清**。C 函数无法把 ID 当指针用；本实现的折衷是「JMS 侧只持 ID、边界解析为临时裸地址」，长期持有该指针仍不受保护。建议 v1.2 区分「JMS 侧句柄化」与「跨 ABI 传参时的临时地址」。
6. **桥接职责边界需写死**。8.3 的「ABI 无关内核」在实践中容易被写成「内核照声明偏移读内存」（本实现上一版就是这样），那会让 9.2 的桥接强制性形同虚设。建议 v1.2 明确规定：字段名/偏移/值编码的转换只能发生在桥接层，内核只接受桥接给出的地址与宽度。

---

## 7. 有意省略（不是遗漏）

| 类别 | 省略内容 | 白皮书 |
|------|----------|--------|
| 代码生成 | ARM64 / RISC-V / CC_SYSV 的 emit 规则、跨函数机器码 `CALL` 与帧切换（其余 3.3/3.4/3.5/3.6 均已补齐，见第 12 节） | 3.3 / 3.4 |
| 编译期优化 | 内联、常量传播、逃逸分析、DCE、循环展开（**2.7 的 C=8 预算分配器已补齐**） | 2.6 |
| Change | 附表与 Mod 注册/卸载、tag 分层 Seq 管理器、命名空间、RS_RUNTIME 槽绑定完整协议 | 4.3 / 4.6 后半 / 4.8 |
| 内存池 | 评定值、2-Base、Token、GC 迁移、引用完备性与安全点（**六级池与降级链已按 5.1 补齐**，见第 10 节） | 5.2–5.7 |
| FFI 剩余边界 | 变长参数、union / 嵌套结构体 / 位域、回调返回结构体、不同调用约定（stdcall 等）的真实桥接、跨线程附加、外部长期持有裸指针的保护、结构体 > 256 B | 10.3 / 10.4 |
| 语言与工具 | **完整**类型系统（阶段 2 只做 `int`/`bool`/`void` 最小检查）、字符串/浮点/数组/结构体、`for`/`break`、注解与模板、异常语义、并发内存模型、调试器、多平台后端、性能验证报告 | 13.4 / 11.4 |
| 阶段 2 前端 | `#useFFI` 源码声明与 FFI 类型标注、全局变量、嵌套块作用域、控制流可达性分析、自动 spill 分配器 | 10.1 / 13.2 后续 |

`IR_POOL_EVAL` 目前只返回块的级别。`.abi` 若只被声明、未被任何符号/字段/结构体/回调引用，运行时登记但不打开动态库（保持声明型映像在任何平台都能加载）。

---

## 8. 验证结果

两套工具链、三条验证入口均通过：

```
# 1) MSVC 2026 / CMake 产物
$ python tests/run_tests.py --bin build/msvc2026/jms.exe
70 examples + 84 guards passed.
  .jms : core_vars=42  core_control=45  core_calls=120  core_logic=4  core_spill=55
         ffi_source=28  lang_change=11  lang_lchange=102  lang_array=42
         lang_string=1  lang_dynindex=32  lang_f64=1  lang_f32=1  lang_for=25
         lang_full=1  lang_f64_arith=1  lang_interp=1  lang_interp_scalar=1
         lang_scope=12  lang_scope2=1  lang_mpit=1  lang_float_params=1
         lang_float_spill=1  lang_full_return=1  lang_convert=1
  .msa : abi_decl=5  arith=42  call_change=20  ffi_bridge=1  ffi_callback=1
         ffi_cb_struct=1  ffi_intrusive=1  ffi_layout=1  ffi_marshal=1
         ffi_struct=1  ffi_variadic=1  handle_bridge=1  logic_stack=1
         loop=45  numeric_edges=1  placeholder=99  pool=1234  short_circuit=0
         spec_pool=1  spec_slot=6

# 2) CTest（MSVC 2026, Release）
$ ctest --test-dir build/msvc2026 -C Release --output-on-failure
1/1 Test #1: e2e ... Passed    100% tests passed

# 3) MinGW g++ 11.5 产物：同样的 70 examples + 84 guards passed

# 4) 进程内基准（一次加载、N 次执行，排除 50 ms 启动开销）
$ jms bench build/core_calls.msrt --engine=template --iters=200 --warmup=10
$ python tests/bench.py --bin build/jms.exe --check      # 与基线比较 ±3x

# 5) 多核：6 个线程各持一个引擎并发跑同一映像
$ jms stress build/core_calls.msrt --threads=6 --iters=5
threads=6 iters=5 expect=120 ok=6/6 failures=0

# 6) 汇编相对速度（84.69% 目标）
$ python tests/bench/asm_ratio.py --bin build/jms.exe
T_asm/T_jms = 0.864    (target >= 0.8469)      # 达标；热循环 ~12 条机器指令
```

66 项防护 = selftest（libffi 整数/浮点自检 + **4.6 分派槽 / 5.1 六级池 / INV-2 映像守卫的 C++ 断言**）、`--trace`、损坏映像拒绝、10 项 FFI/整数边界防护、2 项 `os_dlopen` 检查、**35 项 `.jms` 前端诊断**（含 3 项 `#useFFI` 指令负例、4 项浮点/移位类型规则、4 项转换与可达性规则、3 项作用域规则、6 项 `valt` 类型规则）、3 项 IR 结构断言、2 项规范符合性断言、**2.7 C=8 分配器断言**（深表达式 `1+…+11=66` 靠显式 spill 完成、无 slot ≥ 8、双轨一致），以及 **5 项标准框架断言**（45 个示例双轨等价 + 机器码哈希、`.ump` 完整性、INV-1 平台描述符确定性、2 个无发射器后端明确 `TRACK_UNRESOLVED`、10.1/10.4 声明表与加载期静态 thunk）。`examples/numeric_edges.msa` 锁定算术右移与 `INT64_MIN` 常规除法/取模结果；`spec_pool.msa` / `spec_slot.msa` 锁定降级链与分派槽绑定。

**阶段 2 专项实证**：6 个 `.jms` 映像由 g++ 与 MSVC 分别编译后**逐字节相同**（464 / 1264 / 959 / 2560 / 1560 / 859 B），说明 `#useFFI` 预处理、词法、AST、类型检查与 C=8 分配器不依赖宿主编译器；同一段 `0..9` 循环用 `.msa`（`loop.msa`）与 `.jms`（`core_control.jms`）分别编写，都返回 `result = 45`。`core_spill.msrt` 的 dump 显示 `regs=8` 与显式 `SPILL`/`RELOAD`，证实 2.7 的公共预算真的落地。`core_logic.msrt` 里确实存在 **2 条 `DIV`**（对应两处 `10/0`，前端不做常量折叠），但运行返回 4 而非除零错误——短路裁剪确实生效，而不是把危险表达式优化掉了。

**本轮最强实证**：45 个示例的入口函数全部进入 `TRACK_TRANSLATED`，`--engine=native` 与 `--engine=template` 结果逐条相同；8 个映像（含 `ffi_source.jms`）由两套编译器分别翻译出的**机器码哈希也逐字节相同**（例如 `arith` 128 B、`ffi_source` 859 B 映像的 `code_hash`），证明发射结果只由 IR + `PlatformDesc` 决定。

构建本身：MSVC `/W4` 零警告，g++ `-Wall -Wextra` 零警告。

**跨编译器一致性**（对白皮书「编译器无关运行时」的最小实证）：

| 场景 | 结果 |
|------|------|
| `ffi_struct` / `ffi_callback` / `ffi_bridge` / `ffi_marshal` 四种映像由 g++ 与 MSVC 分别生成 | 976 / 751 / 1692 / 1275 B，**全部逐字节相同** |
| MinGW 运行时 + **MSVC 编译的** `ffi_sample.dll` | 四个新示例全部 `result = 1`（含结构体按值、反向回调、`f64`） |
| MSVC 运行时 + **MinGW 编译的** `ffi_sample.dll` | 四个新示例全部 `result = 1` |
| 旧基线 `call_change.msrt` / `ffi_intrusive.msrt` | 仍然通过，格式改动向后兼容 |

说明 `#pragma pack(1)` 的 POD 布局、FNV-1a 哈希、占位符、四张声明表的序列化在两种编译器下无分歧；Windows x64 的结构体传参约定在 MinGW 与 MSVC 之间一致，libffi 的 `ffi_type` / `ffi_closure` 编组可跨编译器互操作。

`tests/run_tests.py` 对每个示例依次执行 `build → dump → run`，用 `; EXPECT <n>` 比对返回值，并检查 dump 的哈希校验、`--trace` 日志、篡改字节后的拒绝行为与各 FFI 边界防护；动态库缺失时会就地编译，libffi DLL 缺失时自动拷贝。

### 8.1 测试本身是否有效（变异测试）

「全绿」不等于测试有效。`tests/mutation_check.py` 会故意注入三处缺陷、要求回归如实报错，再逐字节恢复所有被改动的文件：

```
$ python tests/mutation_check.py
9/9 mutation checks passed.
```

| 注入的缺陷 | 必须被检出的结果 |
|---|---|
| 把 `arith.msa` 的 `; EXPECT 42` 改成 43 | 回归退出码非零，并输出 `expected 43, got 42` |
| 把 C 库 `mul_f64` 改成 `a*b + 1.0` 并重编译 DLL | `ffi_marshal` 的 `result` 由 1 变 0 —— 证明 libffi 真的进入了外部 C 代码，而非解释器内建模拟 |
| 临时移走 `ffi_sample.dll` | 运行时报 `cannot open abi library` 并非零退出 |

每项恢复后都再跑一次确认回到绿色，最后用 SHA-256 校验 `arith.msa` 与 DLL 与注入前完全一致。可用 `--suite-bin` / `--ffi-bin` 指定被测产物；需要 `g++` 编译突变的 C 库。

**2026-11-14 干净复验**：在全新目录重新配置与构建（不复用任何增量缓存），MSVC 2026 `/W4` 与 g++ `-Wall -Wextra` 均零警告；两份新产物各跑出 `13 examples + 10 guards passed`，新构建树 CTest `1/1 Passed`，6 个 `.msrt`（含结构体/回调声明）跨编译器逐字节相同，C 库双向互操作 10/10 `result = 1`；变异验证 9/9。（此段为审查修复前的历史基线，修复后的数字见本节开头。）

### 8.2 代码审查修复与遗留边界

一轮外部代码审查指出 9 项问题，逐条对照源码后全部处理（其中 3 项结论按实际情况修正）：

| 项 | 位置 | 改动 |
|---|---|---|
| `INT64_MIN / -1` UB | `jer/runtime.cpp` `IR_DIV` / `IR_MOD` | 两处都先取 `a`、`b`，零除检查后显式拒绝 `a == kInt64Min && b == -1`，抛 `integer overflow in division` / `modulo` |
| 裸 `struct` 类型 | `common/jms_core.h` `parse_ffi_typeref` | 类型名循环跳过 `FFI_STRUCT`，对 `struct` 单独抛 `bare 'struct' ... use $Name` |
| 库名重复追加后缀 | `jer/ffi.cpp` `os_dlopen` | 用 `has_library_extension()`（只看最后路径分量）替代 `name.find('.')`；带扩展名时不再生成 `foo.dll.dll`。同时通过可选 `attempted` 参数把候选路径写进加载失败信息 |
| 高频 `ffi_prep_cif` | `jer/ffi.cpp` `Impl::HookPlan` | `jms_last_error` 与 `jms_release` 的调用计划改为 `Impl` 内缓存，只准备一次 |
| 256 B 隐式耦合 | `common/jms_core.h` + `jer/runtime.cpp` + `jer/ffi.cpp` | 提取 `FFI_MAX_STRUCT_SIZE`，加载器校验与返回缓冲共用 |
| 负整数 `ptr` 值 | `jer/ffi.cpp` `resolve_ptr_arg` | 非句柄/非 box 且 `v < 0` 时抛明确错误，不再把 `0xFFFF…` 交给外部 C |
| `IR_SHR` 实现定义行为 | `jer/runtime.cpp` `IR_SHR` | 显式拼写算术右移 `a >= 0 ? (a >> n) : ~((~a) >> n)` |
| `abi_at` const 正确性 | `jer/ffi.cpp` `Impl` | 所有调用点都只读，直接把 `abi_at` 改为 const 成员函数并让两个钩子接受 `const AbiBridge&`，无需重载 |
| 无 `g++` 的测试环境 | `tests/run_tests.py` `ensure_ffi_library` | 已有「DLL 存在即跳过编译」短路；补上「DLL 存在但源码更新、又没有编译器」时复用预构建 DLL 并打印警告 |

**与审查结论的三点差异**：① 裸 `struct` 并不会导致后续崩溃——汇编器的 `check_signature` 已有防线，实际只是报出误导性的 `unknown struct ''`，修复价值在于错误信息与检查时机；② 把 `ffi_cif` 放进 `ffi.h` 的 `AbiBridge` 会破坏 pimpl 分层（该头文件刻意不暴露 libffi 类型），故缓存放在 `Impl` 内；且审查给的示例里 `ffi_type* at[1]` 是栈上局部数组，而 `ffi_prep_cif` **只保存 `atypes` 指针**，缓存后会悬空 —— 本实现把数组收进 `HookPlan`；③ `os_dlopen` 原本没有失败日志，重复后缀的代价只是一次多余的 `LoadLibrary`，现在才真正有了可观测的诊断。

**新增防护的有效性**：`tests/review_mutation_check.py` 会做一次源级回退验证——只在 `build/_mutsrc/` 里改动**副本**，把上述修复临时撤销后编译出对照二进制，5 项新防护全部如实失效：`5/5 new guards are sensitive to their fix`。其中 `INT64_MIN / -1` 与负指针两项在回退版上会直接让进程崩溃，因此对照检查改为静态比对回退源码，不执行崩溃程序。正式源码全程未改动，临时目录与对照二进制在结束时自动清理。单独运行：`python tests/review_mutation_check.py`（需要 `g++`）。

**修复后仍需注意的边界**：

- `IR_ADD` / `IR_SUB` / `IR_MUL` / `IR_NEG` 的**有符号整数溢出仍是 UB**（与本次修的 DIV/MOD 同族）。没有顺手改成 wrap，是因为「溢出该回绕、抛错还是饱和」属于语言语义决策，需要《语言规范》先定义；阶段 2 的 `.jms` 前端同样沿用解释器现状，**未**为此插入运行时检查。
- `resolve_ptr_arg` 现在把**所有负值**当错误。若外部返回一个第 63 位为 1 的高位地址（在 JMS 槽里表现为负整数），再传回 FFI 会被拒绝；当前 Windows x64 用户态地址不受影响。
- `HookPlan` 缓存无同步保护。`FfiRuntime` 目前由单个解释器独占；若将来引入多线程共享，`prepare_hook` 的 `ready` 检查需要原子化或改为加载期一次性准备。
- `os_dlopen` 用 `std::filesystem::path::has_extension()` 判断扩展名，`libfoo.so.3` 这类带版本号的 SONAME 会被当成「已有扩展名」而不追加平台后缀，需显式写出全名。
- `attempted` 诊断字符串包含 exe 目录绝对路径，会进入异常信息；若对外暴露错误文本，注意路径泄露。
- 结构体上限仍是 256 B，`FFI_MAX_STRUCT_SIZE` 放宽时必须同步 `load_msrt` 的校验与 `retbuf`，否则 `memcpy` 会越界。

---

## 9. 下一步建议

**P0（作用域纠偏 / 诊断升级 / 进程内基准）已完成**，下一期是 P1：字符串成为一等类型 + `print`/IO + 多文件编译；再下一期 P2：内联浮点与 `LOAD/STORE`（`docs/BENCHMARKS.md` 已用数据指出这两处是 native 变慢的主因）。路线与决策点见 `docs/ROADMAP.md`。

已完成：`#useFFI`、C=8 分配器、全 opcode 翻译、GPR 映射、OS 只读映射、多平台描述符、INV-4 阶段 3 池机制、7.3 `handle` 桥接、跨函数 `CALL` 内联、10.3 FFI 剩余边界、SysV 发射器 + **远程 Linux 实测**（见第 12 节）；四类浮点（`f32` / `f64` / Q64.64 `full` 与取负、比较）、`full` 装箱返回、显式数值转换与标量插值也已完成。剩下的工作：

1. **参数标定**：5.2/5.3/5.6 的 `k_*`、`K_2BASE`、`K_SPACE`、δ 与阈值仍是白皮书给的初始估计，缺 11.4 的灵敏度分析与自动标定。
2. **3.3 服务桩的剩余项**：`DISPATCH`、池、FFI 仍走 3.3 服务调用桩（跨函数 `CALL` 已是 rel32 + 帧分层）。
3. **ARM64 / RISC-V emit 规则**：只有描述符并被明确拒绝；需要各自的指令选择器，并配 ARM64 云 runner 实测（workflow 已备）。
4. **前端语义完善**：结构体/联合/泛型、全局常量、`full` 的溢出语义；`for/break/continue`、`f64`/`f32`/`full` 字面量与算术、位模式浮点专用 IR、`${}` 标量插值、嵌套块作用域、动态下标、`else if`、缺 `return` 的可达性检查、`to_int`/`to_f64`/`to_f32`/`to_full` 显式转换均已完成。
5. **按 11.4 产出性能验证报告**、按 13.4 编写《JMS 语言规范》；实现侧已有 `docs/BENCHMARKS.md`（进程内数据）、`docs/PERFORMANCE_BASELINE.md`（方法与边界）、`docs/JMS_LANGUAGE_SPEC_NOTES.md` 与 `docs/STATUS_DELTA.md`，是否出 v1.2 由规范侧决定。
6. **收编私有扩展**：`flags.bit2..bit5`、16 B `MsrtFfiCallbackRecord`（`target_func`）、`FFI_HANDLE=13`、`type:name@offset`，需由规范裁决。

---

## 10. 规范符合性矩阵（以白皮书 v1.1 为准）

> **本节的立场**：规范是准绳。凡实现与规范不一致，先改程序；改不动的如实列为偏离，**绝不通过改写白皮书条款来把实现现状合法化**。本节写在实现侧，白皮书 `JMS_技术白皮书_v1.1.md` 未作任何修改。

### 10.1 不变量

| 编号 | 规范的可检验条件 | 当前实现 | 判定 |
|---|---|---|---|
| INV-1 | 同一 `.msrt` + 同一平台描述符 → 产物字节一致 | 发射规则无 profiling / 无特化；前端不常量折叠（`10/0` 真的生成 `DIV`）；跨编译器同映像与机器码哈希逐字节一致 | **符合** |
| INV-2 | 运行期对 `.msrt` 映像与代码页写操作计数为 0 | OS 只读页映射（Win64 COW→`PAGE_READONLY` / POSIX `PROT_READ`），占位符只回填 work 副本；`verify_image_immutable()` 前后重算哈希，selftest 用影子注入验证守卫；代码页 RW→RX 后不再写 | **符合** |
| INV-3 | 内核源码不含 ABI 分支，只接受 `(基址, 偏移, 宽度)` | `JmsKernel::load/store/call` 只收地址、宽度与不透明调用计划；字段名/值编码/异常翻译全在桥接层 | **符合** |
| INV-4 | 级别迁移、评定值、反向引用修复由池在安全点完成 | 5.2 评定值、5.3 2-Base、5.4 Token、5.5 迁移、5.7 安全点均已落地，且与 7.3 句柄表联动；参数待标定 | **符合**（参数标定待 11.4） |

### 10.2 本轮由程序补齐的协议偏离

| 规范 | 规范要求 | 补齐前 | 补齐后 |
|---|---|---|---|
| **4.6 分派槽** | 加载期主表按编译期声明**一次性定长**分配并复制到可写槽页；此后主表只读、运行期注册/卸载只写数据；**主表不扩容** | `ChangeTable::bind` 运行期 `resize`，主表与槽不分，没有注册/卸载 API | 拆成冻结 `main` + 可写 `slots` + 附表 `ext`；新增 `register_ext` / `unregister_ext`（卸载回退主表项或默认实现）；越界 tag 进附表，主表尺寸恒定。C++ 自检断言注册前后 `main_size` 不变 |
| **2.8 / 4.6 RS_RUNTIME** | 占位符永不写入 IR，只能绑定分派槽 | 加载器 `continue` 跳过，没有建立槽绑定 | 汇编器把 `PH_TAG` 标为 `RS_RUNTIME`；加载器推导 `(owner, di)` 生成 `RuntimeSlotSpec` 交给 `ChangeTable`，`dump` 显示 `runtime_slots=N` 与 `never patched into IR`。`spec_slot.msa` 用 `?PH_TAG(7)`（非法 owner）证明若被回填成 `RS_LOAD` 就会分派失败 |
| **5.1 六级池** | 六级为驻留/局部性策略；提示是建议，运行时有最终决定权，失败后逐级降级，L6 溢出走 `disk_alloc`；L1/L6 不暴露裸指针 | 单一 L4 池，只记录 level，永不降级 | `LevelStat{capacity,used,exposes_raw_ptr}` 六级表；`try_alloc` + `level..L6` 降级链 + L6 溢出兜底；`POOL_EVAL` 返回**实际落位级别**；L1 容量为 0（本框架无帧内值驻留）、L6 不暴露裸指针 |
| **INV-2 可检验性** | 运行期对映像写计数为 0 | 只有加载期哈希 | `execute()` 前后重算哈希，`selftest` 主动篡改内存映像确认守卫触发后恢复 |

配套新增 `examples/spec_pool.msa`（降级链：L1→L2、超 L2 容量→L3、非法提示→L4）、`examples/spec_slot.msa`（RS_RUNTIME 槽绑定）与 `spec_protocol_selftest()` / `run_spec_conformance_checks()` 两组断言。

### 10.3 偏离状态（本轮已由程序补齐的，不再列为偏离）

| 规范 | 上一轮偏离 | 本轮处理 |
|---|---|---|
| **2.7 公共预算 C=8** | `.jms` 用 16 槽、`reg_count=16` | **已补齐**：编译期线性扫描分配器 + 显式 `SPILL/RELOAD`，`regs=8`、IR 只用 slot 0..7；没有把 C 改成 16 来迁就 |
| **3.1 / 3.3 / 3.4 / 3.5 / 3.6 / 3.7** | 只有解释器，组件只出现在注释里 | **已补齐并继续深化**：组件化 `JER`、全 opcode `Translator`、`phys_of_slot` GPR 发射、`(JmsContext*, frame_base)` 入口、40 B `UmpCache`、`ExecutionTrack` |
| **3.2 只读映射** | `ifstream` + `vector` 逻辑只读 | **已补齐**：OS 级只读映射，正常执行路径没有映像的可写副本 |
| **3.1 `alloc` / `dispatch` 签名** | 返回整数句柄 | **已补齐**：`void* alloc` / `void free(void*)` / `void* dispatch(FunctionObject*, uint64_t)`，返回值是不透明句柄（7.3），不可解引用 |
| **3.3 跨函数 `CALL`** | `jer/native.cpp`、`jer/native.h` | 所有函数翻到**同一 RW→RX 代码页**；`CALL` 发 `E8 rel32` 由 Executor 按函数索引回填；frame 区按 64 层切片，r12 随调用进出换层；rax 返回 64 位结果，错误走 `ctx->error`；递归与 `call_change` 均通过 |
| **10.3 FFI 剩余边界** | `common/jms_core.h`、`jer/ffi.cpp`、`jdk/assembler.cpp` | 变长参数（`ffi_prep_cif_var` + 尾部 int64）、显式 `type:name@offset` 字段（重叠即 union、扁平化即嵌套）、回调返回结构体（box 字节写入 libffi 返回缓冲）；三个新示例均 native==template |
| **架构完善（续）** | `jer/runtime.cpp`、`jdk/parser.cpp`、`jdk/codegen.cpp` | `LOAD/STORE` 的 `imm=-1` + `src2` 支持寄存器偏移（动态下标，不改 opcode/映像格式，越界沿用服务桩检查）；`double`/f64 字面量按 IEEE 位模式经 FFI 往返；`for/break/continue` 解糖到现有跳转指令 |
| **v0.1.0 前端语法** | `jdk/lexer.cpp`、`jdk/parser.cpp`、`jdk/codegen.cpp` | `@root/@change/@Lchange` + `~> [...]` 契约 + `tag(seq)` 生成 4.6 主表；`f[seq](x)` 中 **`@change` 编译期折叠为直接 `CALL`（native 步数 0）**，`@Lchange` 保留 `IR_DISPATCH`（可运行期替换）；`alloc(n)` + `a[i]` 复用池 LOAD/STORE；反引号字符串编译为池字节块，插值明确拒绝 |
| **10.1 `#useFFI`** | `.jms` 无 ABI 声明语法 | **已补齐**：`#useFFI({ { abi, lib } })` + `#ffi/#extern/#field/#struct/#callback`，编译期生成四张声明表 |
| **10.4 加载期静态 thunk** | 反向回调运行期才创建 | **已补齐**：`#callback ... -> fn` 把目标写进 callback 表，加载期一次性预生成（`static_thunks=N`），`IR_FFI_CLOSURE` 只查询 |
| **3.4 多平台描述符** | 只有 x64/Win64 | **部分补齐**：四份描述符齐备，SysV/ARM64/RISC-V 因无指令选择器被**明确拒绝**（`TRACK_UNRESOLVED`），不静默降级 |

**仍是偏离、且不改规范来合法化的项**：

| 规范 | 偏离事实 | 处理 |
|---|---|---|
| **INV-4 / 5.2–5.7** | 无评定值、2-Base、Token、迁移、引用完备性与安全点 | 阶段 3 待办，见第 9 节 |
| **7.3 外部 ABI 永不持有裸地址** | `FFI_CALL` 在边界把句柄解析成临时裸地址，外部若长期保存不受保护 | README 5.2 如实记录折衷，规范未因此放宽 |
| **3.3 `CALL` 内联化** | 跨函数机器码调用与帧切换未做，`CALL` 走 3.3 服务桩 | 服务桩是规范允许的固定 emit 规则，但不是纯内联后端 |
| **多平台 emit 规则** | ARM64 / RISC-V / CC_SYSV 无发射器；POSIX 路径未在 Linux 实测 | 明确拒绝而非假装支持 |
| **11.4 / 13.3 无实测数据** | 未产出性能验证报告 | 白皮书自己标为未产出，不需要改 |

### 10.4 实现私有扩展（规范未定义，等规范裁决）

`.msrt` 的 `flags.bit2..bit5` 承载 `ChangeDeclTable` / `FfiDeclTable` / `StructTable` / `CallbackTable` 四张追加段，附录 B.1 只定义了 bit0（平台指纹）与 bit1（调试符号）。此外 `MsrtFfiCallbackRecord` 由 12 B 扩为 **16 B**（新增 `int32_t target_func`，用于 10.4 加载期静态 thunk 绑定；旧声明填 -1 保持运行期语义）。这些是实现倒逼出来的必需扩展，**但规范里没有**。本轮的处理仍是：保留程序实现、在实现侧明确标注为私有扩展，**不把这些 bit / 字段写进白皮书附录 B 当作规范**。若将来出 v1.2，应由规范决定如何收编或另立段落。

同理，白皮书 13.1 的状态表仍把「核心语法」标为"未实现"、13.2 把阶段 2 列为待办——那是**状态记录滞后**，不是规范条款。按本轮「规范不妥协」的要求，白皮书一律未动；是否要在 v1.2 中如实更新状态，留待单独决定。

---

## 11. 标准执行框架（3.1–3.7）

### 11.1 从解释式改为规范框架

原先的执行路径是 `JER::init → fetch-decode-execute 解释器`，规范组件只出现在注释里。本轮改为白皮书第 3 章定义的结构，且全部是**真实代码**：

| 规范 | 新增/重构的代码 | 作用 |
|---|---|---|
| 3.4 | `jer/platform.h` | `PlatformDesc`（`slot_budget=C=8`、`phys_of_slot[16]`、`calling_convention`、`can_promote_slot`、16 字节 `platform_fp`）、`map_register()` 两级映射、`fingerprint_hex()` |
| 3.3 | `jer/native.h/.cpp` `Translator` | 加载期确定性指令选择，产出 `NativeFunction{code, frame_size, hash}`；不做 profiling、重排、特化（INV-1） |
| 3.5 | `Executor` | `RW → RX` 一次性切换（`VirtualAlloc(PAGE_READWRITE)` → `VirtualProtect(PAGE_EXECUTE_READ)`；POSIX 走 `mmap`/`mprotect`），入口签名 `int64_t(*)(NativeContext*)` |
| 3.6 / B.2 | `UmpCache` | 40 字节头（魔数/版本/指纹/msrt_hash/code_size/checksum），用 `fs::path` 拼接；五个条件全匹配才命中 |
| 3.7 | `ExecutionTrack` / `FunctionState` | `TRACK_TRANSLATED` 与 `TRACK_UNRESOLVED`；`pending_count` 是**未发射 opcode 数**，不是热点计数；已生成代码永不改写 |
| 3.1 | `jer/runtime.h` `JER` / `JerComponents` | `init/shutdown/load/translate/execute/alloc/free/dispatch` + 组件门面 `pools()/change()/slots()/abi_registry()/handle_count()/side_entry_count()`；组件由 JER 持有并被模板桩共享，逻辑栈仍按 6.1 每调用一份 |

`JER::execute()` 现在先 `translate(entry)`：成功则走 `Executor`（`engine = native`），否则按 3.7 落到 `TRACK_UNRESOLVED` 模板桩（`engine = template`）。原解释器被完整保留为模板桩兼**正确性对照基线**，没有删除、没有改写语义。

### 11.2 全 opcode 机器码发射（真实 x86-64 / Win64）

`Translator` 对 IR 全集都有确定性 emit 规则，分两类：

```
内联发射：MOV_IMM/MOV_IMM64/MOV_REG、ADD SUB MUL AND OR XOR NEG NOT、
          SPILL RELOAD、JUMP BRANCH_* RET RET_VOID、SC_TRUE/SC_FALSE、NOP
服务桩：  DIV MOD、LOAD STORE、CALL DISPATCH、POOL_*、LOGIC_*、
          CMP TEST SHL SHR SC_VAR、全部 FFI_*/PTR_*
          → 固定 call [ctx+40]（3.3 运行时服务调用桩，错误码协议）
```

关键实现（本轮已扩展为**全 opcode 覆盖**，详见第 12 节）：

- **两套静态发射策略**，由 `PlatformDesc.gpr_resident` 决定，与运行期计数无关：默认把槽 `0..7` 经 `phys_of_slot` 驻留在 `rax/rbx/rcx/rdx/rsi/rdi/r8/r9`，用 REX.R/REX.B 编码；保守策略把所有槽降到帧槽布局（2.7 第 4 点）。帧槽操作数经 `r10/r11` 归一。
- **3.3 运行时服务调用桩**：`DIV/MOD`、`LOAD/STORE`、`CALL/DISPATCH`、池、逻辑栈、全部 FFI/PTR 指令发射固定的 `call [ctx+40]` 调用点，服务层用**错误码协议**（绝不把 C++ 异常抛过机器码边界），并在调用前后同步驻留 GPR。服务与模板桩共用同一个 `Interpreter::step_once()`，因此两轨语义不可能漂移。
- **3.5 入口编组**：`int (*)(JmsContext*, void* frame_base)`，帧槽区独立分配，返回 int 状态码、64 位结果留在 `ctx->result`；`r13=ctx`、`r14=ctx->slots`、`r12=frame_base`、`r15d=max_steps`。
- 跳转用两遍 `rel32` 回填；后向跳转前插入步数检查；每个服务调用点预留 40 B（32 B shadow space + 8 B 栈对齐）。

### 11.3 覆盖率与可靠性验证

`jms native <file.msrt>` 列出每个函数的轨道、未发射数、`code_hash` 与 `static_thunks`。**44 个示例的全部入口函数都已进入 `TRACK_TRANSLATED`**（`pending=0`）；模板桩现在只用于正确性对照，以及 `has_emitter=false` 的后端描述符。

验证手段（全部接入 `tests/run_tests.py`，共 `70 examples + 84 guards`）：

- **双轨等价**：33 个示例每条都跑 `--engine=native` 与 `--engine=template`，`result` 必须相同；`--platform=arm64|riscv` 时 native 轨道必须明确报 `TRACK_UNRESOLVED`，模板桩仍返回正确结果；SysV 后端有真实发射器，由远程 Linux CI 执行验证（12.4）。
- **INV-1 确定性**：同一映像两次 `native` 输出完全一致；**g++ 与 MSVC 两套二进制对 8 个映像生成的机器码哈希逐字节相同**——机器码只由 IR + `PlatformDesc` 决定。
- **3.6 缓存完整性**：篡改缓存 `code[]` 一个字节 → checksum 失效 → 丢弃并重新确定性翻译；`TRANSLATOR_REV` 编入平台指纹，升级不会误判成 INV-1 违规。
- **2.7 C=8**：深嵌套表达式靠编译期显式 `SPILL/RELOAD` 完成，IR 中不出现 slot ≥ 8，`regs=8`，双轨结果一致。
- **3.2 / 10.4**：OS 只读映射 + 影子注入的 INV-2 守卫；`#callback` 带目标函数时加载期预生成静态 thunk（`static_thunks=1`）。
- 后向跳转的步数保护使翻译路径同样拒绝无限循环。

### 11.4 过程中发现并修复的真实缺陷

1. **prologue 方向写反**：`mov r13, rcx` 误用 `0x89`（store 方向）写成 `mov rcx, r13`，首次执行即段错误。改为 `4C 8B E9`。
2. **缓存指纹缺翻译器修订**：修复发射器后旧 `.ump` 与新翻译不一致，被 INV-1 自检拦下；按附录 B.3 把 `TRANSLATOR_REV` 编入 `platform_fp`。
3. **Win64 栈对齐**：服务调用点只留了 32 B shadow space，而 prologue 压了 6 个寄存器使 `rsp` 为 8 mod 16；整数路径侥幸正常，libffi 的 XMM 浮点回调直接崩在 `apply_f64`。补足 40 B 后修复。
4. **`min` 宏冲突 / `NOMINMAX` 重定义**：MSVC 下 `windows.h` 的 `min` 宏撞 `std::min`；加 `NOMINMAX` 后 g++ 又报重定义，最终用条件定义让两条工具链都零警告。

这些都由双轨回归、缓存完整性用例或实际崩溃复现锁定，不是靠人工观察。

### 11.5 本轮已补齐的「原 11.5 差距」

| 原差距 | 现状 |
|---|---|
| 翻译只覆盖子集 A | **全 opcode 发射**（内联 + 3.3 服务桩），22/22 入口 `TRACK_TRANSLATED` |
| 3.4 物理寄存器映射 | **GPR 驻留发射**，`phys_of_slot` + REX 编码真实参与 |
| 2.7 C=8 分配器 | **编译期线性扫描 + 显式 spill**，`reg_count=8`、IR 只用 slot 0..7 |
| 3.1 `alloc` 返回类型 | `void* alloc(uint8_t,uint32_t)` / `void free(void*)` / `void* dispatch(FunctionObject*,uint64_t)`，不透明句柄语义（7.3） |
| 3.2 只读页映射 | **OS 级只读映射**（Win64 COW + `PAGE_READONLY` / POSIX `PROT_READ`），无映像可写副本 |
| 3.5 入口编组 | `int(*)(JmsContext*, void* frame_base)`，帧槽独立分配 |
| 多平台 | 四份 `PlatformDesc`（Win64 / SysV / ARM64 / RISC-V），无发射器后端**明确拒绝**而非静默降级 |

仍存的差距见 **12.3 剩余边界**；白皮书正文依旧未作任何改动。

---

## 12. 本轮规范对齐（程序向规范靠近，规范不妥协）

> 立场不变：**只改程序**。`JMS_技术白皮书_v1.1.md` 全文未改（13.1 的状态表仍写「核心语法：未实现」，附录 B 仍只定义 bit0/bit1），实现现状一律不写进规范条款。

### 12.1 逐项补齐

| 规范 | 代码位置 | 落地内容 |
|---|---|---|
| **3.3 全 opcode 发射** | `jer/native.cpp`、`jer/runtime.cpp` | 抽出共享 `Interpreter::step_once()`；翻译器对 `DIV/MOD`、`LOAD/STORE`、`CALL/DISPATCH`、池、逻辑栈、全部 FFI/PTR 发射固定服务调用桩 `call [ctx+40]`，**错误码协议、不抛异常**。45/45 示例入口进入 `TRACK_TRANSLATED` |
| **3.4 物理寄存器映射** | `jer/native.cpp` `translate_gpr()` | 槽 0..7 按 `phys_of_slot` 驻留 rax/rbx/rcx/rdx/rsi/rdi/r8/r9，REX.R/REX.B 编码；r10/r11 归一帧槽操作数；服务调用前后同步驻留集。保守帧槽策略仍保留，由 `gpr_resident` 静态规则选择 |
| **2.7 C=8 分配器** | `jdk/codegen.cpp`、`common/jms_core.h` | `PUBLIC_REG_BUDGET=8`；二元表达式求值前**总是**把左值显式 spill（否则参数窗口与临时窗口重叠会被嵌套调用覆盖）；`reg_count=8`；深表达式 `1+…+11` 靠 spill 得出 66 |
| **3.5 入口编组** | `jer/native.h/.cpp` | `int(*)(JmsContext*, void* frame_base)`；帧槽独立分配、`frame_size=spill_count*8`；int 状态码 + `ctx->result` 出参 |
| **3.1 组件门面** | `jer/runtime.h/.cpp` | `void* alloc` / `void free(void*)` / `alloc_handle` / `void* dispatch(FunctionObject*, uint64_t)`；不透明句柄，符合 7.3 的「不暴露长期裸地址」 |
| **3.2 OS 只读映射** | `jer/runtime.cpp` `ReadOnlyImage` | Win64 `PAGE_WRITECOPY` + `FILE_MAP_COPY` 后立即降为 `PAGE_READONLY`；POSIX `mmap(PROT_READ, MAP_PRIVATE)`。selftest 用可写**影子副本**注入篡改验证 INV-2 哈希守卫，正常路径没有映像可写副本 |
| **3.4 多平台** | `jer/platform.h`、`jer/native.cpp` | 四份描述符；**Win64 与 SysV 都有真实指令选择器**，prologue 按 `calling_convention` 编组（rcx/rdx vs rdi/rsi），服务调用参数也按 ABI 重排；`current_platform()` 按宿主 OS 选择。ARM64/RISC-V 无 emit 规则，明确 `TRACK_UNRESOLVED` |
| **10.1 `#useFFI`** | `jdk/jms_lang.h`、`jdk/lexer.cpp`、`jdk/codegen.cpp` | `#useFFI({ { abi:"c", lib:"ffi_sample" } })` + `#ffi/#extern/#field/#struct/#callback`；编译期生成四张声明表，`#extern` 让 `.jms` 用普通调用语法访问 C 符号（`examples/ffi_source.jms` → `result = 28`） |
| **10.4 加载期静态 thunk** | `common/jms_core.h`、`jer/ffi.cpp`、`jer/runtime.cpp` | callback 表携带 `target_func`；`FfiRuntime::prepare_static_closures()` 在加载期一次性 `ffi_closure_alloc` + `ffi_prep_closure_loc`；`IR_FFI_CLOSURE` 只查询，静态 thunk 不可被 `FFI_CB_FREE` 释放 |

### 12.2 验证（全部实测）

- MSVC 2026 `/W4` 与 g++ `-Wall -Wextra` **零警告**；三条回归入口 + CTest：`70 examples + 84 guards passed`、`1/1 e2e Passed`
- `tests/mutation_check.py` **9/9**、`tests/review_mutation_check.py` **5/5**
- **双轨等价**：45 个示例 native/template 结果逐条相同；2 个无发射器后端明确拒绝 native 轨道
- **远程 Linux 实测**（见 12.4）：22 个核心示例在云端 gcc-head 上走真实 SysV 机器码，native == template
- **INV-1**：8 个映像（含 `ffi_source.jms`）由 g++ 与 MSVC 生成的 `.msrt` **与机器码哈希**都逐字节相同
- **2.7**：深表达式不报「表达式太复杂」，IR 无 slot ≥ 8，`regs=8`
- **3.2 / 10.4**：OS 只读映射 + 影子注入守卫通过；`ffi_source.msrt` 的 `static_thunks=1`

过程中修掉的真实缺陷：服务调用点 Win64 栈未 16 字节对齐导致 libffi 浮点回调段错误（补 40 B）；`VirtualProtect` 无法对 COW 视图提权（改用影子副本验证守卫）；`NOMINMAX` 在 MSVC 必需、在 MinGW 重定义（改条件定义）；C=8 后参数重装覆盖左操作数（改为总是 spill 左值）。

**浮点与字符串这一轮**（同一套方法）：`float`/`f32` 从「别名成 f64」改成真正的 binary32（`F32_*` opcode + `FFI_F32` 同一表示，`lang_f32` 用 2^24 舍入、C `float` 往返、取负三条证据锁死）；`${}` 插值补齐标量格式（int/bool/f32/f64/full）并修掉池块 8 字节对齐填充被当成内容的问题（未修复的对照二进制在 `lang_interp_scalar` 上返回 2）；`full` 可作参数（寄存器对传参，`lang_float_params` 双轨一致），返回类型则明确拒绝而不是悄悄丢半个值；**`full` 返回与转换这一轮**：`full` 曾因「没有 128 位返回约定」被整体拒绝，现在改为**装箱返回**——被调方把寄存器对写进 16 字节池块并返回句柄，调用方 `LOAD` 两半后 `FREE`，`CALL`/`RET` 的语义一个字节没动，`lang_full_return` 在 2000 次调用的热循环里验证池不会泄漏。同时补上 `to_int`/`to_f64`/`to_f32`/`to_full`（白皮书无 cast 语法，按 `alloc(n)` 的内建风格）与 `else if` 语法糖。这一轮还抓到两个真实缺陷：**`full` 赋值只写整数半**（`q = 1.25full` 之后 `q = 2.5full` 得到 `2.25`，因为只 `SPILL` 了 `(slot)` 没写 `(slot+1)`）；**`FULL_TO_I` 用 `lo` 的符号位判断负小数**，把 `1.75` 截成 `2`（`lo >= 2^63` 对正数的 0.5 以上小数同样成立，必须看 `hi` 的符号）。顺带修掉三个真实缺陷：`FULL_CMP` 重复发射一条指令；浮点结果不复用左操作数寄存器，导致 `full` 比较提前耗尽 `C=8`；以及浮点左操作数没有像整数那样先落帧槽，右操作数里的 `CALL` 会把它覆盖掉（`lang_float_spill` 锁定，修前返回 4 而不是 1）。

**P0 这一轮（作用域 / 诊断 / 基准）**：三件都不改语言形状，但修掉的是"可信度"层面的问题。① `if`/`while`/`for` 的体此前**不新开作用域**——只有裸 `{}` 会，于是两个分支各写 `int x` 直接报重复，分支内的变量还会泄漏到函数后段；更隐蔽的是旧实现只"恢复被遮蔽的外层绑定"，**块内新声明的名字从未被移除**，`if (c) { int t = 1; } return t;` 居然能编译。现在统一走 `Scope`（进入时记录本层新声明 + 被遮蔽的外层绑定，退出时先删本层再恢复外层），并由 `lang_scope2.jms` 与三条护栏锁住（含 `full` 成对槽位在遮蔽后的恢复）。② 诊断升级为 `文件:行:列: error[EXXXX]: 消息` + 源码片段 + `^`，18 个错误码在 `docs/ERRORS.md` 与 `jdk/diag.h` 双向对齐（`run_tests.py` 的 `diagnostics catalogue` 检查），词法/语法/类型/调用/控制流/指令全覆盖。③ 新增 `jms bench`：**只加载一次**、重复执行 N 次，输出 p50/p95 与 `ns/step`，并有线性自检（10→110 次必须约 10 倍，实测 x10.4）证明没有把启动开销算进去。首批数据推翻了一个想当然的假设：**native 在短程序与浮点/数组/调用密集的代码上比解释器更慢**（服务桩跨 ABI + 每次 `execute` 的固定成本），只有纯整数长跑循环更快（`hot_int` 1.30x）——这正好给 P2 的内联发射与执行器复用提供了抓手，详见 `docs/BENCHMARKS.md`。

**P0 这一轮（作用域 / 诊断 / 基准）**：三件都不改语言形状，但修掉的是"可信度"层面的问题。① `if`/`while`/`for` 的体此前**不新开作用域**——只有裸 `{}` 会，于是两个分支各写 `int x` 直接报重复，分支内的变量还会泄漏到函数后段；更隐蔽的是旧实现只"恢复被遮蔽的外层绑定"，**块内新声明的名字从未被移除**，`if (c) { int t = 1; } return t;` 居然能编译。现在统一走 `Scope`（进入时记录本层新声明 + 被遮蔽的外层绑定，退出时先删本层再恢复外层），并由 `lang_scope2.jms` 与三条护栏锁住（含 `full` 成对槽位在遮蔽后的恢复）。② 诊断升级为 `文件:行:列: error[EXXXX]: 消息` + 源码片段 + `^`，18 个错误码在 `docs/ERRORS.md` 与 `jdk/diag.h` 双向对齐（`run_tests.py` 的 `diagnostics catalogue` 检查），词法/语法/类型/调用/控制流/指令全覆盖。③ 新增 `jms bench`：**只加载一次**、重复执行 N 次，输出 p50/p95 与 `ns/step`，并有线性自检（10→110 次必须约 10 倍，实测 x10.4）证明没有把启动开销算进去。首批数据推翻了一个想当然的假设：**native 在短程序与浮点/数组/调用密集的代码上比解释器更慢**（服务桩跨 ABI + 每次 `execute` 的固定成本），只有纯整数长跑循环更快（`hot_int` 1.30x）——这正好给 P2 的内联发射与执行器复用提供了抓手，详见 `docs/BENCHMARKS.md`。

**P2.1 这一轮（JER 内联整数除法与比较）**：机器码一律由 JER 的发射器生成，前端不碰。`jer/native.cpp` 里新增两段内联规则，均按 Intel SDM 的原文实现：

- **`IDIV/MOD`**：`REX.W + F7 /7`，红利在 `RDX:RAX`、商在 `RAX`、余数在 `RDX`、向零截断（与解释器的 C++ `/`、`%` 同义）。SDM 明确 `#DE` 有两种触发：除数为 0，以及商溢出（`INT64_MIN / -1`）。这两条在发射前用 `test`/`cmp` 拦住并跳到该指令的 3.3 服务桩，换取解释器同款的错误码——**不是**进程崩溃。其余情况全部走机器码，`steps = 0`。
- **三路比较 `CMP`**：`cmp` 不写寄存器，所以两个操作数可以就地比较；随后用 `mov r32,0`（不碰标志位）+ `setg`/`setl` + `sub` 得到 `-1/0/1`。**不能用 `xor` 清零**，那会破坏 `cmp` 刚设的标志。
- 踩到并修掉的两个坑：`phys_of_slot = {0,1,2,3,...}` 是**寄存器编码**（0=rax、2=rdx），RDX 是 slot 2 不是 slot 3，`platform.h` 的注释原来写错了顺序；发射器一改就必须 `TRANSLATOR_REV++`，否则 `.ump` 缓存会拿旧机器码和新产物比对，触发 INV-1 报警（这是检查在正常工作）。
- 结果：`hot_int` 从 42 071 µs 降到 1 188 µs（35 倍），`T_asm/T_jms` 从 0.0184 升到 **0.5650**。剩下的 1.77 倍缺口在 IR 形状（每个 `<` 是 `CMP+CMP+AND+XOR`、局部变量全走帧槽），属前端/IR，不在 JER。

**P2.1 这一轮（JER 内联整数除法与比较）**：机器码一律由 JER 的发射器生成，前端不碰。`jer/native.cpp` 里新增两段内联规则，均按 Intel SDM 的原文实现：

- **`IDIV/MOD`**：`REX.W + F7 /7`，红利在 `RDX:RAX`、商在 `RAX`、余数在 `RDX`、向零截断（与解释器的 C++ `/`、`%` 同义）。SDM 明确 `#DE` 有两种触发：除数为 0，以及商溢出（`INT64_MIN / -1`）。这两条在发射前用 `test`/`cmp` 拦住并跳到该指令的 3.3 服务桩，换取解释器同款的错误码——**不是**进程崩溃。其余情况全部走机器码，`steps = 0`。
- **三路比较 `CMP`**：`cmp` 不写寄存器，所以两个操作数可以就地比较；随后用 `mov r32,0`（不碰标志位）+ `setg`/`setl` + `sub` 得到 `-1/0/1`。**不能用 `xor` 清零**，那会破坏 `cmp` 刚设的标志。
- 踩到并修掉的两个坑：`phys_of_slot = {0,1,2,3,...}` 是**寄存器编码**（0=rax、2=rdx），RDX 是 slot 2 不是 slot 3，`platform.h` 的注释原来写错了顺序；发射器一改就必须 `TRANSLATOR_REV++`，否则 `.ump` 缓存会拿旧机器码和新产物比对，触发 INV-1 报警（这是检查在正常工作）。
- 结果：`hot_int` 从 42 071 µs 降到 1 188 µs（35 倍），`T_asm/T_jms` 从 0.0184 升到 **0.5650**。剩下的 1.77 倍缺口在 IR 形状（每个 `<` 是 `CMP+CMP+AND+XOR`、局部变量全走帧槽），属前端/IR，不在 JER。

**变量贮存器这一轮（编译期优化，非 JER）**：局部变量不再一律落帧槽，而是进**寄存器槽 8/9**——它们在 `C=8` 的调用/表达式窗口之上，所以 `IR_CALL` 的参数窗口（r0..r(n-1)）永远碰不到变量；参数与局部变量从高往低分配，`Scope` 用编译期水位回收（嵌套作用域与遮蔽零运行时开销），窗口用尽才回落帧槽。读变量不再产生任何 IR，二元运算直接以变量槽为源、结果落新临时。为腾出这两个槽，JER 把寄存器文件**内联进 `NativeContext`**（`[r13+偏移]` 寻址），于是 r14/r15 空出来当槽 8/9；inline CALL 之后只重载调用窗口 0..7——8/9 是 callee-saved，由被调方的 push/pop 负责。热点循环由此从 18 条 IR（8 次内存往复）降到 **13 条、零 spill**。这是对白皮书 2.7「局部变量显式存放在帧槽」的**有意偏离**，已记入 `STATUS_DELTA.md`。

**变量贮存器这一轮（编译期优化，非 JER）**：局部变量不再一律落帧槽，而是进**寄存器槽 8/9**——它们在 `C=8` 的调用/表达式窗口之上，所以 `IR_CALL` 的参数窗口（r0..r(n-1)）永远碰不到变量；参数与局部变量从高往低分配，`Scope` 用编译期水位回收（嵌套作用域与遮蔽零运行时开销），窗口用尽才回落帧槽。读变量不再产生任何 IR，二元运算直接以变量槽为源、结果落新临时。为腾出这两个槽，JER 把寄存器文件**内联进 `NativeContext`**（`[r13+偏移]` 寻址），于是 r14/r15 空出来当槽 8/9；inline CALL 之后只重载调用窗口 0..7——8/9 是 callee-saved，由被调方的 push/pop 负责。热点循环由此从 18 条 IR（8 次内存往复）降到 **13 条、零 spill**。这是对白皮书 2.7「局部变量显式存放在帧槽」的**有意偏离**，已记入 `STATUS_DELTA.md`。

**常量折进指令这一轮（编译期）**：整数 ALU 约定 `flags != 0` 表示右操作数是 `imm`（`ICMP` 用 bit3、低 3 位仍是关系），前端把 `x + 3` / `x * 3` / `x < 3` 折成一条指令，JER 再分别发成 `lea` / `imul` / `cmp imm`（`lea` 是三操作数，不依赖目标，正好配 `dest_of`）。循环体因此从 12 条降到 11 条。同时修掉两个真缺陷：`imul` 漏了 REX.B（`s1` 在 r8..r15 时静默读错寄存器，`i*3` 直接返回 0）；嵌套求值里 `eval_binary_rhs` 把临时水位重置到 `temp_base_`，覆盖了外层左操作数。**这一轮也暴露了测量的短板**：同一份二进制在一天内 `T_asm` 从 671 漂到 935 µs，比值在 0.65–0.79 之间摆动，所以 84.69% 暂时不能做成 CI 门禁——先把测量做稳（绑核/更多样本/周期计数）才有意义。

**常量除数 / 自赋值 / 测量方法这一轮**：`i / 7` 这类**除数是非零常量**的除法，在编译期就能证明两条 `#DE` 都不可能发生（除数为 0 已被拒绝，唯一溢出是 `INT64_MIN / -1`），于是 JER 把整段守卫从热路径里删掉；配合"自赋值直写变量槽"（`acc = acc + …` 的结果直接落 `acc` 的槽，省掉收尾拷贝）。热点循环由 13 条 IR 降到 **8 条**（`cmp` / `branch` / `imul` / `add` / `div` / `sub` / `lea` / `jmp`）。

**测量方法也换了一版**：这台机器上单次墙钟采样能差一个数量级（0.18–1.9），所以改成"每次采样迭代 15 次取 **min** + 配对采样 + 9 轮比值的**中位数**"，`jms bench` 新增 `min_us`。**不做任何线程亲和**——引擎从不设置亲和，JMS 保持完全多核；多核能力由 `jms stress`（每线程一个独立引擎）和回归里的 `multicore (6 threads)` 守护。当前比值 **0.66**（三连测 0.656 / 0.673 / 0.662），差在 `idiv` 那段 10 条机器指令（4 条 push/pop 为保槽 0/2），压掉它需要活跃性分析。

**常量除数 / 自赋值 / 测量方法这一轮**：`i / 7` 这类**除数是非零常量**的除法，在编译期就能证明两条 `#DE` 都不可能发生（除数为 0 已被拒绝，唯一溢出是 `INT64_MIN / -1`），于是 JER 把整段守卫从热路径里删掉；配合"自赋值直写变量槽"（`acc = acc + …` 的结果直接落 `acc` 的槽，省掉收尾拷贝）。热点循环由 13 条 IR 降到 **8 条**（`cmp` / `branch` / `imul` / `add` / `div` / `sub` / `lea` / `jmp`）。

**测量方法也换了一版**：这台机器上单次墙钟采样能差一个数量级（0.18–1.9），所以改成"每次采样迭代 15 次取 **min** + 配对采样 + 9 轮比值的**中位数**"，`jms bench` 新增 `min_us`。**不做任何线程亲和**——引擎从不设置亲和，JMS 保持完全多核；多核能力由 `jms stress`（每线程一个独立引擎）和回归里的 `multicore (6 threads)` 守护。当前比值 **0.66**（三连测 0.656 / 0.673 / 0.662），差在 `idiv` 那段 10 条机器指令（4 条 push/pop 为保槽 0/2），压掉它需要活跃性分析。

**活跃性分析这一轮（JER）**：`compute_live_out` 对每个函数做反向数据流（基本块图 + 固定点迭代；**任何未建模的 opcode 一律视为"读全部槽"**，宁可失效也不冒险）。它只服务一个判断：`idiv` 要不要保住 RAX/RDX（槽 0/2）。规则是"只有当后续指令真的会读该槽、且本指令不定义它时才保存"——`DIV d=r2` 这种目标是槽 2 的情形一条 push 都不需要。热循环的 `idiv` 段从 10 条机器指令降到 6 条，配合 `setcc` 就地写目标、`ADD reg,reg`→`lea`，整轮从 21 条降到约 15 条（汇编基线 6 条）。新增 `examples/lang_div_live.jms` 专门锁定"除法结果跨另一次除法仍然存活"的情形。

**活跃性分析这一轮（JER）**：`compute_live_out` 对每个函数做反向数据流（基本块图 + 固定点迭代；**任何未建模的 opcode 一律视为"读全部槽"**，宁可失效也不冒险）。它只服务一个判断：`idiv` 要不要保住 RAX/RDX（槽 0/2）。规则是"只有当后续指令真的会读该槽、且本指令不定义它时才保存"——`DIV d=r2` 这种目标是槽 2 的情形一条 push 都不需要。热循环的 `idiv` 段从 10 条机器指令降到 6 条，配合 `setcc` 就地写目标、`ADD reg,reg`→`lea`，整轮从 21 条降到约 15 条（汇编基线 6 条）。新增 `examples/lang_div_live.jms` 专门锁定"除法结果跨另一次除法仍然存活"的情形。

**输出与 `len` 这一轮（P1 第一块）**：加了 `print` / `println` / `len`，语言第一次能"看见结果"。

- `print(x)` / `println(x)` 接受 `int` / `bool` / `f32` / `f64` / `full` / 字符串（`valt`），各自发**一条** `IR_PRINT`（`flags` 低 3 位选类型、bit3 决定换行），文本格式与 `${}` 插值**完全同一套**（`%.9g` / `%.17g` / `%.20Lg`），所以两条轨道打印一字不差。
- `len(s)` 走 `IR_STRLEN`，按 NUL 计长（池块会补齐到 8 字节，逻辑长度只能扫到第一个零）。
- 输出是副作用，两条后端都当服务指令处理：native 只发一个服务桩调用，不占机器码路径。
- 测试脚手架新增 `// EXPECT_STDOUT <text>` 指令（按顺序做子串匹配），`examples/lang_print.jms` 用它锁定六行输出。

**多入口这一轮（对齐符号系统 3.2）**：`@entry` 与 `@main(priority = N)` 现在真的有语义了——之前解析器只是把它们跳过。规则：

- 任意多个函数可以标 `@entry`；`@main(priority = N)` 给它们排序，**优先级最高者写进映像头**，成为默认入口；
- 其余入口用 `jms run <img> --entry=<name>` 选中（native 与 template 两条轨道都支持）；
- 没有 `@entry` 时回退到旧的 `int main()`，老代码不受影响；
- 入口签名必须是 `int name()`，否则报 `E0102`。

`examples/lang_entries.jms` 里三个入口分别是 1 / 7 / 42，跑默认入口得 7，`--entry=low` 得 1，`--entry=third` 得 42。

**导入库、`@logic`、类形式入口这一轮**（对齐 `JMS示例文件.jms.txt` 与 `Logic示例.jms`）：

- **`$include <lib.msh>`**：词法层直接读取 `<...>` 里的路径（`.` 和 `/` 不成 token），展开时把库文本**接在程序正文之后**——模块就是一组声明，顺序无关，而主文件的行号因此一个都不挪，诊断保持准确。搜索顺序：源文件目录 → `源目录/lib` → 源目录的上一级及其 `lib` → `lib/` → `.` → `$JMS_LIB`；循环导入按路径去重。
- **`str` 名义类型**：表示仍是 64 位池地址，所以 `len`/下标/`print`/FFI 全部照旧可用（`str` 与 `valt` 在类型检查里互认）；区别只在**运算符要走 `@logic`**。
- **`@logic` + `~> ["<op>", {params}, <type>]`**：按 `Logic示例.jms` 的格式。编译器按"操作数类型 == `<type>`"匹配，把 `a > b` 编成对库函数的**直接 CALL**（函数序号编译期固定，运行期没有分派）。`lib/mstring.msh` 用它绑定了 `>`、`<`、`==`，实现调用运行时原语 `str_cmp`（-1/0/+1），因此同一份库在 Windows/Linux 上都可用，不含任何平台符号名。
- **类形式入口与环境**：`@entry class TestMain { @main int main() {...} } ~> [null];`。`~>` 后面的列表是环境规格：`null` 等于文档规定的默认值 `[true, "UTF-8", null]`（允许输入输出、UTF-8、不对 main 返回值做转换）；显式写成 `[false, ...]` 时，`cout`/`print` 会在**编译期**被拒绝（`E0602`）。`jms build` 会把 `class=`/`env=` 一并打印出来。
- **`cout`**：`cout << a << b;`（链式，按项逐个输出，不加换行）与 `cout(a, b);` 两种写法，落到同一条 `IR_PRINT`。

**输入与分支这一轮**：

- **`cin`**：`T x << cin;`（声明并读入）与 `cin >> n;`（读入已有变量）两种写法都落到一条 `IR_READ`（`flags` 选类型：int/bool/f32/f64/字符串）。字符串读入时在池里分配一个新块。**EOF 不是错误**——流关闭时读出零值（数值 0、字符串空），这样没有管道输入的程序也能跑。
- **`switch`**：`switch (x) { case v: {...}, else: {...} }`，case 用逗号分隔。主体只求值一次，每个 case 是一次比较加一次分支——字符串 case 走 `STR_CMP`（不依赖 `@logic`），整数 case 走内建的 `ICMP`。没有隐藏跳转表，代价与一串 `if` 相同，语义直白。
- 测试脚手架加了两条指令：`// EXPECT_STDIN <line>`（按顺序喂 stdin）与已有的 `// EXPECT_STDOUT`。`examples/lang_io.jms` 用它俩同时锁定输入、输出与两个 switch。

**字符串收口、引用形参、运行期参数、模板这一轮**：

- **字符串 `+`**：不是编译器内置，而是 `lib/mstring.msh` 里的一条 `@logic`（`str_add` 调运行时原语 `str_concat`）。`a + b` 编成对 `str_add` 的直接 CALL；拼接结果仍是 `str`，可以继续 `+`、比较、`len`。
- **`const T&` 形参**：`&` 作为新 token 进来，`const` 前缀被接受。**目前按值处理**——还没有引用机制，记录限定符毫无意义，所以这一点如实标注，不假装支持别名语义。
- **`argc()` / `argv(i)`**：参数来自 runner（`jms run img -- a b`），不进映像；没传参数时 `argc()==0`、`argv(i)` 是空串。`--exit-with-result` 把 main 的返回值变成进程退出码，shell 与测速工具可以直接读。
- **模板单态化**：`@template class N { ... } ~> [typename T];` 的方法**不预先编译**。每个调用点按实参类型把 `T` 定下来，按绑定生成一份实例（名称改写 `方法$类型`，如 `twice$int` / `twice$f64` / `first$int_int`），再像普通函数一样直接 CALL。同名同绑定复用同一份代码；递归实例化因为"先登记再生成"不会无限展开；实参类型互相矛盾时报 `argument types disagree`。

**对象模型这一轮**：`class` 里声明字段就不再只是"声明容器"，而是一条记录类型。

- `class Point { int x; int y; int sum() { return x + y; } }` —— 有字段的类成为 **record**；没有字段的类仍是入口容器（`@entry class X { @main ... }` 的行为不变）。
- `new Point(3, 4)` 按字段顺序初始化，字段放进**一个池块**（每字段 8 字节），未给的字段读作 0。
- `p.x` 读、`p.x = v` 写；`p.f(a)` 调用，`this` 作为**隐式第 0 个参数**；方法体内可以直接写字段名（读、写都可以），也可以不带对象调用同类方法。
- `this` 是一个**隐藏变量**，落在 holder 槽而不是 r0——放在 r0 会被方法体自己的临时窗口覆盖（这正是第一次实现时的崩溃原因）。

这一层没有新增 IR opcode：全部复用 `POOL_ALLOC` / `LOAD` / `STORE` / `CALL`，所以 SysV 的风险面只限于生成顺序，而生成顺序由本地双轨对拍覆盖。

**入口基类的改名 + 单态化记录这一轮**：

- **`$Core::MainClass` → `$Core::SystemMainWindow`**：基类子句（`class X : $Core::Base`）现在会解析。`SystemMainWindow` 是**平台窗口**入口，由 JDK 映射成扩展 IR 再交给 JER——本项目没有 JDK 绑定，所以派生自它的类会被明确拒绝（`E0102`，提示"控制台程序用 `@entry` 类"），而不是编译出一个打不开窗口的类。未知基类报 `E0101`。
- **单态化记录（链接续单态化的锚点）**：每次实例化都会记下 `{mangled, 模板, 方法, 绑定}`，`jms build` 打印成 `mono: twice$int(T=int) …`。这是"编译器做一部分、链接再做一部分"里的**前半部分**：模块自己知道已经生成过哪些绑定，链接器据此跳过已知绑定、只补新的。mdll 侧的协议见 ROADMAP（需要映像格式允许签名里带符号类型）。

**入口基类的改名 + 单态化记录这一轮**：

- **`$Core::MainClass` → `$Core::SystemMainWindow`**：基类子句（`class X : $Core::Base`）现在会解析。`SystemMainWindow` 是**平台窗口**入口，由 JDK 映射成扩展 IR 再交给 JER——本项目没有 JDK 绑定，所以派生自它的类会被明确拒绝（`E0102`，提示"控制台程序用 `@entry` 类"），而不是编译出一个打不开窗口的类。未知基类报 `E0101`。
- **单态化记录（链接续单态化的锚点）**：每次实例化都会记下 `{mangled, 模板, 方法, 绑定}`，`jms build` 打印成 `mono: twice$int(T=int) …`。这是"编译器做一部分、链接再做一部分"里的**前半部分**：模块自己知道已经生成过哪些绑定，链接器据此跳过已知绑定、只补新的。mdll 侧的协议见 ROADMAP（需要映像格式允许签名里带符号类型）。

**`@edit` / `@add` 钩子 + 映像 v3 这一轮**：

- **`@edit`**：遮蔽平台对象的既有成员，要求**类型一致**（不是重载）；**`@add`**：向对象追加成员。两者都走 `~> [目标, 条件]`，与 `@change` 的契约同形但语义不同——钩子在**启动前**生效，不依赖分派表，这正是示例文件里问"为什么不直接用 @change"的原因。
- **条件是运行期判定**：`#ifdef(___windows___)`、`#if(___windows___ >= 7)`，`&&` 连接。`#` 在这里表示 **JER 运行期**决策，不是编译期。
- 编译器持有平台对象成员表（目前 `$Core::SystemMainWindow::init_program`），`@edit` 指名不存在的成员直接报错，签名不符（非 `void name()`）也报错。
- **映像 v3**：追加 hook 表（`FLAG_HOOK_TABLE = 0x40`），v2 映像仍可读；`jms run --hooks` 打印每个钩子的判定与理由，`--define=___windows___=6` 可模拟别的宿主。
- 新增 `docs/JMS_ABI.md`：调用约定、符号命名、外部 ABI、映像版本、DLL/mdll 的前置条件与缺口，以及**单态化 vs Logic 字典**的取舍表。

**`@edit` / `@add` 钩子 + 映像 v3 这一轮**：

- **`@edit`**：遮蔽平台对象的既有成员，要求**类型一致**（不是重载）；**`@add`**：向对象追加成员。两者都走 `~> [目标, 条件]`，与 `@change` 的契约同形但语义不同——钩子在**启动前**生效，不依赖分派表，这正是示例文件里问"为什么不直接用 @change"的原因。
- **条件是运行期判定**：`#ifdef(___windows___)`、`#if(___windows___ >= 7)`，`&&` 连接。`#` 在这里表示 **JER 运行期**决策，不是编译期。
- 编译器持有平台对象成员表（目前 `$Core::SystemMainWindow::init_program`），`@edit` 指名不存在的成员直接报错，签名不符（非 `void name()`）也报错。
- **映像 v3**：追加 hook 表（`FLAG_HOOK_TABLE = 0x40`），v2 映像仍可读；`jms run --hooks` 打印每个钩子的判定与理由，`--define=___windows___=6` 可模拟别的宿主。
- 新增 `docs/JMS_ABI.md`：调用约定、符号命名、外部 ABI、映像版本、DLL/mdll 的前置条件与缺口，以及**单态化 vs Logic 字典**的取舍表。

**映像 v4：签名 / 导出 / 洞 / 字典这一轮**：

- **签名表**（`FLAG_SIG_TABLE`）：每个可调用符号都带 `{ret, params[], flags}`，`kExported` 标导出、`kEntry` 标入口。链接器不必猜测任何函数的形状。
- **模板体 = 洞**：`@template` 的方法以 `@tmpl:box::pick(T, T)` 的形式出现在映像里，`kHoles` 标记、**不带 IR**。这条记录的含义是"这个名字存在、类型是符号、请链接期实例化"——正是"编译器做一半、链接做一半"里留给链接的那一半。
- **`@logic` 字典进映像**：`+@str->str_add`、`>@str->str_gt` 等绑定随模块走。`jms dump` 直接可见：

  ```
  sigs=8 exported=5 holes=3
    hole @tmpl:box::pick(T, T)
  logic: +@str->str_add ==@str->str_eq <@str->str_lt >@str->str_gt
  ```

- 远程验证改成**排队执行**：`tests/remote/queue.py`，504 时任务落盘到 `build/remote_queue/`，`drain` 在服务恢复后重发，不再靠人工重试。

**映像 v4：签名 / 导出 / 洞 / 字典这一轮**：

- **签名表**（`FLAG_SIG_TABLE`）：每个可调用符号都带 `{ret, params[], flags}`，`kExported` 标导出、`kEntry` 标入口。链接器不必猜测任何函数的形状。
- **模板体 = 洞**：`@template` 的方法以 `@tmpl:box::pick(T, T)` 的形式出现在映像里，`kHoles` 标记、**不带 IR**。这条记录的含义是"这个名字存在、类型是符号、请链接期实例化"——正是"编译器做一半、链接做一半"里留给链接的那一半。
- **`@logic` 字典进映像**：`+@str->str_add`、`>@str->str_gt` 等绑定随模块走。`jms dump` 直接可见：

  ```
  sigs=8 exported=5 holes=3
    hole @tmpl:box::pick(T, T)
  logic: +@str->str_add ==@str->str_eq <@str->str_lt >@str->str_gt
  ```

- 远程验证改成**排队执行**：`tests/remote/queue.py`，504 时任务落盘到 `build/remote_queue/`，`drain` 在服务恢复后重发，不再靠人工重试。

**相同实例折叠这一轮**：

- 两个不同的模板方法可能生成**逐字节相同**的 IR（`A::id` 与 `B::same` 对 `int` 都是「返回参数」）。
  编译器做 identical code folding：只保留一份体，两个名字都留在导出表、指向同一函数序号。

- `jms dump` 的证据：`exports: same$int@1 id$int@1 main@0(entry)`，`funcs=2` 而 `mono=2`。

- 折叠顺手把**重定位**演练了一遍：`IR_CALL` 的立即数、`IR_DISPATCH` 的 owner、`ChangeSpec` 的
  两个函数号、`entry_index`、`sigs_` 的 index 全部按映射表改写——这正是链接器要做的动作。


**mdll：可链接的跨平台库（映像 v5）**

- 定位与 DLL 同层，但**内容是 IR**：同一份 .mdll 在 Windows/Linux、x86-64/ARM64 上都能用，
  JER 在链接/加载时翻译。设计见 `docs/MDLL.md`。

- 新增两张表：`MODULE`（名字/版本/所需 JMS 版本/平台约束/依赖）与 `IMPORT`（未解析符号 + 签名 + 虚拟序号）。
  `flags` 实际是 `uint32_t`，所以新表用 `0x100` / `0x200`，**header 布局没动**。

- `$import <lib.msrt>` 只读对方的**签名表**，调用编成虚拟序号；`jms link a.msrt b.msrt -o app.msrt`
  平移函数序号、按名字解析导入、并**比对签名**（不一致直接拒绝）。

- 端到端用例：`lang_mdll_lib.jms` 导出 `triple`/`add2`，`lang_mdll_main.jms` 导入调用，链接后得 63。



- 定位与 DLL 同层，但**内容是 IR**：同一份 .mdll 在 Windows/Linux、x86-64/ARM64 上都能用，
  JER 在链接/加载时翻译。设计见 `docs/MDLL.md`。

- 新增两张表：`MODULE`（名字/版本/所需 JMS 版本/平台约束/依赖）与 `IMPORT`（未解析符号 + 签名 + 虚拟序号）。
  `flags` 实际是 `uint32_t`，所以新表用 `0x100` / `0x200`，**header 布局没动**。

- `$import <lib.msrt>` 只读对方的**签名表**，调用编成虚拟序号；`jms link a.msrt b.msrt -o app.msrt`
  平移函数序号、按名字解析导入、并**比对签名**（不一致直接拒绝）。

- 端到端用例：`lang_mdll_lib.jms` 导出 `triple`/`add2`，`lang_mdll_main.jms` 导入调用，链接后得 63。


**mdll 与 .msrt 分离 + 数据段（映像 v6）**

- 两种文件：`.msrt`（程序，有入口）与 `.mdll`（库，`--lib` 生成，必须导出符号，`jms run` 拒绝运行）。
  同一个容器、不同 magic；链接后 `.mdll` 原样保留，可被多个程序引用。

- 段布局向 ELF/PE 的节表看齐：`SIG`（签名/导出位/洞）、`LOGIC`（字典）、`DATA`（只读数据）、
  `EXPORT`（显式导出目录）、`MODULE`（模块描述）、`IMPORT`（未解析符号）、`HOOK`（启动前补丁）。

- **`DATA` 段**：字符串字面量不再内联成 `MOV_IMM64` 序列，而是进只读数据、代码里只留一条
  `STR_LIT <offset>`。指令数从 O(长度) 降到 O(1)，且引用偏移而非地址，映像仍可重定位。



- 两种文件：`.msrt`（程序，有入口）与 `.mdll`（库，`--lib` 生成，必须导出符号，`jms run` 拒绝运行）。
  同一个容器、不同 magic；链接后 `.mdll` 原样保留，可被多个程序引用。

- 段布局向 ELF/PE 的节表看齐：`SIG`（签名/导出位/洞）、`LOGIC`（字典）、`DATA`（只读数据）、
  `EXPORT`（显式导出目录）、`MODULE`（模块描述）、`IMPORT`（未解析符号）、`HOOK`（启动前补丁）。

- **`DATA` 段**：字符串字面量不再内联成 `MOV_IMM64` 序列，而是进只读数据、代码里只留一条
  `STR_LIT <offset>`。指令数从 O(长度) 降到 O(1)，且引用偏移而非地址，映像仍可重定位。


**泛型库：显式实例化 + 跨模块选择（这一轮）**

- `@instantiate(int, str)` 在模板类上声明**随包提供的绑定**。库即使没有调用点，也会生成
  `id$int` / `id$str` 并导出——这是 mdll 能承载泛型的前提。

- 使用方 `$import` 之后直接写 `id(7)`：编译器按实参类型拼出 `id$int`，找到导入符号即直接 CALL。
  找不到就**在编译期**报错，并告诉你该补哪一条 `@instantiate`：
  `library has no instance 'id$f64' for 'id': rebuild the library with @instantiate(f64)`。

- 库不导出入口：`--lib` 会把 entry 函数的 `kExported` 一并清掉，否则每个导入方都会和自己的
  `main` 撞名。



- `@instantiate(int, str)` 在模板类上声明**随包提供的绑定**。库即使没有调用点，也会生成
  `id$int` / `id$str` 并导出——这是 mdll 能承载泛型的前提。

- 使用方 `$import` 之后直接写 `id(7)`：编译器按实参类型拼出 `id$int`，找到导入符号即直接 CALL。
  找不到就**在编译期**报错，并告诉你该补哪一条 `@instantiate`：
  `library has no instance 'id$f64' for 'id': rebuild the library with @instantiate(f64)`。

- 库不导出入口：`--lib` 会把 entry 函数的 `kExported` 一并清掉，否则每个导入方都会和自己的
  `main` 撞名。


**运行期自动装载（这一轮）**

- `jms run app.msrt` 不再需要先 `jms link`：加载器读 `IMPORT` 与 `MODULE.deps`，按
  「映像目录 → 可执行文件目录 → `lib/`」找 `<dep>.mdll`/`<dep>.msrt`，在内存里完成一次链接。

- 链接结果写临时映像、执行后删除；`JMS_NO_AUTOLINK=1` 可关闭，用来观察"未解析导入"的原始行为。

- 找不到依赖时报 `cannot find module 'x' (searched the image directory, the executable directory and lib/)`，
  不是等到执行到那条 CALL 才崩。


**运行期自动装载（这一轮）**

- `jms run app.msrt` 不再需要先 `jms link`：加载器读 `IMPORT` 与 `MODULE.deps`，按
  「映像目录 → 可执行文件目录 → `lib/`」找 `<dep>.mdll`/`<dep>.msrt`，在内存里完成一次链接。

- 链接结果写临时映像、执行后删除；`JMS_NO_AUTOLINK=1` 可关闭，用来观察"未解析导入"的原始行为。

- 找不到依赖时报 `cannot find module 'x' (searched the image directory, the executable directory and lib/)`，
  不是等到执行到那条 CALL 才崩。


**内存链接：不落临时文件（这一轮）**

- `write_msrt` 拆出 `build_image`：同一个序列化器，一个写文件、一个出字节。

- 加载器加 `load_msrt_bytes` / `JER::init_from_bytes`：映像可以完全在内存里构造并执行，
  `ReadOnlyImage` 多了"自己持有字节"的模式。

- 于是 `jms run` 的自动装载**不再写临时文件**：内存里 link → 内存里加载 → 执行。

- 翻译缓存以 `content_hash` 为键，内存映像与磁盘映像天然不会串味。



- `write_msrt` 拆出 `build_image`：同一个序列化器，一个写文件、一个出字节。

- 加载器加 `load_msrt_bytes` / `JER::init_from_bytes`：映像可以完全在内存里构造并执行，
  `ReadOnlyImage` 多了"自己持有字节"的模式。

- 于是 `jms run` 的自动装载**不再写临时文件**：内存里 link → 内存里加载 → 执行。

- 翻译缓存以 `content_hash` 为键，内存映像与磁盘映像天然不会串味。


**依赖图：传递、递归、冲突（这一轮）**

- 依赖是**传递**的：`程序 → mid.mdll → base.mdll` 由加载器按广度优先补齐，`seen` 集合用来断开环。
  实测三种图形都对：两级依赖得 30、库内递归 `fact(5)` 得 120、两级泛型 `id(7)` 得 24。

- 循环依赖（a 依赖 b、b 又依赖 a）能加载并解析——加载只保证"都在场"，符号在链接时一次性解析。

- **同名冲突前移到编译期**：两个 `$import` 提供同名符号时，构建直接失败，
  `symbol 'helper' is provided by both 'dup1' and 'dup2' (link would have to pick one)`，
  而不是等到链接期才说 "defined twice"。同一个模块重复导入则视为无操作。



- 依赖是**传递**的：`程序 → mid.mdll → base.mdll` 由加载器按广度优先补齐，`seen` 集合用来断开环。
  实测三种图形都对：两级依赖得 30、库内递归 `fact(5)` 得 120、两级泛型 `id(7)` 得 24。

- 循环依赖（a 依赖 b、b 又依赖 a）能加载并解析——加载只保证"都在场"，符号在链接时一次性解析。

- **同名冲突前移到编译期**：两个 `$import` 提供同名符号时，构建直接失败，
  `symbol 'helper' is provided by both 'dup1' and 'dup2' (link would have to pick one)`，
  而不是等到链接期才说 "defined twice"。同一个模块重复导入则视为无操作。


**库格式规则（这一轮）**

- **库不需要 `main`**。`--lib` 模式下编译器不再要求入口；`jms build lib.jms -o lib.mdll --lib`
  一个函数都没有 `@entry` 也能产出可用的库（之前必须塞一个空 `main`）。

- 反过来，**库里的入口函数不导出**：它会和每个导入方的 `main` 撞名。这条在"有 `@entry` 的库"上同样生效。

- **版本闸门**：模块可以声明 `--requires-jms=N`；加载时若运行时版本低于要求，直接拒绝
  `module 'x' requires JMS image v99, this runtime is v6`，而不是执行到未知指令才崩。

- **平台闸门**：`platform` 非空且与宿主不符时同样拒绝。留空表示"通用"，这是推荐值。

- 库里的 `@edit` / `@add` 在链接后仍会生效（hooks 表随模块合并）。



- **库不需要 `main`**。`--lib` 模式下编译器不再要求入口；`jms build lib.jms -o lib.mdll --lib`
  一个函数都没有 `@entry` 也能产出可用的库（之前必须塞一个空 `main`）。

- 反过来，**库里的入口函数不导出**：它会和每个导入方的 `main` 撞名。这条在"有 `@entry` 的库"上同样生效。

- **版本闸门**：模块可以声明 `--requires-jms=N`；加载时若运行时版本低于要求，直接拒绝
  `module 'x' requires JMS image v99, this runtime is v6`，而不是执行到未知指令才崩。

- **平台闸门**：`platform` 非空且与宿主不符时同样拒绝。留空表示"通用"，这是推荐值。

- 库里的 `@edit` / `@add` 在链接后仍会生效（hooks 表随模块合并）。


**change v2：可写槽分派（这一轮）**

- `@root::change` 的本体现在同时是一个类：`slot:` 是字段，`@main` 是方法（`Root$main`）。
  `Damage(10)` = 构造对象 + 调调度器。

- `run_change()` 编译成 `IR_DISPATCH`，读一张**可写槽**：槽的默认实现是 `Root$none`（返回零值、
  并把错误码写进本体的 `__cerr`）。`$load(Root,"tag")` 用 `IR_CHANGE_SET` 把槽换成对应 thunk，
  `$unload` 换回 `Root$none`——所以运行中随时可换，`@Lchange` 走同一条路。

- 每个子 change 生成一个 thunk：`Root$impl$<tag>(this)` 按 `{参数: 槽位}` 从本体取参后调用它。
  这样槽里放的东西签名一致，可写槽才能在运行期换实现。

- 实测：`$load` 后 `Damage(10)` 得 110，`$unload` 后回到 0；native 与 template 两条轨道一致。



- `@root::change` 的本体现在同时是一个类：`slot:` 是字段，`@main` 是方法（`Root$main`）。
  `Damage(10)` = 构造对象 + 调调度器。

- `run_change()` 编译成 `IR_DISPATCH`，读一张**可写槽**：槽的默认实现是 `Root$none`（返回零值、
  并把错误码写进本体的 `__cerr`）。`$load(Root,"tag")` 用 `IR_CHANGE_SET` 把槽换成对应 thunk，
  `$unload` 换回 `Root$none`——所以运行中随时可换，`@Lchange` 走同一条路。

- 每个子 change 生成一个 thunk：`Root$impl$<tag>(this)` 按 `{参数: 槽位}` 从本体取参后调用它。
  这样槽里放的东西签名一致，可写槽才能在运行期换实现。

- 实测：`$load` 后 `Damage(10)` 得 110，`$unload` 后回到 0；native 与 template 两条轨道一致。


**change v2 的兜底与语言扩展面（这一轮）**

- `error()` / `str_error()`：`Root$none` 把错误码写进本体的 `__cerr`，`@main` 里 `switch(error())`
  就能区分“子 change 接管了”与“落到自己”。

- 顺带修了 `switch` 的一个真 bug：subject 若在临时寄存器（如 `switch(error())`），
  case 表达式会把它覆盖；现在先溢出保存。

- `$typename 名字 = 类型;`：编译期别名，支持链式（`counter = number`、`number = int`），
  可指向内建类型或类名。`.msh` 里终于能定义 `size_t` 这类名字（之前会被当成类）。

- **未知逻辑标号改为警告**（`@entri` 不再静默），构建继续。

- `docs/LABELS.md` 记录了两件事：`.msh` 能定义什么、以及“库声明标号 → 编译器把类信息交给它”
  的机制（`$label serialize ~> [handler]` + 加载期回调）。

**与手写 C 的对照，以及除法优化（这一轮）**

- 补上了缺失的分母：`tests/bench/ref_hot_int.c`（`volatile` 上界阻止常量折叠）。
  `hot_int` 上 C `-O2` 是 0.109 ms/次，JMS native 是 0.784 ms —— **14%**。
- 把除法去掉后是 0.171 ms —— **64%**。差距几乎全在 `i / 7`：C 换成乘常数 + 移位（≈3 周期），
  我们是一条 64 位 `IDIV`（≈40 周期）。
- 已实现 **`x / 2^k` → 移位**（带符号偏置，保证向零截断，`examples/lang_div_pow2.jms` 覆盖负数与边界）。
  `hot_int` 的 `/7` 不是 2 的幂，所以要靠下一步的「任意常量除法 → 乘常数」才能吃到收益。

**@Lchange 自动生效（这一轮）**

- `@Lchange` 现在是「槽的默认实现」：库只要被链接进来就生效，不需要 `$load`；
  `$load` 可临时覆盖，`$unload` 回落到它（而不是空的 `$none`）。

- `examples/lang_lchange.jms` 同时覆盖三者：自动生效、显式覆盖、卸载回落。

- 指令选择：把 `movabs r11`（常量除数）和 `cqo` 从热路径移进 `idiv` 分支，
  `hot_int` 从 216.9 µs 降到 189.3 µs。

- **性能数字更正**：`tests/bench/compare.py` 交替测 C 与 JMS 各取最小值，
  真实区间是 **57%–68%**（JMS 稳定，波动全在 C 侧）；之前那个 72% 是 C 被系统负载
  拖慢时的单次采样，作废。


**@Lchange 改走附表（这一轮）**

- 之前 `@Lchange` 写的是可写槽（slot 页），不是附表——`register_ext` 全库只有 selftest 用过。

- 现在三层优先级：**slot 页（`$load`）→ 附表（`@Lchange`）→ `$none` 兜底**。

  `ChangeSetSpec.kind`：`0` 写槽、`1` 清槽、`2` 加载期 `register_ext`。`$unload` 改成清槽，
  让分派自然回落到附表里的 `@Lchange`，而不是硬塞一个 `$none`。

- 动态库因此不再碰冻结的主表：注册只加附表项，调用点无需重定位。

- **限制**：附表当前是 `map<di, impl>` 单值，不是 v0.1.0 描述的「每库一个节点」链。
  两个库扩展同一槽位会互相覆盖，卸载粒度是槽位而非库。


**附表变成节点链 + 标定测速（这一轮）**

- `ChangeTable::Owner.ext` 从 `map<di, impl>` 改为 `vector<{lib_id, di, impl}>`：
  `dispatch` 从链尾往前找（后注册优先），`unregister_lib(lib_id)` 只删这个库的节点。

- 自检断言了多库共存：库 7 与库 8 先后注册同一槽 → 分派取 8；卸掉 8 仍能取 7。
  `lib_id` 目前恒为 0（单映像），加载器接上后即可按库卸载。

- 测速加了**标定程序**（`tests/bench/calib.c`，无分支 LCG，~3.4 ms）。
  `compare.py` 每轮先标定，再按 `min_cal / cal` 归一化，受扰轮标 `!`。

- 归一化后 4 轮：JMS 0.1954–0.2074 ms、C 0.1173–0.1246 ms → **60%**（load 1.00–1.02x）。
  之前的 57%/65%/72% 都是单轮采样，不再引用。


**远程校验分级（这一轮）**

- 以前远程只有一个全量回路：17 个文件 594 KB，网关一旦变慢就 504，整条验证链卡住。

- 现在分两级：

  - **快回路** `remote_check.py --fast`：只提交前端（`common/` + `jdk/`，9 个文件 320 KB），
    编译并 emit 映像、检查结构与指令数，不执行。十几秒出结果。

  - **慢回路**（无参数）：全量 17 个文件，跑 native == template 的所有核心用例。

- CI 的 `linux-x64-sysv` 改用快回路，深检留给手动。

- 为此把 `type_code_name` 从 `jer/runtime.cpp` 移进 `common/jms_core.h`（inline）：
  前端原本隐式依赖运行时的符号，没法单独链接。


**定长数组（这一轮）**

- `int pos[3] = {10, 20, 30};` 现在能写：一个池块 + 逐元素写入，变量本身是块句柄，
  所以已有的 `pos[i]` 路径（含运行期下标）直接复用，不需要新指令。

- 初始化列表长度必须等于声明长度，否则编译期报错；长度必须是正的整数字面量。


**`const` 与 range-for（这一轮）**

- `const name = <int>;` 在**解析期**折叠成字面量：不占槽、不进运行期，
  可以用在数组长度和 case 标签里。模块级与块级都支持，重复定义编译期报错。

- `for (auto x : arr) { ... }` 只接受**定长数组**：长度写在声明里，所以循环直接
  按常量展开，没有循环计数、没有长度查询，元素偏移是常量。

- `examples/lang_const_foreach.jms` 把两者串起来（53）。


**`$namespace`（这一轮）**

- `$namespace game;` 之后的**顶层函数**名字带前缀（内部是 `game::damage`）。

- 同命名空间内可以先定义后裸调用（`hit` 里直接写 `damage(x)`）；外部用
  `game::damage(3)` 显式限定。`main` 例外，始终留在全局，否则入口找不到。

- 边界：只处理顶层函数。类、change 根、`@logic` 绑定目前不进命名空间；
  跨模块（`$import`）的限定名还未接。


**容器协议 v0：`alen`（这一轮）**

- 新指令 `IR_ALEN`：返回池块的**元素数**（`bytes / 8`）。它与 `len` 分开——
  `len` 是字符串长度（扫 NUL），`alen` 是数组长度（无终止符）。

- `for (auto x : arr)` 仍只接受**定长数组**（能编译期展开）。运行期长度的块
  给出明确提示：用 `while (i < alen(a))`。

- 原因说清楚：生成运行期循环要保证外部变量跨迭代存活，而当前寄存器窗口
  （`C = 8`）没有为这件事设计。硬做出来的版本先把外部变量挤掉，结果是错码，
  所以宁可报错也不生成。


**容器协议 v0 完成（这一轮）**

- 修好了两个真正的 bug：`ICMP` 的 bit3 是「右操作数是立即数」而不是「返回 Bool」；
  `LOAD` 的偏移放在 `b` 寄存器时必须用 `imm=-1` 标记（我写成 0，于是永远读 `a[0]`）。

- 任意池块现在都能迭代：定长数组编译期展开；运行期长度的 `valt` 用 `alen` 驱动
  一个真循环，骨架只占 r0–r2，循环体可以用 r3–r7。

- 之前那次「撤回」的结论作废——不是寄存器窗口不够，是标志位用错了。


**容器协议显式化（这一轮）**

- 类只要实现 `__len()` 和 `__get(int)`，就能被 `for (auto x : c)` 迭代。

  两种元素类型都支持：定长数组（编译期展开）和 `valt`（`alen` 驱动真循环）；
  现在再加一种——**用户类**（通过 `__len`/`__get`，走普通方法调用）。

- 意义：容器从此可以是**纯库代码**，编译器不需要为每种容器开特例。
  `map` 的前置条件就在这里。


**`map<str,int>`（这一轮）**

- `lib/map.msh`：`MapStrInt` 是**纯库代码**——键值双数组 + 线性查找 + 容器协议，
  编译器没有为它加任何特例。

- 迭代产出 `MapEntry`（`str k` / `int v`），所以 `for (auto e : m) { e.v }` 直接可用：
  元素类型由 `__get` 的返回类型决定（`JFunc::ret_type_name`）。

- 新增内建 `sset(a, i, s)` / `sget(a, i) -> str`：把字符串句柄存进池块。
  通用下标路径刻意保持 int 语义，所以字符串槽单开一对。

- 限制：容量在工厂里固定（`alloc` 只接受字面量），没有增长；查找是线性的，
  不是哈希。


### 12.3 剩余边界（如实列出，不宣称「完全一致」）

1. **3.4 后端**：ARM64 / RISC-V 只有描述符、无指令选择器（明确拒绝，不写未经验证的机器码）；需要 ARM64 云 runner 配合。
2. **3.2 自检语义**：Win64 上无法对 COW 文件视图提权，因此 INV-2 守卫用可写影子副本注入验证，而非真的写入只读页；正常执行路径的映像仍是 OS 只读。
3. **私有扩展**：`flags.bit2..bit5` 四张追加段、16 B `MsrtFfiCallbackRecord`（`target_func`）、`FFI_HANDLE=13`、`type:name@offset` 字段语法，规范附录 B 未定义。
4. **前端剩余**：`.jms` 已有反引号字符串与 `${}` 插值（int / bool / f32 / f64 / full）、嵌套块作用域、`alloc(n)` + 动态下标、`for/break/continue`、位模式浮点**专用 IR**（f32 / f64 / Q64.64 full 四则与比较，均有服务桩机器码路径）、移位 `<<`/`>>`；仍无结构体/泛型、全局变量、模块与标准库；`int`↔浮点保持显式（`to_int`/`to_f64`/`to_f32`/`to_full`），插值仍只支持标量。
5. **白皮书 13.1/13.2 状态滞后、11.4 性能报告、13.4 语言规范**：白皮书未动；实现侧的差异清单、测量边界与语言说明分别见 `docs/STATUS_DELTA.md`、`docs/PERFORMANCE_BASELINE.md`、`docs/JMS_LANGUAGE_SPEC_NOTES.md`。是否出 v1.2 由规范侧决定。

### 12.4 远程跨平台验证（不占本地内存）

本机是 Windows x64，无法执行 SysV 调用约定的机器码，也无法覆盖 POSIX 的 `mmap/mprotect` 分支。按用户要求改在**免登录的远程 Linux 编译器**（Wandbox，隔离容器）上实测：

| 资产 | 作用 |
|---|---|
| `tests/remote/remote_check.py` | 把核心运行时 15 个文件（约 250 KB）扁平化后上传 gcc-head，在云端 Linux 编译并运行；不需要本地编译器、不下载依赖 |
| `tests/remote/ffi_stub.cpp` | 云端镜像没有 libffi 包，用仅用于远程的桩替换 `jer/ffi.cpp`；真实桥接仍由本地全量回归覆盖 |
| `.github/workflows/ci.yml` | 推到公开 GitHub 仓库后自动跑 Linux x64（原生 SysV 全回归）、Linux ARM64（模板桩 + 拒绝路径）、Windows MSVC 三条 job；公开仓库 runner 免费且有 16 GB 内存 |

**实测结果**（可复跑：`python tests/remote/remote_check.py`，transcript `https://wandbox.org/permlink/m6UpLqlfk39ZtRWc`）：

```
PASS protocol selftest (5.1/5.2/5.5/5.7/7.3)
PASS 22 个核心用例（arith / loop / core_* / lang_*）
     全部 native == template（单精度 lang_f32 需真实 libffi，仅在本地覆盖）
platform=x86-64/sysv  budget=8
REMOTE_CORE_CHECK_PASS
```

**这次远程验证抓到本地完全看不到的真实 bug**：SysV prologue 的 `mov r13, rdi` 被误编码为 `4D 8B F7`（REX.R/B 用反，实际写入 r14），导致 ctx 指针错乱、首个 native 示例 SIGSEGV。改为 `4C 8B EF` 后 7 个示例全部通过。这正说明「程序向规范靠近」必须配合目标平台实测，不能只在宿主架构上自证。

**后续各轮新增的跨函数 `CALL`、`full`/`f64` 算术、插值**也在云端复跑通过：22 个用例（含递归 `core_calls`、Q64.64 运算与装箱返回、`full` 参数对、显式转换、标量插值的字节级断言）在 gcc-head 上 native == template，`REMOTE_CORE_CHECK_PASS`，本轮 transcript `https://wandbox.org/permlink/m6UpLqlfk39ZtRWc`。中途 Wandbox 曾连续返回 504 / `crun: Resource temporarily unavailable`（服务端资源不足），恢复后一次通过。Linux x64/ARM64 的完整覆盖由 `.github/workflows/ci.yml` 在有仓库时提供。

以上差距是**下一步清单**，不是靠改写白皮书来抹平的。
