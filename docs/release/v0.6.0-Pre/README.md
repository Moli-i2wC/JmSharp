# JmSharp v0.6.0-Pre

**自由 · 速度 · 占用** —— 把「运行中替换实现」做成语言语法，并自己发射
x86-64 / ARM64 / RISC-V 机器码的系统级语言原型。

> 预发布，不可用于生产。95 示例 + 129 防护 + 四平台 CI 全绿；
> 云端 10 轮四维基准全部达到 C -O2 的 70%+。

## 立刻试

```bat
tools\run_examples.bat 09                              :: 热替换示例
bin\jms-win64-msvc.exe selftest                        :: 内置自检
python tests\run_tests.py --bin bin\jms-win64-msvc.exe :: 全量回归 (95 + 129)
tools\bench_all.bat                                    :: 全 suite 基准
```

编译/运行任意 `.jms`：

```bat
bin\jms-win64-msvc.exe build examples\tutorials\01_hello.jms build\hello.msrt
bin\jms-win64-msvc.exe run   build\hello.msrt --engine=native
bin\jms-win64-msvc.exe run   build\hello.msrt --engine=template
```

## 目录

| 路径 | 内容 |
|---|---|
| `bin/` | MSVC / MinGW 双工具链 `jms`、libffi 3.8.0 DLL、FFI 示例 DLL、ABI v1 后端插件样例 |
| `examples/` | 97 个回归示例（`.jms`/`.msa`）、`tutorials/` 40 个编号入门示例、`lib/` 库模块 |
| `tools/` | 示例与基准批处理、`speed_check.exe` |
| `tests/`, `build/`, `native/`, `third_party/`, `jer/` 等源码 | 完整回归与基准工具链、C++ 源码与 `CMakeLists.txt` / `build.sh`（`build/jms.exe` 与 `bin/jms-win64-msvc.exe` 相同） |
| `docs/` | 发布说明 `PRE_RELEASE_v0.6.0.md`、宣传稿、用法、白皮书 v1.1、基准证据与平台矩阵 |

## 关键数字（云端 Linux x64，10 轮同轮校准）

| 维度 | best JMS/C | median JMS/C |
|---|---|---|
| arith | 80.3% | 91.4% |
| branch | 87.0% | 90.1% |
| sparse | 153.7% | 161.0% |
| calls | 493.1% | 527.5% |

冷编译比 `gcc -O2` 快 11.26–15.19x；`arith` 映像 339 B / 机器码 425 B。

详情见 `docs/PRE_RELEASE_v0.6.0.md`；仓库与源码：https://github.com/Moli-i2wC/JmSharp

许可：GPL-3.0-or-later，附加署名条款见 `NOTICE`。
