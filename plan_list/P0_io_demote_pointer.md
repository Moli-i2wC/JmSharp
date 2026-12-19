# P0 — I/O 降级 + nullptr 指针语义

## 用户设计（2026-12-19）
- 数据移到磁盘后，**指针不重置**（句柄保持不变）。
- 访问时可能返回错误信息；用 `nullptr` 表达"已卸载/不可访问"。
- 只补 I/O 降级并**关联到相关函数**，不做自动 GC。

## 已完成（2026-12-20）
- `$Core::GC::demote(h)`：`b->data=nullptr`、`state=FLASH`、字节写入 `flash_`。
- `track/untrack/pin/unpin/demote` 改用 `block_meta()`（只查元数据），
  不再因为 `get()` 的透明 load 意外把冷块焐热。
- **原生内联 LOAD/STORE 加 state 守卫**：`cmp byte [Block.state], RAM`，
  FLASH 时跳服务慢路径，绝不解引用 `nullptr`（`ld_cold_guard`）。
- **可配置冷访问策略**：默认透明 load（向后兼容）；
  `JMS_COLD_STRICT=1` 时访问 FLASH 抛 `EK_HANDLE` 明确报错。
- 新增 JMS 层 `$Core::GC::load(h)`（IR_GC sub-op 10），在两种策略下都能
  按同一句柄显式恢复，供严格模式使用。
- guard：`tests/run_tests.py::run_cold_access_check` 覆盖 nullptr 守卫、
  严格报错、显式恢复；`io_demote_probe` 覆盖幂等、句柄稳定、pin 保护。
- 测评器 `--suite=io-demote` 输出 P50/P99 与全部语义布尔量。

## 实测（本地 Windows，20 轮）
- demote P50 1.0 µs / P99 2.6 µs；load P50 1.1 µs / P99 1.8 µs。
- data_nullptr_after_demote=true、handle_stable=true、demote_idempotent=true、
  pin_blocks_demote=true、strict_cold_access_reports_error=true、
  strict_load_recovers=true。

## 剩余（不在本轮）
- 真磁盘 I/O 路径（当前 `flash_` 是 RAM 容器）：磁盘满/只读/权限与写放大测量。
- MemoryPool 无 mutex——并发卸载不安全，需要外部同步约定。

## 状态
P0 代码完成；磁盘 I/O 与并发留作后续。
