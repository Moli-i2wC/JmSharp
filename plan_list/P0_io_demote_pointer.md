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

## 磁盘 FLASH（2026-12-20，完成）
- `JMS_FLASH_DISK=1` 把 demote 的字节真正写入文件（默认目录 `<exe>/jms_flash`，
  可用 `JMS_FLASH_DIR` 重定向）；写失败时**先写盘再释放 RAM**，块保持原样。
- 读失败抛 `EK_IO`，句柄与 FLASH 状态不变；`free()` 删除对应文件。
- 新增 JMS 层 `$Core::GC::{flash_writes,flash_reads,flash_write_bytes,
  flash_read_bytes}`（IR_GC sub-op 11..14）暴露写放大计数。
- `io_demote_probe` 注入 `JMS_FLASH_FAIL_WRITE/READ=1` 验证两条失败路径。
- 实测（本地 Windows，5 轮）：磁盘 demote P50 6.7ms / load P50 0.31ms；
  6 次写/读共 24576 字节；`write_failure_keeps_ram=true`、
  `read_failure_reports=true`、`handle_stays_flash=true`。
- `run_tests.py::run_disk_flash_check` 覆盖真实文件往返 + 计数器。

## 剩余
- MemoryPool 无 mutex——并发卸载不安全，需要外部同步约定。

## 状态
P0 全部完成（含磁盘 I/O 与失败路径）；并发约束留作后续。
