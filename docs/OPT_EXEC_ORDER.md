# 执行顺序（按收益排序）

日期 2026-12-14。基于 docs/OPT_PLAN_BACK3.md 的可行性分析，固化执行顺序。
每步完成后全量回归 95 examples + 98 guards，并记录四维度比值。

## 排序表

| 序 | 项目 | 目标维度 | 预期收益 | 风险 | 状态 |
|---|---|---|---|---|---|
| 0 | 重建二进制 + 确认 TABLE_JUMP 形态 | 全部(先决) | 解锁可信基线 | 无 | 进行中 |
| 1 | SPILL→RELOAD 相邻对 peephole 折叠 | sparse 1%→5-15% | 高 | 低 | 待做 |
| 2 | 云端 workflow_dispatch 10-round 基准 job | 测量基础设施 | 中(数据可信) | 低 | 待做 |
| 3 | 按需 GPR push/pop（liveness 驱动） | calls 7%→15-25% | 中高 | 中(ABI) | 待做 |
| 4 | LOAD 去冗余检查（编译期已知安全） | sparse 叠加 | 中 | 中 | 待做 |
| 5 | pow2 MOD 去 service 审计 | sparse 叠加 | 低 | 低 | 待做 |

## 不做（已证伪，见 PROPOSAL_REVIEW.md / OPT_PLAN_BACK3.md）
- 分支 CPU 化（JMS 已是 native 间接跳转，C 同构，随机目标固有成本）
- 编译期虚拟化内存分配（与 handle 稳定性/try回滚/禁止移动 block 冲突）
- 运行时 0 开销插件槽（与可插拔互斥，破坏 INV-1 确定性）
