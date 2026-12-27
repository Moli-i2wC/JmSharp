# plan_list — 待办与优先级（大工程统一入口）

从 2026-12-19 起，所有跨版本/跨平台的**大工程**先在此登记，排优先级，再进入实现。
单一模块的小修不登记。每个待办一个文件：`P<优先级>_<主题>.md`，含：目标、动机、范围、验收、状态。

## 优先级定义

| 级别 | 含义 | 触发条件 |
|---|---|---|
| P0 | 正确性/安全阻塞 | 会出现错误结果、UB、崩溃、跨平台无法构建 |
| P1 | 对外可信度 | 基准/文档会被误读，缺关键证据 |
| P2 | 平台覆盖 | 新平台 emitter、ABI 边角 |
| P3 | 体验/工程性 | 启动时间、尾延迟、调试信息、工具链 |

## 当前待办

| 文件 | 主题 | 级别 | 状态 |
|---|---|---|---|
| [P0_io_demote_pointer.md](P0_io_demote_pointer.md) | I/O 降级 + nullptr 指针语义 | P0 | done（含磁盘 FLASH/失败注入；并发约定见下） |
| [P1_bench_harness_suites.md](P1_bench_harness_suites.md) | 测评器启动参数分维度 | P1 | done（core/ffi/ io/platform/abi 五套 + --suite=all） |
| [P1_blackbox_ffi_bench.md](P1_blackbox_ffi_bench.md) | 黑盒动态库 FFI 基准（冷/热双测） | P1 | done（冷/热/amortized + C 直调 + noop 基线） |
| [P2_platform_abi_matrix.md](P2_platform_abi_matrix.md) | 多平台机器码/ABI 矩阵 | P2 | done（x64 win64/sysv + ARM64 + RISC-V 发射器、内联 CALL/LOAD/STORE/DISPATCH、holder 槽位语义与四平台 CI 全绿） |
| [P1_env_system.md](P1_env_system.md) | 环境系统补全（入口环境列表 / 启动期环境对象 / 闭包环境对象） | P1 | done |
| [P1_freedom_speed.md](P1_freedom_speed.md) | 自由度与运行速度优先：剩余项收口 | P1 | done |

## 约定

- 任何"大工程"开工前，先在此建条目并写清验收标准。
- 完成后状态改 `done`，但文件保留作为决策记录。
- 测评器（tests/bench/）的每个 suite 都要能单独用启动参数跑，便于 CI 分流。
