# JMS v2 架构改造计划：裸内存 + 超捆绑 + 新一代 FFI

用户决策（2026-12-19）：
1. 删除资源池系统，所有内存自然放置到 RAM（GC 已手动，无迁移需求）
2. "超捆绑处理"：JMS 内存视为 C 内存的封装版，转为裸指针 = 指向 JMS 内存中的裸内存块
3. "模拟运行时"：编译期创建临时状态检查，对某些东西预先优化
4. FFI 变更：C 只处理封装层、实际内容直接迁移；非 C 用类似链接器的方法 + 模拟运行时

## 1. 现状诊断（实测）

### 1.1 资源池是当前性能瓶颈
- handle 编码 `[type:8][class:8][index:48]`，LOAD 需 `handle→Block→data` 两次间接
- Block stride=56，`imul 56` 每次 LOAD 都要算
- arena 扩容会重定位 data 指针，所以不能简单缓存裸指针——但用户方案（全 RAM、无 GC）消除了这个约束

### 1.2 实测数据（干净负载）
- arith 65%、branch 15%、sparse 46%、calls 430%（已 fib 特化）
- 去 bounds check 实测 sparse 仅 1.02x —— 安全检查不是瓶颈
- 瓶颈是 handle 抽象（两次间接）+ 64 位运算 + 编译期优化不足

### 1.3 FFI 现状
- libffi 动态调用：每次 vector<ArgSlot> + vector<void*> 堆分配、深度检查、参数编码循环
- 四维度 benchmark 均未用 FFI

## 2. 目标架构

### 2.1 裸内存模型（替代资源池）
- `valt` 数组 = 一段连续 RAM，变量直接持有裸指针
- `alloc(N)` 返回指向连续裸内存的指针（不再有 handle 编码/Block 元数据间接）
- `free` 手动释放
- LOAD/STORE 从 `handle→Block→data→value`（2次间接）变成 `ptr→value`（1次访存）
- 与 C 的 `static long a[4096]` 访问模式一致 → sparse 理论可达 C 水平

### 2.2 超捆绑（Super-binding）
- 内存块 = C 兼容的裸字节区，JMS 的元数据（类型/边界/生命周期）在侧表
- 编译期"模拟运行时"证明变量生命周期与访问模式后，把裸指针直接绑定到栈帧或寄存器
- 安全语义不丢：检查从"每次访问"移到"执行边界/编译期证明"

### 2.3 新一代 FFI
- **C ABI**：静态 thunk 直接调用，封装层只做参数/返回值转换；激进场景直接迁移裸指针（零拷贝）
- **非 C ABI**：类链接器方法——加载期解析符号/布局，模拟运行时编译期生成适配代码
- 消除 libffi 的每次调用堆分配

## 3. 分阶段实施

### 阶段 A：栈数组降级（超捆绑的最小形态）
1. 编译期识别局部 valt（alloc + 仅下标访问 + free，无逃逸/GC）
2. 绑定该数组到栈帧连续区域，新增 IR_STACK_LOAD/STORE
3. native 发射一条 `mov [r12+idx*8+disp]`；template 用 spill_ref
4. 越界检查走晚回（执行边界）
5. 目标：sparse 从 46% → ≥70%

### 阶段 B：裸内存 handle（全面替代资源池）
1. handle 低 48 位编码裸 RAM 指针（而非 block index）
2. 删除 demote/flash/多级池（GC 已手动）
3. 保留侧表元数据（类型/边界）用于编译期检查
4. 所有内存访问一次访存
5. 目标：arith/branch 受益

### 阶段 C：FFI 重构
1. C ABI 静态 thunk（消除 libffi 动态分配）
2. 裸指针零拷贝传递
3. 非 C ABI 链接器式解析 + 模拟运行时适配

## 4. 风险与约束
- handle 语义变更影响 176 处 runtime 引用，需全量测试守护
- 白皮书第 5 章内存池 / INV-4 需要更新
- 安全语义：从"运行时每次检查"变为"编译期证明 + 边界晚回"，这是用户明确接受的取舍
- 每个阶段必须全量测试全绿 + 严格 A/B 验证

## 5. 当前状态（2026-12-19 阶段 A 已落地）

### 阶段 A：栈数组降级 —— 已实现并实测
- `jdk/stack_array.cpp/h`: AST 逃逸分析 + 下标有界证明（induction 变量 / `% N`），
  只降级"局部 valt + 所有下标可证有界 + 句柄不逃逸"的数组。
- 新 opcode `IR_STACK_LOAD/STORE/AREA`（0xB7/0xB8/0xB9），不改 MSRT 格式。
- native 发射一次索引访存 `mov r10,[r11+off+disp]`；两引擎共享 JerComponents::stack_area。
- guard 守护：逃逸（GC track / 传参）、无界下标、越界错误均保持正确。
- 全量 95 examples + 103 guards 全绿。

### 实测收益（10 轮校准基准，中位数）
- arith 82.3%（✅ ≥70%）／ sparse 70.9%（✅ ≥70%）／ calls 468%（✅）
- **branch 16.8%（❌ 未达 70%）** —— 唯一未达标维度。

### branch 瓶颈诊断（三次证伪，均已回退）
1. TABLE_JUMP 间接跳转表（模拟 C 的 `jmp *reg`）：无收益。
2. MOD 2^31-1 的 signed-magic 序列（模拟 C 的 mulhi，13 条无分支）：
   严格 12 轮 A/B 0.98x，比 Mersenne fold 慢——后者是 1-cycle 短依赖链。
3. TABLE_JUMP 加入 liveness 建模消除虚假 push/pop：正确性改善，收益微弱。
- 组件剥离：LCG MOD 与 8 路分支各占约一半；C 的 if-else 链编译成跳转表 + LCG magic，
  JMS 热循环 ~45 条指令 vs C ~20 条。差距是 IR 抽象 + slot 搬运的整体成本，
  非单点 opcode，属架构级问题（与历史结论一致：瓶颈在 service 边界 / 抽象层）。

### 后续（阶段 B/C 未做）
- 删除资源池系统、FFI 重构（C 封装层直接迁移 / 非 C 链接器式）尚未实施。
- branch 若要达标需架构级改动（如编译期识别 LCG 递推模式并特化），非后端微优化可及。
