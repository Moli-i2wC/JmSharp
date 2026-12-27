# P1 自由度与运行速度优先：剩余项收口

- 级别：P1
- 状态：done
- 决策原则：自由度、运行速度优先；保持既有 95 examples + 170 guards 与基准不回退。

## 范围与结果

| 项 | 结果 |
|---|---|
| `full` 返回值池块装箱 | 改为 `(r0, r1)` 寄存器对返回：`IR_RET flags=1`（hi=src1, lo=src2），`IR_CALL flags=1` 经 `NativeContext::full_ret_lo` 传低半；三后端同步，消除每次调用一次池分配+两次 LOAD+FREE |
| E4 参数预算写死 | >8 参数自动打包进 `valt` 池块，r7 传句柄；上限提升至 64 参数，ABI 不变 |
| C6 `again` 逃逸句柄 | `IR_TRY_END` 收集仍存活的逃逸句柄，`IR_AGAIN` 通过 `rollback_to(wm, keep)` 保留 |
| D7 钩子硬编码 | `@edit/@add` 允许任意 `$Core::<Object>` 或已声明类；仅内置对象保留成员表校验 |
| B1/B5 `type` 值交互 | `type t = list[0]` / `type t = other_type` 编译期解析；单 `type` 形参支持 |
| B4 `.cls` 方法表 | JCLS v3 追加方法签名段，`class_layout_hash` 纳入 |
| 闭包引用捕获 | `[&x](...)` 通过 `__env` 保存栈指针，读写走 `IR_ADDR_LOAD`/`IR_ADDR_STORE`，共享可变状态 |
| D4 range-for | 迭代器协议（`@logic begin/end`）优先于 `size()/get()` 与 `__len()/__get()` 兼容糖 |
| E1 双前端统一 | `validate_program()` 统一校验 `.msa` 与 `.jms` 产物 |
| E2 函数索引稳定性 | 折叠确定性保持；外部按 `sigs` 名称表解析索引 |
| E3 死寄存器枚举 | 已删 REG_GPU/REG_CALLBACK |
| E5 IR_STORE 双编码 | `store_imm` / `store_dyn` 统一构造约定 |
| E6 `--platform` 构建期绑定 | `build --platform=NAME` 写 16B `FLAG_PLATFORM_FP`，运行期拒绝错平台（可显式 `--platform=` 覆盖） |
| `full` 128 位返回 | 本轮已实现寄存器对返回，不再装箱 |

## 验收

- `python tests/run_tests.py`：`95 examples + 178 guards passed`（新增 `run_freedom_speed_guards`，9 项）。
- 基准 `--check --soft` 无回退；`examples/lang_full_return.jms` native/template 一致。
