# 性能验证基线（实现侧，非规范）

> 对应白皮书 11.4。白皮书自己把性能数据标为「未产出」，所以这里只建立
> **可复现的测量方法和当前边界**，不伪造任何结论，也不改动白皮书。

## 1. 当前可观测的指标

`jms run <msrt> --engine=native|template` 输出 `result`、`steps`、`engine`、
`code_hash`。`steps` 是解释器/服务桩实际执行的 IR 步数；native 轨道只有
服务桩调用与后向跳转检查会计步，因此它反映的是**解释开销**，不是机器码
指令数。

一次轻量采样（Windows x64，MSVC 2026 Release，每项 9 次取中位数；含进程
启动与映像加载）：

| case | native steps | template steps | 墙钟中位数 native / template |
|---|---:|---:|---:|
| arith | 0 | 4 | 54.1 / 58.3 ms |
| loop | 32 | 68 | 57.2 / 52.1 ms |
| core_calls | 10 | 155 | 50.8 / 50.9 ms |
| core_spill | 0 | 92 | 45.8 / 45.1 ms |
| ffi_source | 1 | 25 | 57.2 / 51.4 ms |

**结论边界**：约 50 ms 的进程启动与加载开销完全淹没了这些小程序的执行
差异，所以上表只能证明「两轨结果一致、步数差符合预期」，**不能**作为
native 比 template 快多少的证据。

> **更新（P0 之后）**：进程内基准已经落地为 `jms bench`，方法与首批数据见
> [`BENCHMARKS.md`](BENCHMARKS.md)。结论仍然反直觉：短程序与浮点/数组/调用
> 密集的代码上 native **更慢**（服务桩 + 每次 execute 的固定成本），只有纯整数
> 长跑循环更快（`hot_int` 1.30x）。本节下面的「需要补的测量」第 1 条已完成。

## 2. 11.4 需要补的测量

1. ~~**进程内基准**~~ **已完成**：`jms bench` + `tests/bench.py`（p50/p95，
   线性自检证明启动开销已排除）。p99.9 仍缺——需要远多于 200 次的样本。
2. **对照基线**：`-O0`、`-O2` 的等价 C++ 实现；V8 / HotSpot 等价程序。
3. **GC 开启/关闭对照**：5.7 明确要求安全点停顿单独测量，**不得**笼统
   宣称「无停顿」；当前 `migration_enabled` 默认关闭。
4. **参数灵敏度**：5.2/5.3/5.6 的 `k_*`、`K_2BASE`、`K_SPACE`、δ 阈值。
5. **跨后端**：x64/Win64 与 SysV 在同等工作负载上的差异。

## 3. 可复现命令

```bash
python tests/run_tests.py --bin build/jms.exe          # 正确性，非性能
python tests/remote/remote_check.py                    # 云端 Linux 正确性
jms run build/loop.msrt --engine=native --trace        # 观察步数
jms bench build/hot_int.msrt --engine=native --iters=5 --warmup=1   # 计时
python tests/bench.py --bin build/jms.exe --check      # 与基线比较（±3x）
```

白皮书 11.3（「解释式/翻译式双基线先测起来」）已经到「双轨可运行、步数可观测、
进程内计时可用」；11.4 的正式报告仍需等价 C++ 对照与跨后端数据。
