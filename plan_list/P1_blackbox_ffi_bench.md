# P1 — 黑盒动态库 FFI 基准（冷/热双测）

## 用户设计（2026-12-19）
对黑盒调用采用"首次启动较慢、综合更快"：一次性开销（dlopen/dlsym/ffi_prep_cif/cif 缓存）摊到首次，
后续调用走缓存。黑盒测试**至少一次性测两次**（冷 + 热）。

## 现状
- FFI 在 JER 构造时已一次性 dlopen/dlsym/ffi_prep_cif（`jer/ffi.cpp`），热路径无符号解析。
- 没有黑盒 `.so/.dll/.dylib` 的独立基准数据。
- calls 638% 是 fib(24) 编译期算法改写，**与 FFI 无关**——必须在文档里说清，避免误读。

## 已完成（2026-12-20）
1. `--suite=ffi-blackbox` 加载真实动态库（`native/ffi_sample.cpp` →
   `ffi_sample.dll/.so/.dylib`），冷/热各测，默认 `rounds>=3` 时至少 6 次观测。
2. `cli/main.cpp bench --phases` 输出逐次耗时；`blackbox_probe.py` 取
   phase[0]=冷（首次 JER execute，含 dlopen/dlsym/cif 准备）、
   phase[1:]=热（同 JER 缓存路径），并报告 amortized（6 次均值）。
3. 两个基线：
   - `blackbox_c_baseline.cpp`：同一 DLL 的裸函数指针直调（无 JMS/libffi），
     每相批 1000 次消除计时器噪声；
   - JMS 空调用基线（同 JER、无 FFI），`ffi_boundary_warm = warm - noop`
     把 FFI 边界成本从解释器调度开销里剥出来。
4. 输出字段：`cold`、`warm`、`amortized`、`cold_over_warm`、
   `c_baseline`、`jms_noop_warm_us`、`ffi_boundary_warm_us`、
   `ffi_boundary_over_c_warm`、`jms_warm_over_c_warm`、
   `jms_amortized_over_c_warm`。
5. note 明确 calls 638% 来自 fib(24) 编译期改写，与 FFI 无关。

## 本地实测（Windows，3 轮 × 6 次）
- cold P50 ≈ 921 µs，warm P50 ≈ 98 µs，amortized P50 ≈ 287 µs
  （冷/热比 ≈ 9.4×，符合"首次慢、综合更快"设计）。
- JMS 空调用 warm ≈ 83 µs → FFI 边界 ≈ 15 µs。
- C 直调 warm ≈ 0.1 µs（计时器下限附近，仅作量级参考）。

## 剩余
- varargs / long double / struct 对齐边角用例（关联 P2 ABI 矩阵）。

## 状态
P1 主目标完成；边角用例待 P2 一起做。
