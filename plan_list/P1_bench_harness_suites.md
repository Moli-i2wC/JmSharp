# P1 — 测评器启动参数分维度

## 用户指令（2026-12-19）
"这些东西全部做到测评器里，用启动时参数区分。"

## 目标
一个测评器入口，按 `--suite=<name>` 分流各维度，CI 可单独跑：

| suite | 内容 | 状态 |
|---|---|---|
| `core` | 现有四维度 arith/branch/sparse/calls（默认） | 已有 |
| `ffi-blackbox` | 黑盒动态库冷/热双测 | 待实现 |
| `io-demote` | I/O 降级 + nullptr 指针语义 + 延迟 | 待实现 |
| `platform` | 多平台 emitter/ABI 矩阵（当前只做拒绝验证） | 待实现 |

## 实现位置
- CLI: `cli/main.cpp` 的 `cmd_bench` 加 `--suite=` 参数（默认 core）。
- Python: `tests/bench/` 下新增 `bench_suites.py` 调度，复用 `compare_dims_clean.py`。
- 每个 suite 输出 JSON，字段含 suite 名、冷/热、统计量与原始逐轮值。

## 验收
- `jms bench <msrt> --suite=ffi-blackbox --json` 等分别可用。
- 未知 suite 报明确错误并列出可用值。
- CI 可按 suite 拆分 job（后续）。

## 状态
进行中。
