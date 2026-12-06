# JMS 技术白皮书

**版本：** 1.1.0
**作者：** Lost_Forest
**原版日期：** 2026-10-31
**修订日期：** 2026-11-14
**分类：** 编程语言执行架构
**文档状态：** 架构规范（设计论证），不含实测性能数据

---

## 文档定位

本文论述 JMS 的**执行架构**：源码如何被优化为平台无关的中间表示，中间表示如何在加载期被机械地映射为目标平台机器码，以及运行期动态性、内存管理与跨 ABI 互操作如何在「IR 永不修改」的前提下成立。

本文**包含**：架构不变量、IR 与文件格式规范、JER 组件契约、运行时机制的数据结构与协议、性能模型与验证方法、架构能力对比、已知局限。

本文**不包含**（由独立文档承载，见 13.4）：
- 语言形式化语义：类型系统、求值顺序、并发内存模型、异常语义（→《JMS 语言规范》）；
- 实测性能结果（→《JMS 性能验证报告》，按 11.4 协议产出）；
- 各平台后端与桥接库的完整编码表（→《JMS 平台后端规范》《JMS ABI 桥接规范》）。

> **重要**：v1.1 中所有性能数字与等级判断均为**设计目标或模型预期**，不是测量结果。任何「接近 -O2」「约 93KB」「O(n)」等表述都应在 11.4 的验证协议下被证实或修正后才能作为结论引用。

## 阅读约定：断言标注

为避免「结论已隐含在前提中」，本文对关键判断标注其证据类型：

| 标注 | 含义 | 可检验性 |
|------|------|----------|
| 【目标】 | 设计意图，非事实陈述 | 由验证协议判定达成度 |
| 【性质】 | 由架构不变量演绎出的性质 | 给出前提与可检验条件 |
| 【预期】 | 依赖具体实现的性能判断 | 需实测，见 11.4 |
| 【待验证】 | 尚无原型或数据支撑的假设 | 列入 13.3 未决问题 |

## 修订说明（1.0.0 → 1.1.0）

| # | 类别 | 变更 | 动机 |
|---|------|------|------|
| 1 | 论证 | 1.2 精确化「耦合」根因，区分 AOT 的**产物耦合**与 JIT 的**时机耦合** | 单一根因原表述把「优化」误当作平台绑定的原因 |
| 2 | 论证 | 1.4 把四条决策形式化为 INV-1..INV-4，附可检验条件 | 使「性质」可被验证 |
| 3 | **断点** | 新增 2.7「寄存器契约」：公共寄存器预算 + 编译期显式 spill | 补齐「编译期已优化 → 加载期只映射 → 接近 -O2」缺失的一环 |
| 4 | 一致性 | 统一 2.1 / 3.2 / 附录 B 的 `.msrt` 二进制布局，补哈希、平台指纹、边界检查 | 原三处互相矛盾，无法实现互操作 |
| 5 | 一致性 | 3.7 重定义为「延迟翻译」，4.5 改为加载期静态分派桩，4.7 改为缓存槽失效 | 消解「JER 不做优化 / 无 JIT」与文中 JIT 机制的矛盾 |
| 6 | 正确性 | 3.3 补 REX 编码、imm64、短路标记语义；3.5 改 RW→RX 与入口编组 | 原机器码片段不可正确执行且违反 W^X |
| 7 | 一致性 | 3.6 `.ump` 补魔数/版本/指纹/哈希/校验与失效规则，路径平台无关 | 原缓存无法安全命中 |
| 8 | 闭环 | 4.6 新增 tag 分层编码、主表加载期定长、运行期扩展只进附表、分派槽协议 | 使「IR 永不变」与「运行期可扩展」同时成立 |
| 9 | 正确性 | 5.1 重定义六级为驻留/局部性策略；5.2 修正评定值方向；5.7 补引用完备性与安全点 | 原「分配到 L1 缓存级」不可实现，热对象被误下沉 |
| 10 | 闭环 | 8.4 新增侧表机制，7.3 新增句柄表，9/10 章统一桥接接口与 FFI 契约 | 使「2-ABI 对象保持原布局」与 JMS 对象头共存 |
| 11 | 诚实性 | 第 11 章改为「性能模型与验证方法」，第 12 章标注为架构能力对比，13.1/13.2 状态三态对齐，新增 13.3 已知局限 | 白皮书须自陈边界与未决问题 |

---

## 目录

**第一部分：核心架构**
- 第 1 章 总体设计（含 1.6 架构边界）*新增*
- 第 2 章 JMS IR（含 2.7 寄存器契约、2.8 IR 纯度约束）*新增*
- 第 3 章 JER（3.7 改为延迟翻译）

**第二部分：运行时机制**
- 第 4 章 Change 系统（含 4.6 分派槽与扩展闭环）*新增*
- 第 5 章 内存池系统（含 5.7 引用完备性与安全点）*新增*
- 第 6 章 逻辑栈（6.5 明确三套机制职责）

**第三部分：跨 ABI**
- 第 7 章 侵入式指针（含 7.3 句柄表）*新增*
- 第 8 章 2-ABI 系统（含 8.4 侧表）*新增*
- 第 9 章 桥接库
- 第 10 章 FFI 声明

**第四部分：性能、对比与状态**
- 第 11 章 性能模型与验证方法（含 11.4 验证协议）*新增*
- 第 12 章 架构能力对比
- 第 13 章 实现状态、已知局限与文档族（13.3/13.4 新增）

**第五部分：附录**
- 附录 A 符号表
- 附录 B 文件格式（与 2.1 / 3.2 对齐）
- 附录 C 术语表
- 附录 D 不变量与契约索引 *新增*

---

# 第一部分：核心架构

## 第 1 章 总体设计

### 1.1 设计目标

| 目标 | 定义 | 验证方式（见 11.4） | 状态 |
|------|------|---------------------|------|
| 峰值性能 | 热代码的极限速度 | 微基准几何平均与 `gcc/clang -O2` 的差距 | 【目标】 |
| 启动速度 | 从进程启动到入口可执行 | 冷启动 P50 / P99 | 【目标】 |
| 延迟稳定性 | 每次调用的响应时间分布 | P99.9 / 最大停顿 / 去优化次数（应为 0） | 【目标】 |
| 内存占用 | JER 静态代码与常驻数据 | 静态段大小 + RSS | 【目标】 |
| 跨平台性 | 同一 `.msrt` 在多个平台可执行 | 指纹不同的后端加载同一产物 | 【性质】在 INV-2 下成立 |
| 运行期动态性 | 不改写 IR 即可扩展行为 | Change 注册/卸载后无需重译 | 【性质】在 4.6 协议下成立 |

### 1.2 核心洞察

传统方案的困境源于**优化结果的表示形式**与**优化发生的时机**未被分离。需区分两种不同性质的耦合：

```
AOT：产物耦合
  优化结果与平台机器码是同一份不可拆分的产物。
  → 「已优化」与「已绑定平台」同时发生，跨平台必须为每个目标重新编译。
  → 注意：绑定平台的是「机器码产物」，不是「优化」本身。

JIT：时机耦合
  优化发生在执行/请求路径上，profiling、编译、去优化与用户代码争用同一时间轴。
  → 启动开销、预热期、尾延迟抖动。
  → 抖动还来自解释执行、类/模块加载、GC 等，不只来自优化。
```

JMS 的解法不是「取消优化」，而是把优化结果以**平台无关形式固化**，并把平台映射推迟到加载期，同时规定加载期映射为确定性、无 profiling、无重优化的机械过程：

```
编译期（JDK）：全部平台无关优化 → JMS IR（平台无关、已优化、只读）
加载期（JER）：占位符解析 + 寄存器/槽映射 + 指令选择 → 机器码
运行期：      只更新受控容器（.ump、分派槽、池元数据、ABI 注册表）
```

【性质】由于优化结果不再与平台机器码同处一份产物，同一 `.msrt` 可分发到不同后端；由于优化不在执行路径上发生，不存在预热与去优化。该性质的前提由 INV-1、INV-2 给出。

### 1.3 三层架构

```
┌──────────────────────────────────────────────────────────────┐
│                        JDK（编译器）                          │
│  .jms 源码 → 词法/语法/类型检查 → 全局优化 → 寄存器预算分配     │
│            → 显式 spill 插入 → JMS IR                          │
└──────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌──────────────────────────────────────────────────────────────┐
│                   .msrt 文件（JMS IR）                        │
│  平台无关 · 编译器无关 · 已优化 · 加载后只读 · 永不修改         │
│  虚拟寄存器 + 占位符 + 池 API + 短路标记 + 寄存器预算声明       │
└──────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌──────────────────────────────────────────────────────────────┐
│                      JER（运行时）                            │
│  加载 → 校验 → 解析占位符 → 寄存器/帧槽映射 → 指令选择 → 执行    │
│  平台特定 · O(n) 确定性翻译 · 无优化 · 静态代码预算 ~93KB        │
└──────────────────────────────────────────────────────────────┘
```

**承接箭头上的关键契约**：JDK 产出的不是「待分配的无限虚拟寄存器」，而是「已按公共寄存器预算分配、含显式溢出指令」的 IR；JER 因此只需查表映射。该契约在 2.7 定义，是「编译期优化成果能无损落到目标机器码」的保证。

### 1.4 关键设计决策（形式化为不变量）

| 编号 | 决策 | 形式化表述 | 可检验条件 | 允许的操作 / 例外 |
|------|------|------------|------------|-------------------|
| **INV-1** | JER 不做优化 | JER 不执行任何以运行期 profiling 为依据的变换 | 对同一 `.msrt` 与同一平台描述符，两次翻译产出的机器码字节完全一致 | 允许：占位符解析、寄存器/帧槽映射、指令选择、重定位、缓存槽写入、按需翻译（3.7）。例外：无 |
| **INV-2** | IR 永不修改 | 加载后 `.msrt` 映像以只读页存在，运行期写入只发生在受控容器 | 只读页无写违例；受控容器之外的状态不可变 | 受控容器：`.ump` 缓存、Change 主/附表与分派槽、池元数据与 Token、ABI 注册表与句柄表 |
| **INV-3** | 内核 ABI 无关 | `JmsKernel` 只接受 `(对象基址, 字节偏移, 宽度)`，不接受字段名、类型或调用约定 | 内核源码中不含任何平台/语言 ABI 分支 | 字段名解析、值转换、异常翻译由桥接层完成（第 9 章） |
| **INV-4** | 内存池自治 | 级别迁移、评定值更新、反向引用修复由池管理器在安全点完成 | 迁移过程不产生 IR 改写或机器码改写 | 与 GC 的边界见 5.7；迁移可整体关闭 |

由 INV-1 演绎出的性质【性质】：翻译 O(n) 确定、无预热、无去优化、峰值与稳态使用同一份代码。
由 INV-2 演绎出的性质【性质】：运行期变化（实例数、池状态、Change 注册）不改变分发产物。

> **澄清**：INV-1 禁止的是「运行期优化」，不是「运行期翻译」。3.7 的按需翻译调用的是与加载期完全相同的确定性翻译器，因此不违反 INV-1，也不构成 JIT。

### 1.5 与主流方案的对比（架构定性）

| 维度 | 纯 AOT | 纯 JIT | JMS | 性质 |
|------|--------|--------|-----|------|
| 峰值性能 | 高 | 高（预热后） | 高 | 【预期】 |
| 启动速度 | 极快 | 慢 | 快 | 【预期】 |
| 延迟稳定性 | 高 | 中 | 高 | 【性质】在 INV-1 下成立，前提见 11.3 |
| 内存占用 | 低 | 高 | 低 | 【预期】 |
| 跨平台性 | 低 | 高 | 高 | 【性质】在 INV-2 下成立 |
| 运行期扩展 | 需显式动态库/插件机制 | 支持 | 支持（Change + Mod） | 【性质】见 4.6 |

本表为架构能力对比，不是实测性能排名；定量对比见 11.4 与第 12 章。

### 1.6 架构边界（新增）

- 本文是**执行架构规范**：规定产物格式、加载/翻译契约、运行时协议。
- 「同一 `.msrt` 平台无关」的边界由 2.1 的平台指纹与 2.7 的公共寄存器预算界定：IR 不含寄存器编号、字节序相关编码、调用约定、栈帧布局、字段偏移等平台信息；这些信息以占位符或「平台描述符」在加载期注入。
- 「运行期扩展」的边界由 4.6 界定：可扩展的是**分派目标与元数据**，不是 IR 指令序列。
- 类型系统、内存模型、异常与并发语义不在本文范围（13.4）。

---

## 第 2 章 JMS IR

### 2.1 文件格式（v1.1 统一规范）

所有多字节整数为**小端**，`#pragma pack(1)`，无隐式对齐填充。格式版本 `version = 2`。

```cpp
// common/msrt_format.h  —— 注意：文件名随产物名统一为 msrt（v1.0 的 jmp_format.h 已废弃）
#pragma pack(push, 1)

struct MsrtHeader {              // 40 bytes
    char     magic[4];          // "MSRT"
    uint32_t version;           // 2
    uint32_t header_size;       // 40
    uint32_t entry_index;       // 入口函数索引
    uint32_t func_count;
    uint32_t abi_count;
    uint32_t placeholder_count;
    uint32_t flags;             // bit0 含平台指纹; bit1 含调试符号
    uint64_t content_hash;      // 除本字段外全文件哈希的低 64 位
};

struct MsrtFunctionRecord {     // 20 bytes 定长头 + 变长体
    uint32_t name_len;
    uint32_t inst_count;
    uint32_t reg_count;         // 逻辑（虚拟）寄存器数
    uint32_t scope_count;
    uint32_t spill_count;       // 编译期插入的帧槽数（见 2.7）
    // char    name[name_len];
    // IRInst  insts[inst_count];   16B each
    // Scope   scopes[scope_count]; 8B each
};

struct Scope {                  // 8 bytes
    uint32_t start_inst;
    uint32_t end_inst;
};

struct IRInst {                 // 16 bytes
    uint8_t  opcode;
    uint8_t  dst;
    uint8_t  src1;
    uint8_t  src2;
    uint8_t  flags;
    uint8_t  reserved[3];
    int64_t  imm;               // 小端；64 位完整值，见 2.2
};

struct MsrtPlaceholderRecord {  // 8 bytes 定长头 + data
    uint32_t offset;            // 文件内绝对字节偏移，指向待回填字段
    uint8_t  kind;
    uint8_t  data_size;
    uint8_t  resolve_stage;     // 0=加载期 1=首次调用 2=运行期(绑定分派槽)
    uint8_t  reserved;
    // uint8_t data[data_size];
};

struct MsrtAbiDecl {            // 变长
    uint32_t abi_name_len;      // ABI 标识符，如 "c" / "cpp_msvc"
    uint32_t lib_name_len;      // 可选库路径，0 表示由注册表解析
    // char abi_name[abi_name_len];
    // char lib_name[lib_name_len];
};

#pragma pack(pop)
```

**文件段落顺序**（严格固定，与 3.2 加载器、附录 B 完全一致）：

```
[0] MsrtHeader                         (40B, 固定)
[1] FunctionTable  func_count 条        (每条: 20B 头 + name + IRInst[] + Scope[])
[2] PlaceholderTable placeholder_count 条 (文件级表，不在函数记录内)
[3] AbiDeclTable   abi_count 条
[4] PlatformFingerprint 16B             (仅 flags.bit0)
[5] DebugSymbols                        (仅 flags.bit1)
```

设计要点：
- `content_hash` 用于 `.ump` 缓存命中与完整性校验（3.6）；
- `flags.bit0` 为**可选约束提示**，不改变「IR 平台无关」：`PlatformFingerprint` 只描述产物的最低平台要求（如是否使用了某扩展的最小公共集），缺省即后端可自行判定；
- 占位符表是**文件级**结构，`offset` 是文件绝对字节偏移，通常指向某条 `IRInst.imm` 或指令表内字段；
- 加载器不得就地修改只读映像，占位符回填发生在**可写工作副本**上（3.2），这是 INV-2 的实现保证。

### 2.2 指令集

```cpp
// common/ir_opcodes.h
enum IROpcode : uint8_t {
    // ===== 数据移动 =====
    IR_MOV_IMM       = 0x00,  // MOV <dst>, <imm32>（可符号扩展）
    IR_MOV_IMM64     = 0x01,  // MOV <dst>, <imm64>  *新增*
    IR_MOV_REG       = 0x02,  // MOV <dst>, <src>
    IR_LOAD          = 0x03,  // LOAD <dst>, [<base> + <offset>]
    IR_STORE         = 0x04,  // STORE [<base> + <offset>], <src>
    IR_SPILL         = 0x05,  // SPILL <src>, <slot>      *新增，见 2.7*
    IR_RELOAD        = 0x06,  // RELOAD <dst>, <slot>     *新增，见 2.7*

    // ===== 算术运算 =====
    IR_ADD = 0x10, IR_SUB = 0x11, IR_MUL = 0x12,
    IR_DIV = 0x13, IR_MOD = 0x14, IR_NEG = 0x15,

    // ===== 位运算 =====
    IR_AND = 0x20, IR_OR = 0x21, IR_XOR = 0x22, IR_NOT = 0x23,
    IR_SHL = 0x24, IR_SHR = 0x25,

    // ===== 比较与控制流 =====
    IR_CMP           = 0x30,  // 三路比较
    IR_TEST          = 0x31,
    IR_JUMP          = 0x40,
    IR_BRANCH_TRUE   = 0x41,
    IR_BRANCH_FALSE  = 0x42,
    IR_CALL          = 0x43,
    IR_DISPATCH      = 0x44,  // 经分派槽间接调用 *新增，见 4.6*
    IR_RET           = 0x45,
    IR_RET_VOID      = 0x46,

    // ===== 短路标记（表达式内控制流，不是函数返回）=====
    IR_SHORT_CIRCUIT_TRUE  = 0x50,
    IR_SHORT_CIRCUIT_FALSE = 0x51,
    IR_SHORT_CIRCUIT_VAR   = 0x52,

    // ===== 池操作 =====
    IR_POOL_ALLOC = 0x60, IR_POOL_FREE = 0x61, IR_POOL_EVAL = 0x62,

    // ===== 逻辑栈（仅用于无法静态裁剪的路径）=====
    IR_LOGIC_PUSH = 0x70, IR_LOGIC_POP = 0x71,
    IR_LOGIC_AND  = 0x72, IR_LOGIC_OR  = 0x73, IR_LOGIC_NOT = 0x74,
    IR_LOGIC_SCOPE_PUSH = 0x75, IR_LOGIC_SCOPE_POP = 0x76,

    IR_NOP = 0xFF,
};
```

`IR_MOV_IMM` 与 `IR_MOV_IMM64` 分开是必要的：`IRInst.imm` 为完整 `int64_t`，翻译器按 opcode 选择 `mov r/m64, imm32`（符号扩展）、`movabs r64, imm64` 或常量池加载，v1.0 中「int64 立即数只发 4 字节」的静默截断被消除。

### 2.3 逻辑寄存器（虚拟寄存器）

```cpp
// 高 4 位：寄存器类别；低 4 位：类别内索引（0..15）
enum JmsRegClass : uint8_t {
    JMS_REG_LOGIC    = 0,   // 逻辑栈，永不映射到通用寄存器
    JMS_REG_GPU      = 1,
    JMS_REG_ARITH    = 2,
    JMS_REG_CALLBACK = 3,
    JMS_REG_BRANCH   = 4,
    JMS_REG_MEMORY   = 5,
    JMS_REG_NETWORK  = 6,
};

#define JMS_REG(cls, idx)  ((uint8_t)(((cls) << 4) | ((idx) & 0x0F)))
#define JMS_REG_CLASS(r)   ((uint8_t)((r) >> 4))
#define JMS_REG_INDEX(r)   ((uint8_t)((r) & 0x0F))
```

**语义澄清**：这些编号是**编译期虚拟寄存器编号**，不是物理寄存器编号，也不承诺「每个编号都能驻留在寄存器中」。低 4 位索引即**平台无关槽号**，由编译期分配器按 2.7 的公共预算 C=8 分配，保证同时活跃的值占用互不相同的槽号；高 4 位类别只是用途提示（用于指令选择与溢出优先级），不参与槽分配，因而不同类别不会争用同一物理寄存器。加载期由 3.4 的 `phys_of_slot` 表把槽号映射到目标 ISA 寄存器。

```cpp
// IR: MOV R0, 10  → 算数类虚拟寄存器 0
IRInst inst = {
    .opcode = IR_MOV_IMM,
    .dst    = JMS_REG(JMS_REG_ARITH, 0),
    .src1 = 0, .src2 = 0, .flags = 0, .reserved = {0,0,0},
    .imm    = 10
};
```

### 2.4 占位符

占位符表示编译期无法确定、须由加载期或运行期注入的信息：

```cpp
enum PlaceholderKind : uint8_t {
    PH_OFFSET    = 0,   // 字段偏移
    PH_FUNC      = 1,   // 函数入口地址
    PH_IMM       = 2,   // 立即数
    PH_TYPE      = 3,   // 类型 ID
    PH_TAG       = 4,   // Change dispatch_index
    PH_ABI       = 5,   // ABI 描述符指针
    PH_POOL_API  = 6,   // 内存池 API 地址
    PH_SLOT      = 7,   // 分派槽索引 *新增*
};

enum ResolveStage : uint8_t {
    RS_LOAD       = 0,  // 加载期一次性解析，写入可写工作副本
    RS_FIRST_CALL = 1,  // 首次调用前解析（如懒加载的 ABI 库）
    RS_RUNTIME    = 2,  // 不回填 IR，绑定分派槽（见 4.6）
};
```

| Kind | 典型解析阶段 | 解析来源 | 运行期可变？ |
|------|--------------|----------|--------------|
| PH_OFFSET / PH_TYPE | RS_LOAD | 类型布局表 | 否 |
| PH_FUNC | RS_LOAD 或 RS_RUNTIME | 函数入口表 / 分派槽 | 是（经槽） |
| PH_IMM / PH_POOL_API | RS_LOAD | 平台描述符 / 池管理器 | 否 |
| PH_ABI | RS_FIRST_CALL | ABI 注册表（第 10 章） | 否 |
| PH_TAG / PH_SLOT | RS_RUNTIME | Seq 管理器 / 分派槽 | 是 |

示例（字段偏移）：

```cpp
// IR: LOAD R0, [R1 + <OFFSET>]
IRInst load_inst = { .opcode = IR_LOAD,
                     .dst = JMS_REG(JMS_REG_ARITH, 0),
                     .src1 = JMS_REG(JMS_REG_MEMORY, 0),
                     .imm = 0 };                     // 待回填

MsrtPlaceholderRecord ph = {
    .offset = abs_offset_of(&load_inst.imm),        // 文件内绝对偏移
    .kind = PH_OFFSET, .data_size = 4,
    .resolve_stage = RS_LOAD, .reserved = 0,
    // data = { 0,0,0,0 }                          // 空白占位
};
```

加载器按表把解析值写入 `work_insts`（不写只读映像），见 3.2。RS_RUNTIME 项永不写入 IR，只建立槽绑定——这是 INV-2 与运行期动态性共存的关键。

### 2.5 池 API 调用

```cpp
// IR: POOL_ALLOC R0, L2, 64 —— 从 L2 策略分配 64 字节
IRInst alloc_inst = {
    .opcode = IR_POOL_ALLOC,
    .dst = JMS_REG(JMS_REG_ARITH, 0),
    .src1 = 2,          // 级别提示（见 5.1：驻留/局部性策略，非硬件缓存层）
    .imm = 64
};
```

级别是建议，JER 有最终决定权；目标策略不足时按 5.1 的顺序降级。

### 2.6 编译期优化

JMS IR 在编译期完成全部平台无关优化：

**跨函数内联 + 常量传播**
```cpp
// int add(int a,int b){return a+b;}  int x = add(1,2);
// → IR_MOV_IMM R0, 3
```

**逃逸分析（标量替换）**
```cpp
// Point p = new Point(1,2); return p.x + p.y;
// → IR_MOV_IMM R0,1 ; IR_MOV_IMM R1,2 ; IR_ADD R2,R0,R1 ; IR_RET R2
```

**死代码消除**
```cpp
// if (false) { foo(); }  → IR_NOP（整块删除）
```

**循环展开 + 常量折叠**
```cpp
// for(i=0;i<10;i++) sum+=i;  → IR_MOV_IMM R0, 45
```

**寄存器预算分配 + 显式溢出**（v1.1 新增，见 2.7）：优化的最后一步，把无限虚拟寄存器收敛到公共预算内，并插入 `IR_SPILL` / `IR_RELOAD`。这是 IR 能被「只做映射」的 JER 消费的前提。

### 2.7 寄存器契约：平台无关优化如何落地（新增，核心）

**问题**：若 IR 平台无关，编译期就不知道目标平台有多少个通用寄存器，寄存器分配、溢出、调用约定、栈帧布局便无处发生；直接把虚拟寄存器按固定表映射到物理寄存器既会越界，也无法处理寄存器压力。v1.0 的论证链在此断开。

**解法：公共寄存器预算 + 编译期显式溢出**。把「分配」留在编译期，把「映射」留给加载期：

1. **公共预算 C**：所有受支持后端的可用通用寄存器数下界。v1.1 取 `C = 8`（x86-64 / ARM64 / RISC-V 均满足，扣除栈指针、帧指针与保留寄存器后）。C 写入每个函数的 `reg_count`/`spill_count` 语义中，平台描述符在加载期声明实际可用数。
2. **编译期分配器**：以 C 为约束对虚拟寄存器做分配（线性扫描即可，保证确定性），超出 C 的活跃值由编译器**显式插入** `IR_SPILL <src>, <slot>` 与 `IR_RELOAD <dst>, <slot>`，槽号写入 `imm`；帧槽数写入 `MsrtFunctionRecord.spill_count`。此步骤是编译期优化，不依赖任何具体平台。
3. **加载期映射**：JER 只做三件确定性的事——把预算内的虚拟寄存器按平台映射表查到物理寄存器、把帧槽号加到 `frame_base` 得到有效地址、按 opcode 选择指令。没有图着色、没有活跃度重算、没有指令重排、没有窥孔优化，因此严格满足 INV-1。
4. **实际可用数 > C** 的后端：允许把部分帧槽「提升」为物理寄存器，但该提升由**平台描述符的静态规则**决定（同一描述符结果恒定），仍属映射而非优化。

```
编译期：无限虚拟寄存器 → [按 C=8 分配] → ≤8 个驻留值 + 显式 spill 指令
加载期：驻留值 → 查表映射到物理寄存器；spill → frame_base + slot*8
```

【性质】由此，「编译期已完成 -O2 级优化」与「加载期只做机械映射」可以同时成立，且映射仍是 O(n) 确定的。
【待验证 / 局限】保守预算 C 会在寄存器丰富的平台上带来额外 spill，属于为跨平台可移植性付出的显式折衷；其代价须由 11.4 的基准量化（列入 13.3）。

### 2.8 IR 纯度约束（新增）

| 约束 | 内容 |
|------|------|
| 只读映像 | 加载后 `.msrt` 以只读页映射；回填只发生在 `work_insts` 副本 |
| 禁止运行期回填 | RS_RUNTIME 占位符不得写入 IR，只能绑定分派槽（4.6） |
| 禁止自修改代码 | 生成的机器码在 RW→RX 切换后只读（3.5） |
| 允许的可变容器 | `.ump` 缓存、Change 表与分派槽、池元数据与 Token、ABI 注册表与句柄表 |
| 可检验条件 | 进程运行期间对 `.msrt` 映像与代码页的写操作计数为 0 |

---

## 第 3 章 JER

### 3.1 核心组件

```cpp
// jer/include/jer.h
class JER {
public:
    bool init(const std::string& runtime_path);
    void shutdown();

    LoadedMsrt* load(const std::string& path);
    void unload(LoadedMsrt* msrt);

    NativeFunction* translate(LoadedMsrt* msrt, uint32_t func_index);

    int execute(NativeFunction* entry, JmsContext* ctx);

    void* alloc(uint8_t level, uint32_t size);
    void  free(void* ptr);
    void* dispatch(FunctionObject* func, uint64_t tag);

    // 组件
    MemoryPoolManager*  pools;
    ChangeDispatcher*   change;
    LogicStackManager*  logic_stacks;
    AbiRegistry*        abi_registry;
    ModManager*         mods;
    DependencyTracker*  deps;
    DispatchSlotTable*  slots;       // *新增，见 4.6*
    HandleTable*        handles;     // *新增，见 7.3*
    SideTable*          side_table;  // *新增，见 8.4*
};
```

### 3.2 加载器（与 2.1 / 附录 B 严格对齐）

```cpp
// jer/src/loader.cpp
LoadedMsrt* Loader::load(const std::string& path) {
    // 1. 只读映射整个文件（INV-2）
    ReadOnlyImage img = os_map_readonly(path);
    if (!img.valid() || img.size < sizeof(MsrtHeader)) return nullptr;

    // 2. 头部校验
    auto* h = img.as<MsrtHeader>();
    if (memcmp(h->magic, "MSRT", 4) != 0) return nullptr;
    if (h->version != 2 || h->header_size != 40) return nullptr;
    if (h->func_count > MAX_FUNCS || h->placeholder_count > MAX_PH) return nullptr;
    if (!verify_content_hash(img, h->content_hash)) return nullptr;

    // 3. 顺序解析各段，每段做边界检查
    Cursor c = img.cursor_after_header();
    LoadedMsrt* msrt = new LoadedMsrt();
    msrt->hash = h->content_hash;

    for (uint32_t i = 0; i < h->func_count; ++i) {
        auto* fr = c.read<MsrtFunctionRecord>();        // 20B 定长头
        if (fr->inst_count > MAX_INSTS) return nullptr;
        LoadedFunction fn;
        fn.name       = c.read_string(fr->name_len);
        fn.insts      = c.read_array<IRInst>(fr->inst_count);   // 16B each
        fn.scopes     = c.read_array<Scope>(fr->scope_count);   // 8B each（v1.0 遗漏）
        fn.reg_count  = fr->reg_count;
        fn.spill_count = fr->spill_count;
        msrt->functions.push_back(std::move(fn));
    }

    for (uint32_t i = 0; i < h->placeholder_count; ++i) {
        auto* pr = c.read<MsrtPlaceholderRecord>();     // 8B 定长头
        Placeholder ph;
        ph.offset = pr->offset; ph.kind = pr->kind;
        ph.stage  = pr->resolve_stage;
        ph.data   = c.read_bytes(pr->data_size);        // 变长 data，不按 sizeof 整块读
        // 校验 offset 指向指令表内合法字段，且 kind 与该字段匹配
        if (!validate_placeholder_target(msrt, ph)) return nullptr;
        msrt->placeholders.push_back(std::move(ph));
    }

    for (uint32_t i = 0; i < h->abi_count; ++i) {
        auto* a = c.read<MsrtAbiDecl>();
        msrt->abi_decls.push_back({
            c.read_string(a->abi_name_len),
            c.read_string(a->lib_name_len)
        });
    }
    if (h->flags & 0x1) msrt->platform = c.read_bytes(16);
    if (h->flags & 0x2) msrt->debug    = c.read_debug_symbols();

    // 4. 建立可写工作副本（IR 本身仍只读）
    msrt->work = clone_inst_arrays(msrt->functions);

    // 5. 按阶段解析占位符；RS_RUNTIME 不回填，只登记槽绑定
    resolve_placeholders(msrt, RS_LOAD);
    for (auto& ph : msrt->placeholders)
        if (ph.stage == RS_RUNTIME) slots->bind(ph);

    return msrt;
}
```

与 v1.0 的差异：读全 `Scope[]`；占位符按「8B 头 + 变长 data」解析而非 `sizeof(ph)` 整块读入（后者会把 `std::vector` 按字节覆盖，属未定义行为）；占位符表位于文件级；新增哈希、边界与平台指纹校验。

### 3.3 翻译器（确定性指令选择）

```cpp
// jer/src/translator.cpp
NativeFunction* Translator::translate(LoadedFunction& fn, const PlatformDesc& p) {
    NativeFunction* native = new NativeFunction();
    native->frame_size = fn.spill_count * 8;

    for (auto& inst : fn.work_insts) {
        switch (inst.opcode) {
            case IR_MOV_IMM:      emit_mov_imm(native, inst, p);      break;
            case IR_MOV_IMM64:    emit_mov_imm64(native, inst, p);    break;
            case IR_ADD:          emit_add(native, inst, p);          break;
            case IR_SPILL:        emit_spill(native, inst, p);        break;
            case IR_RELOAD:       emit_reload(native, inst, p);       break;
            case IR_LOAD:         emit_load(native, inst, p);         break;
            case IR_DISPATCH:     emit_dispatch(native, inst, p);     break;
            case IR_SHORT_CIRCUIT_TRUE:  emit_sc(native, inst, 1);    break;
            case IR_SHORT_CIRCUIT_FALSE: emit_sc(native, inst, 0);    break;
            case IR_POOL_ALLOC:   emit_pool_alloc(native, inst, p);   break;
            case IR_RET:          emit_ret(native, inst, p);          break;
            // ... 其余 opcode 均为固定规则的一对一/一对多展开
        }
    }
    return native;
}
```

**修正 1：REX 前缀与 64 位立即数**

```cpp
// mov r/m64, imm32（符号扩展）或 movabs r64, imm64
void emit_mov_imm(NativeFunction* f, IRInst& in, const PlatformDesc& p) {
    MapResult d = map_register(in.dst, p);
    if (d.kind == FRAME_SLOT)  { emit_store_imm_to_slot(f, d.slot, in.imm); return; }
    if (d.kind == LOGIC_STACK) { emit_logic_push_imm(f, d.slot, in.imm);    return; }

    uint8_t rex = 0x48 | (d.phys >= 8 ? 0x01 : 0);   // REX.W | REX.B
    if (fits_int32(in.imm)) {
        uint8_t code[] = { rex, 0xC7, (uint8_t)(0xC0 | (d.phys & 7)), 0,0,0,0 };
        store_i32_le(code + 3, (int32_t)in.imm);      // 仅在确认为 imm32 语义时使用
        f->emit(code, sizeof(code));
    } else {
        uint8_t code[] = { rex, (uint8_t)(0xB8 | (d.phys & 7)) };
        f->emit(code, 2);
        f->emit_i64_le(in.imm);                       // movabs，不截断
    }
}
```

`IR_MOV_IMM64` 直接用 `movabs` 路径；`IR_MOV_IMM` 若编译器无法保证 imm32，则必须改用 `IR_MOV_IMM64` 或常量池。

**修正 2：ADD 的 REX.R / REX.B**

```cpp
void emit_add(NativeFunction* f, IRInst& in, const PlatformDesc& p) {
    MapResult a = map_register(in.src1, p), b = map_register(in.src2, p),
              d = map_register(in.dst,  p);
    // 帧槽/逻辑栈操作数先经 emit_reload 归一到临时物理寄存器（映射表静态指定）
    uint8_t dst = d.phys, s1 = a.phys, s2 = b.phys;
    if (dst != s1) emit_mov_reg(f, s1, dst);

    uint8_t rex = 0x48
                | (s2 >= 8 ? 0x04 : 0)   // REX.R
                | (dst >= 8 ? 0x01 : 0); // REX.B
    uint8_t code[] = { rex, 0x01,
        (uint8_t)(0xC0 | ((s2 & 7) << 3) | (dst & 7)) };  // add r/m64, r64
    f->emit(code, sizeof(code));
}
```

**修正 3：短路标记是表达式内控制流，不是函数返回**

```cpp
void emit_sc(NativeFunction* f, IRInst& in, int value) {
    // v1.0 在此发出 `mov eax,1; ret` —— 语义错误。
    // 正确行为：把布尔常量写入结果位置，并跳到短路合并标签。
    emit_mov_imm_to_result(f, in.dst, value);
    emit_jump(f, in.short_circuit_merge_label);   // 由 6.5 的裁剪生成
}
```

`emit_dispatch` 生成对分派槽的间接跳转（`jmp [slot_base + idx*8]`），见 4.6。所有 emit 规则都是固定映射，不含任何基于计数的重排或特化，故 INV-1 的「同输入同输出」可检验。

### 3.4 寄存器映射

v1.0 的 `[7][4]` 映射表有两个问题：索引维度与 4 位编码（0..15）不匹配会越界；按「类别」各分配一批固定 ISA 寄存器，不同类别的虚拟寄存器同时活跃时会争用同一物理寄存器。v1.1 改为**平台无关槽号 → ISA 寄存器**的两级映射，与 2.7 的公共预算严格对齐。

```cpp
// jer/src/register_map.h —— 平台描述符，按目标平台编译期嵌入 JER
constexpr uint8_t REG_SPILL = 0xFE;   // 该槽在当前平台不可用 → 帧槽
constexpr uint8_t REG_LOGIC = 0xFF;   // 逻辑栈类，不映射到 GPR

// 关键约定：IR 的低 4 位 idx 就是「平台无关槽号」(0..15)。
// 编译期分配器按公共预算 C=8 分配槽，保证任意时刻同时活跃的
// 虚拟寄存器占用互不相同的 idx；超出的值由 IR_SPILL/IR_RELOAD 承载。
// 高 4 位类别只是用途提示（指令选择、溢出优先级），不参与槽分配，
// 因此不同类别的编号不会争用同一物理寄存器。
struct PlatformDesc {
    uint8_t slot_budget;        // C，v1.1 恒为 8（所有后端的公共下界）
    uint8_t phys_of_slot[16];   // 槽号 → ISA 寄存器编码；>=C 的项为 REG_SPILL
    uint8_t calling_convention;
    bool    can_promote_slot;   // 后端可用 GPR > C 时，按静态规则提升帧槽
    uint8_t platform_fp[16];    // .ump 平台指纹（附录 B.3）
};

// x86-64：槽 0..7 → rax,rbx,rcx,rdx,rsi,rdi,r8,r9（避开 rsp/rbp）
constexpr PlatformDesc X64_DESC = {
    .slot_budget = 8,
    .phys_of_slot = { 0, 1, 2, 3, 6, 7, 8, 9,
                      REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL,
                      REG_SPILL, REG_SPILL, REG_SPILL, REG_SPILL },
    .calling_convention = CC_SYSV,   // Win64 由另一描述符给出
    .can_promote_slot   = true,
    .platform_fp        = { /* ISA / 特性位 / 调用约定 / 位宽 */ },
};
constexpr PlatformDesc ARM64_DESC = { /* slot_budget=8, phys_of_slot = x0..x7 ... */ };
constexpr PlatformDesc RISCV_DESC = { /* slot_budget=8, phys_of_slot = t0.. / a0.. ... */ };

enum class MapKind { GPR, FRAME_SLOT, LOGIC_STACK };
struct MapResult { MapKind kind; uint8_t phys; uint16_t slot; };

MapResult map_register(uint8_t jms_reg, const PlatformDesc& p) {
    uint8_t cls = JMS_REG_CLASS(jms_reg);
    uint8_t idx = JMS_REG_INDEX(jms_reg);     // 恒 < 16，且即槽号
    if (cls == JMS_REG_LOGIC) return { MapKind::LOGIC_STACK, 0, idx };
    if (idx >= p.slot_budget)  return { MapKind::FRAME_SLOT, 0, idx };
    uint8_t phys = p.phys_of_slot[idx];
    if (phys == REG_SPILL)     return { MapKind::FRAME_SLOT, 0, idx };
    return { MapKind::GPR, phys, 0 };
}
```

- **IR 平台无关的保证**：IR 中只有槽号，不含任何 ISA 寄存器编号；`phys_of_slot` 由加载期的 `PlatformDesc` 注入，属于「平台映射」而非「优化」，满足 INV-1。
- **C 与后端实际寄存器数是两回事**：`slot_budget` 是编译期的公共下界（8）；后端实际可用 GPR 更多时，可由 `can_promote_slot` 的**静态规则**把部分帧槽提升为物理寄存器（2.7 第 4 点）。该规则对同一描述符恒定，不依赖运行期计数。
- **REX / 等价编码**由 3.3 的 emit 规则处理（`phys >= 8` 时加 REX.B/R；ARM64 / RISC-V 由各自后端规则处理）。
- 调用约定、callee-saved 保存、栈帧布局均由 `PlatformDesc` 静态描述，加载期一次性完成。

### 3.5 执行器

```cpp
// jer/src/executor.cpp
int Executor::execute(NativeFunction* entry, JmsContext* ctx) {
    size_t size = entry->code.size();

    // 1. 先申请可读写、不可执行的内存
    void* mem = os_alloc_rw(size);              // VirtualAlloc(PAGE_READWRITE) / mmap(PROT_READ|PROT_WRITE)
    if (!mem) return -1;
    memcpy(mem, entry->code.data(), size);

    // 2. 一次性切换为只读可执行（W^X），此后不再写入
    if (!os_protect_rx(mem, size)) { os_free(mem, size); return -1; }

    // 3. 按平台调用约定编组入口参数
    using EntryFn = int (*)(JmsContext*, void* frame_base);
    EntryFn fn = reinterpret_cast<EntryFn>(mem);
    void* frame = os_alloc_frame(entry->frame_size);   // spill 槽区
    int result = fn(ctx, frame);

    os_free_frame(frame);
    os_free(mem, size);
    return result;
}
```

变更：RW→RX 两阶段（消除 `PAGE_EXECUTE_READWRITE`）；入口签名携带上下文与帧基址，参数编组由第 10 章的 ABI 契约定义；`frame_size` 来自 `spill_count`。

### 3.6 `.ump` 缓存

```cpp
// jer/src/ump_cache.cpp
struct UmpHeader {                  // 40 bytes
    char     magic[4];              // "UMP\0"
    uint32_t version;               // 2
    uint8_t  platform[16];          // 平台描述符指纹（ISA + 特性位 + 调用约定）
    uint64_t msrt_hash;             // 取自 MsrtHeader.content_hash
    uint32_t code_size;
    uint32_t checksum;              // code[] 的校验和
};
```

命中条件（全部满足才可使用）：魔数与版本匹配、`platform` 与当前 `PlatformDesc` 指纹一致、`msrt_hash` 与待加载 `.msrt` 一致、`checksum` 校验通过、缓存文件具备预期签名（部署环境启用签名校验时）。任一不满足即丢弃并重新翻译。

```cpp
std::string UmpCache::get_path(const std::string& runtime_dir,
                               const PlatformDesc& p, uint64_t hash) {
    // 平台无关路径拼接：不硬编码 "\\" 或 "/"
    return (fs::path(runtime_dir) / "ump" /
            (p.fingerprint_hex() + "-" + hex64(hash) + ".ump")).string();
}
```

【性质】缓存只保存翻译结果，不保存 IR，也不影响 IR 只读性；缓存失效只导致一次确定性重译，不改变行为。

### 3.7 延迟翻译（v1.0「双线系统」重定义）

v1.0 的 `TRACK_GENERIC → TRACK_PLATFORM` 按 `call_count` 切换，并配合 4.5/4.7 的 JIT 内联缓存，与 1.4「JER 不做优化」、11.3「无 JIT 停顿」直接冲突。v1.1 保留「两条轨道」的工程价值，但重新定义其语义：

```cpp
enum ExecutionTrack {
    TRACK_UNRESOLVED = 0,  // 含 RS_FIRST_CALL / RS_RUNTIME 占位符，暂由模板桩执行
    TRACK_TRANSLATED = 1,  // 已完成确定性机械翻译
};

struct FunctionState {
    ExecutionTrack track;
    uint32_t       pending_count;      // 未解析占位符数（非性能计数）
    NativeFunction* translated_code;  // 一旦生成即不再改写
};

void on_function_call(FunctionState* s, const PlatformDesc& p) {
    // 触发条件：所有占位符已可解析，或达到加载预算上限后的按需补齐
    if (s->track == TRACK_UNRESOLVED && resolvable(s)) {
        s->translated_code = translate(s->fn, p);  // 与加载期完全相同的翻译器
        s->track = TRACK_TRANSLATED;
    }
}
```

**约束**（保证不违反 INV-1）：
- 翻译器是同一个 `Translator::translate`，输入相同则输出字节相同；
- 不采集 profiling、不做热点特化、不做去优化、不改写已生成代码；
- `call_count` 仅可用于**内存预算**（决定哪些函数保留在缓存中），不得触发重译或特化；
- 因此 TRACK_UNRESOLVED 不是「解释执行慢路径 + 等待 JIT 优化」，而是「占位符尚未齐备时的模板桩」。

【性质】这条路径不引入编译停顿与去优化，与 11.3 的延迟稳定性一致。

---

# 第二部分：运行时机制

## 第 4 章 Change 系统

### 4.1 核心概念

| 概念 | 定义 |
|------|------|
| 函数对象 | JMS 中每个函数是一个对象；`FunctionObject` 本身是 JMS 原生对象（见 8.4） |
| Change | 对函数的一种重载实现 |
| tag | Change 的全局唯一标识符，64 位**分层编码**（见 4.3） |
| dispatch_index | 函数内局部、连续的分派索引，主表按它寻址 *v1.1 新增* |
| seq | 用户书写的序列数字（任意单元素类型），经 Seq 管理器映射为 tag |
| 主表 | 永久跳转表，**加载期一次性定长分配，运行期只读** |
| 附表 | 临时扩展链表，运行期插件库注册 |
| 分派槽 | 运行期可写的数据页条目，机器码通过它间接跳转 *v1.1 新增* |

### 4.2 函数对象布局

```cpp
// jer/include/function_object.h
struct FunctionObject {
    ObjectHeader header;              // JMS 原生对象头（见 8.4）

    StringRef    name;
    Handle       signature;

    // 主表：加载期按编译期声明数定长分配，之后只读
    void**       main_table;          // 索引 = dispatch_index
    uint32_t     main_size;
    uint32_t     main_capacity;       // == main_size；保留字段用于格式兼容

    // 附表：{(namespace_id → ExtNode)}，运行期可增删
    ExtNode*     ext_head;

    // 分派槽：运行期可写，与代码页分离（保持 W^X）
    void**       slot_base;
    uint32_t     slot_count;

    bool         has_tag_overloads;
    bool         final_dispatch;      // 编译期标注：无运行期扩展可能
    bool         unloadable;
};

struct ExtNode {
    ExtNode*   next;
    uint32_t   namespace_id;          // 库 ID，不再用完整 tag 作键
    HashMap<uint32_t, void*> entries; // dispatch_index → 实现
};
```

### 4.3 全局 Seq 管理器与 tag 分层编码

v1.0 中 tag 由全局单调递增分配器产生，却被当作「每个函数主表的下标」，导致 64 位 tag 空间与函数局部表之间无定义映射、主表极稀疏。v1.1 把 tag 分层：

```
tag (64 bit) = ( namespace_id : 32 bit ) | ( dispatch_index : 32 bit )

namespace_id = 0        → 编译期 / 加载期主命名空间，进入主表
namespace_id = lib_id>0 → 运行期扩展库的命名空间，进入附表
dispatch_index          → 函数内局部连续索引，由编译期按声明顺序分配
```

```cpp
struct GlobalSeqManager {
    HashMap<uint64_t, uint32_t> int_seq_to_di;
    HashMap<char,     uint32_t> char_seq_to_di;
    HashMap<StringRef,uint32_t> string_seq_to_di;

    std::atomic<uint32_t> next_dispatch_index;   // 每函数独立计数
    std::atomic<uint32_t> next_namespace_id;     // 运行期库 ID

    HashMap<uint64_t, SeqDescriptor> tag_to_desc;

    uint64_t get_or_create_main_tag(uint32_t func_id, SeqValue seq) {
        uint32_t di = lookup_or_assign(func_id, seq);  // 函数内连续
        return make_tag(0, di);                        // namespace_id = 0
    }
    uint64_t make_ext_tag(uint32_t lib_id, uint32_t di) {
        return make_tag(lib_id, di);
    }
};
```

全局唯一性由 `(namespace_id, func_id, dispatch_index)` 三元组保证，主表按局部 `dispatch_index` 连续寻址，不再稀疏。

### 4.4 分派路径

```cpp
// jer/src/dispatch.cpp
void* dispatch(FunctionObject* F, uint64_t tag) {
    uint32_t ns = namespace_of(tag);
    uint32_t di = dispatch_index_of(tag);

    // 1. 主命名空间：一次数组寻址 + 一次间接跳转（经槽）
    if (ns == 0 && di < F->main_size) {
        void* target = F->slot_base[di];      // 槽已由主表初始化
        if (target) return target;
    }

    // 2. 附表：按 namespace_id 定位库节点，再按 dispatch_index 查表
    ExtNode* node = F->ext_head;
    while (node) {
        if (node->namespace_id == ns) {
            if (void* t = node->entries.get(di)) return t;
        }
        node = node->next;
    }

    // 3. 未找到：语言级错误，经桥接层翻译为 JMS 异常，而非 OS 错误
    raise_jms_exception(JMS_ERR_TAG_NOT_FOUND, tag);
    return nullptr;
}
```

**复杂度修正**：主表为 O(1) 单次寻址 + 一次间接跳转；附表为 O(k) 最坏（k = 已注册库数），配缓存槽后**均摊 O(1)**。v1.0 的「O(0)」「附表 O(1)」表述已废弃（附录 C 同步）。

### 4.5 分派桩（v1.0「JIT 优化」重定义）

v1.0 在此描述「JIT 对主表和附表做内联、多态内联缓存」，与 INV-1 冲突。v1.1 改为**加载期一次性生成的静态分派桩**，运行期只更新数据槽，绝不生成或改写代码：

| 调用点形态 | 生成时机 | 机器码形态 | 运行期行为 |
|------------|----------|------------|------------|
| 单态且 `final_dispatch` | 加载期 | `call rel32` 直连 | 无变化（编译期保证无扩展可能） |
| 单态但可能扩展 | 加载期 | 经分派槽间接跳转 | 注册/卸载时改槽内容 |
| 多态 | 加载期 | 静态比较桩：`cmp tag, T0; je slot0; ...; jmp dispatch` | 只改槽，不生成新代码 |
| 附表命中 | 加载期 | 缓存槽 + `ext_lookup` 回退桩 | 缓存槽失效时回退链表 |

【性质】所有代码在加载期确定，运行期只有数据写入；因此不存在编译停顿、去优化或代码失效重编译。这是 11.3「延迟稳定性」的直接依据。

### 4.6 分派槽与运行期扩展闭环（新增，核心）

**问题**：v1.0 声称 IR 永不修改，却又允许运行期 `@Lchange` 注册新实现、动态分配 tag、卸载扩展库并使「JIT 代码失效」。若机器码里内联了函数地址，新增 Change 就必须改写机器码；若不改写，新实现又无法被调用。

**解法：一切非静态绑定的调用点都通过运行期可写的分派槽间接跳转。**

```cpp
struct DispatchSlotTable {
    // 槽位于独立数据页（RW），代码页（RX）只读，符合 W^X 与 INV-2
    void**       pages;
    uint32_t     capacity;

    void bind(Placeholder& ph) {
        // RS_RUNTIME 占位符不写 IR，只登记 "槽索引 ← 解析函数"
        ph.slot_index = allocate_slot();
        ph.resolver   = resolve_runtime_target;
    }

    void on_ext_register(FunctionObject* F, uint32_t di, void* impl) {
        // 只写数据槽，不触碰机器码
        F->slot_base[di] = impl;
    }
    void on_ext_unregister(FunctionObject* F, uint32_t di) {
        F->slot_base[di] = (di < F->main_size)
                         ? F->main_table[di] : F->default_impl;
    }
};
```

协议：

1. **加载期**：`main_table` 按编译期声明数一次性定长分配并填入实现地址；把内容复制到 `slot_base`；此后主表与机器码均只读。
2. **代码生成**：`IR_DISPATCH` 及所有 `has_tag_overloads == true` 的调用点发 `jmp [slot_base + di*8]`。只有 `final_dispatch == true` 的函数才允许静态 `call rel32`（编译期标注、加载期复核）。
3. **运行期注册**：`@Lchange` / Mod 注册 → 分配 `namespace_id` 与 `dispatch_index` → 挂入 `ext_head` → **只更新对应槽**。已翻译的机器码、IR、`.msrt` 均不变。
4. **运行期卸载**：摘除节点 → 槽回退到主表项或默认实现 → 释放库。
5. **主表不扩容**：运行期新增一律进附表，`main_capacity` 字段仅用于格式兼容，不触发重分配。

【性质】由此 INV-2（IR 永不修改）与「运行期扩展」不再冲突：可变的是槽与附表，属于 INV-2 明确列举的受控容器。

### 4.7 Change 语法

```jms
// 函数本体
@root
template<any T>
void test(T val, int tag) {
    // 处理
} ~> [void, {v : val}, tag];

// 编译期 change（namespace_id = 0，进主表）
@change
void test(int val) {
} ~> [{val = v}, tag(null)];

// 加载期 / 运行期扩展（namespace_id = lib_id，进附表）
@Lchange
void test(string val) ~> [tag(10), {val = v}] {
}
```

`tag(10)` 是用户书写的 seq，由 Seq 管理器映射为 `(当前库 namespace_id, 函数内 dispatch_index)`，不直接作为主表下标。

### 4.8 卸载流程

```cpp
void unload_library(uint32_t lib_id) {
    Library* lib = get_library(lib_id);
    if (!lib->unloadable)
        raise_jms_exception(JMS_ERR_LIB_NOT_UNLOADABLE, lib_id);

    // 1. 摘除该库贡献的所有扩展节点
    for (auto& ext : lib->extensions)
        unlink_ext_node(ext.func, lib_id);

    // 2. 清空受影响的缓存槽，槽回退到主表/默认实现（无代码失效、无重编译）
    slots->invalidate_namespace(lib_id);

    // 3. 释放库的代码、数据、元数据
    free_library(lib);
}
```

---

## 第 5 章 内存池系统

### 5.1 六级内存池（驻留 / 局部性策略）

v1.0 把 L1–L3 命名为「寄存器级 / L1 缓存级 / L2 缓存级」，容易被理解为「把对象分配进硬件缓存」——这在用户态不可实现。v1.1 明确：层级是**驻留与局部性策略**，硬件缓存内容由 CPU 管理，运行时只能通过布局、对齐、预取与大页施加影响。

| 级别 | 策略语义 | 典型手段 | 是否暴露裸指针 |
|------|----------|----------|----------------|
| L1 | 帧内 / 寄存器驻留 | 标量替换后的值、帧槽（见 2.7） | 否（值语义） |
| L2 | 热页固定 | 缓存行对齐、热页锁定、`madvise`/预取提示 | 是 |
| L3 | 大页亲和 | 透明大页、顺序布局、预取 | 是 |
| L4 | 普通匿名页 | 常规分配 | 是 |
| L5 | 冷页 | 可压缩、可换出 | 是 |
| L6 | 文件 backed 段 | `mmap` 文件映射，**仅经句柄访问**（见 7.3） | 否 |

```cpp
enum PoolLevel : uint8_t {
    POOL_L1 = 1, POOL_L2 = 2, POOL_L3 = 3,
    POOL_L4 = 4, POOL_L5 = 5, POOL_L6 = 6,
};

struct MemoryPool {
    PoolLevel   level;
    uint64_t    capacity;
    uint64_t    used;
    FreeList*   free_list;
    uint8_t*    base;
    bool        exposes_raw_ptr;   // L6 = false
};

struct MemoryPoolManager {
    MemoryPool* pools[7];          // 1-indexed

    void* alloc(PoolLevel level, uint32_t size) {
        if (void* p = try_alloc(level, size)) return p;
        for (int l = level + 1; l <= POOL_L6; ++l)
            if (void* p = try_alloc((PoolLevel)l, size)) return p;
        return disk_alloc(size);   // L6 溢出：扩展文件 backed 段
    }
    MemoryPool* pool_get(PoolLevel l) { return pools[l]; }   // v1.0 未定义
};
```

级别提示来自 `IR_POOL_ALLOC`（2.5），是建议；JER 有最终决定权。

### 5.2 评定值计算（方向修正）

v1.0 的 `transform_to_eval(x,k) = 100*(1-e^{-x/k})` 对四个因子一律单调递增，导致**访问越频繁、引用越多的热对象评定值越高，被映射到 L5/L6（更慢、甚至磁盘）**，与目标相反。v1.1 把 `eval` 明确定义为**下沉倾向（0 = 最热，100 = 最冷）**，并让冷热因子取相反方向：

```cpp
struct PoolHint {
    double k_access   = 1000.0;      // 访问次数尺度
    double k_idle     = 3600000.0;   // 空闲时长尺度（ms）
    double k_size     = 4096.0;      // 对象大小尺度（B）
    double k_refcount = 100.0;       // 引用数尺度
};

// 热 → 0，冷 → 100
double calculate_eval(Object* obj, const double w[4]) {
    PoolHint& h = obj->pool_hint;

    double e_access   = 100.0 * exp(-(double)obj->access_count / h.k_access);      // 越热越小
    double e_idle     = 100.0 * (1.0 - exp(-(double)obj->idle_ms / h.k_idle));    // 越久未用越大
    double e_size     = 100.0 * (1.0 - exp(-(double)obj->size / h.k_size));       // 越大越倾向下沉
    double e_refcount = 100.0 * exp(-(double)obj->ref_count / h.k_refcount);      // 引用越多越小

    return w[0]*e_access + w[1]*e_idle + w[2]*e_size + w[3]*e_refcount;
}

PoolLevel eval_to_level(double eval) {
    if (eval < 10) return POOL_L1;
    if (eval < 25) return POOL_L2;
    if (eval < 45) return POOL_L3;
    if (eval < 65) return POOL_L4;
    if (eval < 85) return POOL_L5;
    return POOL_L6;
}
```

`idle_ms` 为「距最近一次访问的空闲时长」（v1.0 的 `lifetime_ms` 命名不准确，已替换）。所有 `k_*` 与阈值均为**可配置策略参数**，默认值是初始估计，须按 11.4 做灵敏度标定（列入 13.3）。

### 5.3 2-Base 预筛选

```cpp
// jer/src/pool_2base.cpp
constexpr double K_2BASE = 25.0;              // 迁移收益饱和尺度（v1.0 未定义）
double          K_SPACE  = pool->capacity / 8.0;  // 目标层空间尺度

bool should_store_token(Object* obj, MemoryPool* target) {
    // 1-Base：当前下沉倾向（5.2）
    double eval = obj->eval_value;

    // 2-Base：把下沉倾向变换为「迁移收益估计」，越冷收益越高
    double eval_2base = 100.0 * (1.0 - exp(-eval / K_2BASE));

    // 目标层剩余空间越小，越不值得为低收益对象建立完整反向引用表
    double free_space = (double)(target->capacity - target->used);
    double threshold  = 100.0 * (1.0 - exp(-free_space / K_SPACE));

    return eval_2base >= threshold;
}
```

语义：只有「下沉收益足够」且「目标层尚有空间」时才建立完整 `IntrusiveToken`；否则使用 `LightToken` 或本次不迁移，从而控制 Token 的内存与维护开销。两个 K 为策略参数，同样需标定。

### 5.4 Token 系统

```cpp
// jer/include/token.h
struct IntrusiveToken {
    Object*     owner;
    void***     back_refs;          // 指向「指针槽」的地址数组
    uint32_t    back_ref_count;
    uint32_t    back_ref_capacity;
    HashSet<void**> ref_set;        // 去重（v1.0 的 HashMap<void**,void*> 语义冗余）
};

struct LightToken {
    void**  ptr;                    // 单个指针槽地址
};

void register_back_ref(IntrusiveToken* t, void** slot) {
    if (!t->ref_set.insert(slot)) return;      // 已登记
    if (t->back_ref_count == t->back_ref_capacity) {
        t->back_ref_capacity = t->back_ref_capacity * 2 + 1;
        t->back_refs = (void***)realloc(
            t->back_refs, t->back_ref_capacity * sizeof(void**));
    }
    t->back_refs[t->back_ref_count++] = slot;
}
```

`ref_set` 的键是「指针槽地址」，`realloc` 只移动数组本身，槽地址不变，故去重仍然有效。完备性由 5.7 保证，Token 本身不假设完备。

### 5.5 GC 迁移

```cpp
// jer/src/gc_migrate.cpp
// g_pools 为当前线程的 MemoryPoolManager 实例（5.1）
void gc_migrate_object(Object* obj, MemoryPool* new_pool) {
    // 前置：仅在安全点执行，且 obj 的引用根已完备（5.7）
    enter_safepoint_critical_section();

    // 1. 收集所有指针槽地址（托管指针 + 句柄表条目 + 栈根）
    std::vector<void**> slots = collect_all_back_refs(obj);

    // 2. 分配新地址并复制
    void* old_addr = obj->data;
    PoolLevel old_level = obj->pool_level;          // v1.0 的 obj->old_level 未定义
    void* new_addr = pool_alloc(new_pool, obj->size);
    memcpy(new_addr, old_addr, obj->size);

    // 3. 重写对象内部指针（自引用 / 指向其他被迁移对象的字段）
    rewrite_internal_pointers(new_addr, obj->type_desc, obj->migration_batch);

    // 4. 原子地更新所有外部引用槽
    for (void** s : slots) *s = new_addr;

    // 5. 更新对象元数据
    obj->data       = new_addr;
    obj->pool       = new_pool;
    obj->pool_level = new_pool->level;
    obj->eval_value = recalc_eval(obj);

    // 6. 释放旧地址
    pool_free(g_pools->pool_get(old_level), old_addr);

    leave_safepoint_critical_section();
}
```

L6 对象不暴露裸指针，迁移只改句柄表条目（7.3），因此第 4 步对其天然安全。

### 5.6 动态权重（与基线权重合成）

v1.0 中 5.2 的硬编码 `w = {0.4,0.3,0.2,0.1}` 与 5.6「动态权重」两套体系并存且未说明关系。v1.1 明确：**w 是基线权重，动态权重是围绕基线的修正项**。

```cpp
// jer/src/pool_weight.cpp
double calculate_weight(int factor, MemoryPool* pool, Object* obj) {
    switch (factor) {
        case FACTOR_POOL_CAPACITY: return 1.0 - (double)pool->used / pool->capacity;
        case FACTOR_OBJECT_SIZE:   return log(1.0 + (double)obj->size / 1024.0);
        case FACTOR_ACTIVITY:      return (double)obj->access_count / 1000.0;
    }
    return 0.0;
}

void recalculate_weights(MemoryPool* pool, Object* obj,
                         const double baseline[4], double out[4]) {
    double raw[4], sum = 0;
    for (int i = 0; i < 4; ++i) {
        // δ 中心化到 [-0.5, 0.5]，再乘基线；避免动态项覆盖设计意图
        double delta = clamp(calculate_weight(i, pool, obj) - 0.5, -0.5, 0.5);
        raw[i] = baseline[i] * (1.0 + delta);
        sum += raw[i];
    }
    for (int i = 0; i < 4; ++i) out[i] = raw[i] / sum;
}
```

`calculate_eval(obj, w)` 使用合成后的 `w`。所有 clamp 边界与尺度需按 11.4 标定。

### 5.7 引用完备性与安全点（新增）

**问题**：GC 迁移依赖「所有指向对象的指针都已通过 `register_back_ref` 登记」。v1.0 没有说明如何保证这一点，而栈/寄存器中的指针、外部 ABI 持有的侵入式指针、并发写、对象内部指针都会破坏完备性；漏登记即悬挂指针。

**协议**：

| 引用来源 | 登记方式 | 负责组件 |
|----------|----------|----------|
| JMS 托管指针 | 分配/赋值时 `register_back_ref` | 内存池 |
| 栈与寄存器中的根 | 安全点按栈图 / spill 槽枚举 | 逻辑栈 + 平台描述符 |
| 外部 ABI 长期持有 | **必须**换发 JMS 句柄，禁止裸指针跨 ABI 长期留存（7.3） | 句柄表 |
| 对象内部指针 | 类型字段描述符递归重写（5.5 第 3 步） | 类型系统 |
| 并发写 | 迁移在同一安全点临界区内；默认 STW，可选读屏障 | 运行时 |

约束：

1. 迁移只在**安全点**发生；进入安全点后先冻结所有 mutator（默认短 STW）或启用读屏障（低延迟模式，【待验证】）。
2. 外部 ABI 拿到的永远是句柄 ID，不是对象地址；迁移只更新句柄表条目，因此不存在「无法被 `void**` 覆盖的外部指针」。
3. 调试构建启用**影子引用表**，对每次解引用校验其槽已登记，用于检测完备性缺口；发布构建可关闭。
4. 与 11.3 的关系：GC/迁移是**可选特性**。关闭时内存池只分配不迁移，则不存在安全点停顿；开启时延迟上界由 STW 时长决定，须在 11.4 中单独测量，**不得**笼统宣称「无停顿」。

---

## 第 6 章 逻辑栈

### 6.1 数据结构

```cpp
// jer/include/logic_stack.h
struct LogicStack {
    uint64_t*   data;
    uint32_t    capacity;        // *v1.1 新增*
    uint32_t    size;
    uint32_t    top;
    bool        short_circuit;
    uint32_t    scope_depth;

    struct ShortCircuitFrame { bool short_circuit; };
    ShortCircuitFrame* sc_frames;
    uint32_t           sc_capacity;
};

thread_local LogicStack* g_logic_stack = nullptr;   // 每线程一份
```

### 6.2 基本操作（含边界检查）

```cpp
bool logic_push(LogicStack* s, uint64_t v) {
    if (s->top >= s->capacity) {
        if (!grow_logic_stack(s)) return false;      // 或抛出 JMS 栈溢出异常
    }
    s->data[s->top++] = v;
    return true;
}

bool logic_pop(LogicStack* s, uint64_t* out) {
    if (s->top == 0) return false;
    *out = s->data[--s->top];
    return true;
}
```

`logic_and` / `logic_or` / `logic_not` 在 pop 失败时抛 JMS 异常，不做未定义行为。

### 6.3 短路处理

```cpp
void logic_short_circuit_and(LogicStack* s, uint64_t value) {
    if (s->short_circuit) return;      // 已短路，跳过
    if (!value) s->short_circuit = true;
}

void logic_short_circuit_or(LogicStack* s, uint64_t value) {
    if (s->short_circuit) return;
    if (value) s->short_circuit = true;
}
```

### 6.4 子表达式作用域

```cpp
bool logic_scope_push(LogicStack* s) {
    if (s->scope_depth == s->sc_capacity) {
        uint32_t n = s->sc_capacity * 2 + 1;
        auto* p = (ShortCircuitFrame*)realloc(s->sc_frames, n * sizeof(ShortCircuitFrame));
        if (!p) return false;
        s->sc_frames = p; s->sc_capacity = n;
    }
    s->sc_frames[s->scope_depth].short_circuit = s->short_circuit;
    ++s->scope_depth;
    s->short_circuit = false;
    return true;
}

bool logic_scope_pop(LogicStack* s) {
    if (s->scope_depth == 0) return false;          // 下溢检查
    --s->scope_depth;
    s->short_circuit = s->sc_frames[s->scope_depth].short_circuit;
    return true;
}
```

### 6.5 三套机制的职责划分（v1.1 明确）

v1.0 同时给出「编译期短路裁剪」「`IR_SHORT_CIRCUIT_*` 标记」「逻辑栈 + 短路标志 + 作用域帧」，却未定义何时用哪一套，且 3.3 把短路标记实现成了函数返回。v1.1 规定优先级：

| 机制 | 触发条件 | 产物 | 运行期开销 |
|------|----------|------|------------|
| **编译期短路裁剪（主路径）** | 表达式可静态确定 | 条件分支 + 合并标签，逻辑栈操作被完全消除 | 零 |
| `IR_SHORT_CIRCUIT_*` 标记 | 裁剪后仍需表达常量结果 | 写结果寄存器 + 跳合并标签（3.3 `emit_sc`），**不是 `ret`** | 一次跳转 |
| `IR_LOGIC_*` + 逻辑栈 | 无法静态裁剪（动态表达式、TRACK_UNRESOLVED 模板桩、Change 动态分派结果） | 线程局部栈操作 | 每次 push/pop |

### 6.6 短路裁剪示例（修正）

v1.0 的示例 `LOAD R1, b; MOV R2, R1` 实现的是 `a ? b : 0`，未对 `b` 布尔化。修正为符合 `a && b` 语义：

```jms
// 源码：a && b
```

```text
LOAD   R0, a
TEST   R2, R0                  ; R2 = (a != 0)
BRANCH_FALSE R2, sc_label      ; a 为假 → 短路，b 不求值（保留副作用语义）
LOAD   R1, b
TEST   R2, R1                  ; R2 = (b != 0)，布尔化
JUMP   end_label
sc_label:
MOV_IMM R2, 0
end_label:                     ; R2 = a && b
```

嵌套子表达式由 `IR_LOGIC_SCOPE_PUSH/POP` 保存与恢复短路标志；`emit_sc` 的跳转目标即 `end_label`。

---

# 第三部分：跨 ABI

## 第 7 章 侵入式指针

### 7.1 定义

```cpp
// jer/include/intrusive_ptr.h
struct IntrusivePtr {
    void*        ptr;        // 外部 ABI 的成员地址
    AbiInfo*     abi;        // ABI 描述符
    FieldInfo*   field;      // *v1.1 新增：该成员的描述，供反推对象地址*

    void* object_address() const {
        return abi->compute_object_address(ptr, field);   // 需成员信息
    }
    Value read_field(const char* name) const {
        FieldInfo* f = abi->get_field(name);
        return f->read(object_address());
    }
    JmsValue to_jms() const {
        return abi->convert_to_jms(object_address());
    }
};
```

v1.0 的 `compute_object_address(void* member)` 不带成员信息，不同字段偏移不同，无法通用实现；签名已补齐。

### 7.2 ABI 描述符

```cpp
// jer/include/abi_info.h
struct AbiInfo {
    const char* name;

    // 对象布局
    size_t (*object_size)(void* obj);
    void*  (*compute_object_address)(void* member, const FieldInfo* field);
    FieldInfo* (*get_field)(const char* name);
    uint32_t   (*field_offset)(const char* name);

    // 调用约定
    void (*call_function)(void* fn, Value* args, Value* ret);

    // 值转换
    JmsValue (*convert_to_jms)(void* obj);
    void     (*convert_from_jms)(JmsValue val, void* out);

    // 内存管理
    void (*retain)(void* obj);
    void (*release)(void* obj);

    // 异常处理
    void (*translate_exception)(void* external_exc, JmsException* out);
};
```

### 7.3 句柄表（新增）

外部 ABI 若长期持有 JMS 对象地址，池迁移（5.5）无法更新该指针。解决方案是引入间接层：

```cpp
// jer/include/handle_table.h
struct HandleEntry {
    uint64_t id;
    void*    target;       // 迁移时唯一需要更新的地址
    uint32_t ref_count;
    AbiInfo* owner_abi;
};

struct HandleTable {
    HandleEntry* entries;

    uint64_t issue(void* jms_object, AbiInfo* abi);   // 外部 ABI 只拿到 id
    void*    resolve(uint64_t id);                    // 每次访问经句柄解析
    void     on_migrate(void* old_addr, void* new_addr) {
        // 迁移时批量更新所有 target == old_addr 的条目
        for (auto& e : entries) if (e.target == old_addr) e.target = new_addr;
    }
    void     release(uint64_t id);
};
```

【性质】外部 ABI 永不持有裸地址 → 5.7 的引用完备性可满足；L6 对象本就不暴露裸指针，天然兼容。

---

## 第 8 章 2-ABI 系统

### 8.1 核心定义

```
2-ABI 系统：单个对象同时是其他 ABI 和 JMS 对象（两个视图）
  - 在原 ABI 下保持原有内存布局，字节不变
  - 在 JMS ABI 下通过桥接访问，元数据存放于侧表（8.4）
```

**澄清**：「同时是」指的是**视图共存**，不是「同一块内存同时满足两套对象头布局」。v1.0 未说明 JMS `ObjectHeader` 如何插入原 ABI 对象，这是 2-ABI 的核心难点；v1.1 用侧表解决。

### 8.2 三层结构

```cpp
// jer/include/kernel.h —— JMS 内核（ABI 无关，INV-3）
struct JmsKernel {
    void (*load)(void* obj, uint32_t offset, uint32_t width, void* out);
    void (*store)(void* obj, uint32_t offset, uint32_t width, const void* in);
    void (*call)(void* fn, void* args, void* ret);
};

// 侵入式指针 ABI 实现库（桥接层）
struct AbiBridge {
    const char* name;
    void (*init)(void* handle);

    void (*bridge_load)(JmsKernel* k, void* obj, const char* field, void* out);
    void (*bridge_store)(JmsKernel* k, void* obj, const char* field, const void* in);
    void (*bridge_call)(JmsKernel* k, void* fn, void* args, void* ret);

    // *v1.1 新增：与 9.2 的 access_field 接口对齐*
    void*  (*get_field)(void* obj, const char* field);
    uint32_t (*field_offset)(const char* field);
};
```

内核只接受 `(基址, 字节偏移, 宽度)`，不接受字段名、类型或调用约定——INV-3 的可检验条件由此满足。

### 8.3 JMS 内核

```cpp
// jer/src/kernel.cpp
JmsKernel* create_kernel() {
    auto* k = new JmsKernel();
    k->load = [](void* obj, uint32_t off, uint32_t width, void* out) {
        memcpy(out, (char*)obj + off, width);         // 不再硬编码 uint64_t
    };
    k->store = [](void* obj, uint32_t off, uint32_t width, const void* in) {
        memcpy((char*)obj + off, in, width);
    };
    k->call = [](void* fn, void* args, void* ret) {
        // 具体调用约定由桥接层编组后传入，内核只做间接调用
        using Fn = void* (*)(void*);
        *(void**)ret = ((Fn)fn)(args);
    };
    return k;
}
```

### 8.4 侧表：JMS 元数据与原 ABI 布局共存（新增）

```cpp
// jer/include/side_table.h
struct JmsMeta {
    uint32_t     type_id;
    PoolLevel    pool_level;
    double       eval_value;
    uint64_t     access_count;
    IntrusiveToken* token;
    AbiInfo*     abi;
    uint64_t     handle_id;      // 若已换发句柄
};

struct SideTable {
    // 键：JMS 原生对象用对象地址；2-ABI 对象用句柄 ID / 外部地址
    HashMap<uint64_t, JmsMeta> entries;

    JmsMeta* get_for_jms_object(Object* o) {
        return &entries[(uint64_t)o];                 // 原生对象自带 ObjectHeader
    }
    JmsMeta* get_for_external(void* external_addr, AbiInfo* abi) {
        return &entries[abi->key_of(external_addr)];  // 外部对象零布局改动
    }
};
```

分工：
- **JMS 原生对象**（含 `FunctionObject`，见 4.2）：自带 `ObjectHeader`，元数据就地存放，侧表可选；
- **2-ABI 对象**：原 ABI 布局字节不变，JMS 视图所需元数据全部放侧表，按地址/句柄 ID 索引；
- `IntrusivePtr` 通过 `abi->compute_object_address(ptr, field)` 得到外部对象基址，再查侧表获得 JMS 视图。

【性质】「在原 ABI 下保持原样」与「在 JMS 下可被管理」同时成立，无需给外部对象插入任何字节。代价是侧表查询开销（列入 13.3）。

---

## 第 9 章 桥接库

### 9.1 C ABI 桥接

```cpp
// jer/src/bridges/c_bridge.cpp
AbiBridge c_bridge = {
    .name = "c",

    .bridge_load = [](JmsKernel* k, void* obj, const char* field, void* out) {
        uint32_t off = c_field_offset(field);
        k->load(obj, off, c_field_width(field), out);      // 经 JMS 内核
    },
    .bridge_store = [](JmsKernel* k, void* obj, const char* field, const void* in) {
        k->store(obj, c_field_offset(field), c_field_width(field), in);
    },
    .bridge_call = [](JmsKernel* k, void* fn, void* args, void* ret) {
        // 调用约定编组由 ABI 层完成，内核只做 ABI 无关的间接调用
        c_marshal_args(args);
        k->call(fn, args, ret);
    },

    // 与 9.2 / 8.2 接口一致
    .get_field     = [](void* obj, const char* field) -> void* {
        return (char*)obj + c_field_offset(field);
    },
    .field_offset  = c_field_offset,
    .init          = c_bridge_init,
};
```

### 9.2 桥接强制性

```cpp
// jer/src/access.cpp
void* access_field(Object* obj, const char* field) {
    if (obj->abi_kind != ABI_JMS) {
        AbiBridge* bridge = g_abi_registry[obj->abi_name];   // 必须经桥接库
        if (!bridge || !bridge->get_field)
            raise_jms_exception(JMS_ERR_NO_BRIDGE, obj->abi_name);
        return bridge->get_field(obj->external_addr, field);
    }
    return obj->get_field(field);                            // JMS 原生对象直接访问
}
```

v1.0 此处调用 `bridge->get_field`，但 8.2 的 `AbiBridge` 并未定义该成员；v1.1 已在 8.2 补齐。

---

## 第 10 章 FFI 声明

### 10.1 `#useFFI` 语法

ABI 是调用约定 / 布局规范，不是动态库文件名。v1.0 的 `#useFFI({c.dll, c++.dll})` 把两者混同，且 `c++.dll` 无法区分 MSVC 与 Itanium C++ ABI。v1.1 改为「ABI 标识符 + 可选库路径」：

```jms
#useFFI({
    { abi: "c",        lib: "libc.so" },        // 库路径可省略，由注册表解析
    { abi: "cpp_msvc", lib: "vendor.dll" },
    { abi: "rust" }                              // 名称改编、panic、布局各异，需独立桥接
})
```

### 10.2 加载流程

```cpp
// jer/src/ffi_load.cpp
void load_abi_libraries(LoadedMsrt* msrt) {
    for (auto& decl : msrt->abi_decls) {
        AbiBridge* bridge = AbiRegistry::find(decl.abi_name);
        if (!bridge) raise_jms_exception(JMS_ERR_NO_BRIDGE, decl.abi_name);

        // 平台无关的动态库打开（v1.0 硬编码 LoadLibraryA）
        void* handle = decl.lib_name.empty()
                     ? nullptr
                     : os_dlopen(decl.lib_name);
        if (!decl.lib_name.empty() && !handle)
            raise_jms_exception(JMS_ERR_LIB_OPEN_FAILED, decl.lib_name);

        bridge->init(handle);
        g_abi_registry[decl.abi_name] = bridge;

        // RS_FIRST_CALL 占位符在此解析（2.4）
        resolve_placeholders(msrt, RS_FIRST_CALL);
    }
}
```

### 10.3 类型映射与调用约定（新增）

| 环节 | 规定 |
|------|------|
| 类型映射 | 每个 `AbiInfo` 提供 `convert_to_jms` / `convert_from_jms`；标量按宽度与符号性映射，聚合类型按字段描述符逐字段转换 |
| 字段布局 | `field_offset` / `field_width` 由桥接层提供，内核只见 `(基址, 偏移, 宽度)`（INV-3） |
| 参数编组 | 调用前由桥接层按目标调用约定把 JMS 值装入参数区；返回值经 `convert_to_jms` 回填 |
| 入口签名 | `int (*)(JmsContext*, void* frame_base)`（3.5），由平台描述符给出 |
| 对齐与字节序 | 由 `PlatformDesc` 声明；`.msrt` 恒为小端，桥接层负责转换 |

### 10.4 生命周期、异常与回调（新增）

- **retain / release**：外部对象首次登记入句柄表时 `retain`；句柄 `release` 计数归零时调用 ABI 侧 `release`。JMS 侧元数据在侧表中同步销毁。
- **异常翻译**：外部异常在桥接层边界被 `translate_exception` 转为 `JmsException`；JMS 异常传出到外部 ABI 时由同一桥接层转回，禁止穿透内核。
- **回调**：JMS 函数作为回调传给外部 ABI 时，生成一个**加载期静态 thunk**，负责参数编组与句柄解析；thunk 属于平台映射产物，不是运行期 JIT 代码。
- **线程模型**：ABI 调用是否允许跨线程、是否需附加到运行时上下文，由 `AbiInfo` 声明；未声明时默认在调用线程同步执行。

---

# 第四部分：性能、对比与状态

## 第 11 章 性能模型与验证方法

> 本章是**性能模型**，不是性能报告。v1.1 不提供实测数字；所有「高 / 快 / 接近 -O2」均为【目标】或【预期】。实测结果由独立《JMS 性能验证报告》按 11.4 协议发布。

### 11.1 峰值性能模型

| 机制 | 作用路径 | 预期影响 | 依赖前提 | 验证项 |
|------|----------|----------|----------|--------|
| 编译期全局优化（2.6） | 内联、逃逸分析、DCE、循环优化在 IR 上完成 | 消除冗余，IR 质量接近 -O2 | 优化器实现完备 | IR 指令数与 `clang -O2` 对照 |
| 寄存器契约（2.7） | 编译期按公共预算分配 + 显式 spill，加载期只查表 | 优化成果无损落到机器码 | 预算 C 选择合理 | 反汇编对比、spill 计数 |
| JER 机械翻译（INV-1） | 无运行时优化开销 | 稳态无额外代价 | 翻译器确定性 | 同输入两次产物字节一致 |
| Change 分派（4.4/4.6） | 主表 O(1) 寻址 + 一次间接跳转 | 静态绑定零额外开销 | `final_dispatch` 标注正确 | 单态/多态调用点基准 |
| 短路裁剪（6.5/6.6） | 编译期折叠为条件分支 | 消除大部分逻辑栈操作 | 表达式可静态确定 | 裁剪率统计 |
| 2-Base 预筛选（5.3） | 只为高收益对象建完整 Token | 降低 Token 内存与维护开销 | 常数经标定 | Token 数量 / 迁移次数 |

【预期】峰值接近 `-O2` 的判断，依赖上述链条全部成立；其中 2.7 的公共预算折衷是最主要的不确定来源（13.3）。

### 11.2 启动速度模型

设 `n = 指令数 + 占位符数 + 作用域数 + ABI 声明数`：

| 阶段 | 复杂度 | 说明 |
|------|--------|------|
| 只读映射 + 头部/哈希校验 | O(1) + O(文件长度) | 哈希需扫描全文一次 |
| 段落解析与边界检查 | O(n) | 顺序、单次遍历 |
| 占位符解析（RS_LOAD） | O(占位符数) | 写入可写工作副本 |
| 寄存器/帧槽映射 + 指令选择 | O(n) | 每条指令固定规则展开 |
| 生成可执行页（RW→RX） | O(代码大小) | 一次 memcpy + 一次权限切换 |
| `.ump` 命中 | O(文件长度) 校验 + O(代码大小) 载入 | 跳过翻译，不改变结果 |
| **总计** | **O(n)** | 无 profiling、无预热、无重译 |

【性质】O(n) 与确定性由 INV-1 直接保证；「快」是【预期】，须由 11.4 的冷启动测量判定。

### 11.3 延迟稳定性

由 INV-1 演绎出的【性质】：

- 无 JIT 编译停顿：不存在运行期代码生成（3.7 的按需翻译使用同一确定性翻译器）；
- 无去优化、无类型守卫：代码生成后不再改写，静态绑定点由 `final_dispatch` 保证；
- 无多态内联缓存失效重编译：4.5 只更新数据槽。

**前提与例外（必须显式声明）**：

| 潜在停顿源 | 处置 | 是否计入「无停顿」 |
|------------|------|--------------------|
| GC / 池迁移安全点（5.7） | 可选特性；开启时默认短 STW | **否**，须单独测量 P99.9 |
| 首次调用占位符解析（RS_FIRST_CALL） | 懒加载 ABI 库的一次性 I/O | **否**，计入启动/首次调用 |
| `.ump` 未命中导致的重译 | 一次性 O(n) | 计入冷启动，非稳态抖动 |
| 分派槽写入 | 原子指针写，无代码改写 | 是 |

因此「延迟稳定性高」的准确表述是：**稳态执行路径上不存在由优化、去优化或代码改写引起的停顿**；内存管理与首次加载的停顿需单独度量。

### 11.4 验证协议（新增）

在缺少本协议产出的实测数据前，第 11、12 章的一切数值判断不得作为结论引用。

**Workload 集**

| 编号 | 场景 | 考察点 |
|------|------|--------|
| W1 | 数值微基准（算术/循环/内联） | 峰值性能、spill 代价 |
| W2 | 冷启动到入口返回 | 启动 P50/P99、`.ump` 命中/未命中 |
| W3 | 稳态调用延迟长时采样 | P99.9、最大停顿、去优化次数（期望 0） |
| W4 | Change 密集分派（单态/多态/附表注册与卸载） | 分派开销、槽更新正确性 |
| W5 | 内存池分配/迁移/评定值标定 | Token 开销、STW 时长、参数灵敏度 |
| W6 | 跨 ABI 往返（C / C++ / 句柄表） | 桥接与句柄解析开销 |
| W7 | 同一 `.msrt` 跨三个后端 | 跨平台性、指纹失效行为 |

**对照基线**：`gcc`/`clang -O2 -O3`、V8（预热后）、HotSpot C2、.NET ReadyToRun。

**指标定义**：峰值吞吐（ops/s，几何平均）、冷启动 P50/P99、稳态 P50/P99/P99.9 与最大停顿、RSS 与静态代码体积、编译耗时、分发产物体积、去优化/重译次数。

**测量方法**：固定硬件与工具链版本并记录；每场景 ≥30 次重复，报告中位数与 95% 置信区间；预热与冷启动分离统计；禁用频率调节；`.ump` 命中与未命中分别报告。

**判定标准（示例，须在验证报告中确认）**：「接近 -O2」定义为 W1 几何平均差距 ≤ 15%；「无停顿」定义为 W3 中去优化次数 = 0 且 P99.9 与 P50 之比 ≤ 2（GC 开启时单列）。

**JER 静态代码预算**：「约 93KB」是**设计预算目标**，口径定义为 JER 核心（加载器 + 翻译器 + 执行器 + 池管理器 + Change 分派 + 逻辑栈）在目标平台的 `.text` 段大小，不含平台后端表、常量池与调试符号；实测值由验证报告给出。

---

## 第 12 章 架构能力对比

本表比较的是**架构能提供的能力及其依据**，不是实测性能排名。定量结果见 11.4 与验证报告。

| 维度 | 纯 AOT | 纯 JIT | JMS | 判定依据 | 性质 |
|------|--------|--------|-----|----------|------|
| 峰值性能 | 高 | 高（预热后） | 高 | 2.6 / 2.7 / INV-1 | 【预期】 |
| 启动速度 | 极快 | 慢 | 快 | 11.2 O(n) 模型 | 【预期】 |
| 延迟稳定性 | 高 | 中 | 高（稳态路径） | INV-1 + 11.3 前提表 | 【性质】 |
| 内存占用 | 低 | 高 | 低 | JER 静态预算 + 无 profiling 数据 | 【预期】 |
| 跨平台性 | 低 | 高 | 高 | INV-2 + 平台无关 IR + 平台描述符 | 【性质】 |
| 运行期扩展 | 需显式动态库/插件机制 | 支持 | 支持（Change + Mod，不改 IR） | 4.6 分派槽协议 | 【性质】 |
| FFI | 直接 | JNI / N-API | 侵入式指针 + 句柄表 + 桥接库 | 第 7–10 章 | 【性质】 |
| 泛型 | 模板实例化 | 类型擦除 | 类型捕获 | 《语言规范》 | 定位声明 |
| 编译耗时 | 高（每目标一次） | 低（到字节码） | 中（一次 IR，加载期映射） | 11.2 | 【预期】 |
| 分发产物体积 | 中（每平台一份） | 小（字节码） | 小（单份 `.msrt` + 按需 `.ump`） | 附录 B | 【性质】 |
| 可观测性 / 调试 | 符号完备 | 需去优化映射 | 依赖独立调试器（阶段 6） | 13.2 | 未决 |
| 安全（代码页） | 只读可执行 | 可写可执行页 | RW→RX 一次性切换（3.5） | 3.5 / 4.6 | 【性质】 |
| 并发内存模型 | 由语言定义 | 由语言定义 | **本文未规定** | 13.4 | 超出范围 |
| 生态与工具链 | 成熟 | 成熟 | 阶段 6 待建 | 13.2 | 未决 |

**对手表述修正**：v1.0 把 AOT 的「运行期扩展」直判为「不支持」，但 AOT 通过动态库/插件同样可扩展（本文的 Mod 系统即是此类机制）。差别在于 JMS 把扩展做成**语言级、无需改写分发产物、无需重编译**的一等机制，而非能力有无。

---

## 第 13 章 实现状态、已知局限与文档族

### 13.1 状态定义与清单

v1.0 的 13.1 声称 Change / 内存池 / 逻辑栈等「已完成」，而 13.2 路线图又把同一批机制列为阶段 3 待办。v1.1 用三种状态明确区分：

- 【规范已定】：本文给出了完整格式、协议与可检验条件；
- 【原型覆盖】：在最小闭环中可演示（单平台、有限子集）；
- 【未实现】：仅有设计或尚未开工。

| 条目 | 状态 | 说明 |
|------|------|------|
| `.msrt` 格式 v2、占位符与解析阶段 | 规范已定 | 2.1 / 2.4 / 附录 B |
| 寄存器契约（公共预算 + 显式 spill） | 规范已定，待原型验证 | 2.7；代价需由 11.4 量化 |
| 最小闭环：编译 → 加载 → 翻译 → 执行（单平台） | 原型覆盖 | 阶段 1 |
| JER 组件、RW→RX 执行、`.ump` 缓存规则 | 规范已定 | 3.1–3.6 |
| 延迟翻译（非 JIT） | 规范已定 | 3.7 |
| Change：tag 分层、主表定长、分派槽、附表、卸载 | 规范已定 | 第 4 章 |
| 内存池：六级策略、评定值、2-Base、Token、迁移 | 规范已定 | 第 5 章；参数待标定 |
| 引用完备性与安全点 | 规范已定，【待验证】 | 5.7；需原型验证 |
| 逻辑栈、短路裁剪、子表达式作用域 | 规范已定 | 第 6 章 |
| 侵入式指针、句柄表、侧表、桥接接口、FFI 契约 | 规范已定 | 第 7–10 章 |
| 核心语法（变量、运算、控制流） | 未实现 | 阶段 2 |
| 上述机制的原型验证与参数标定 | 未实现 | 阶段 3 |
| ARM64 / RISC-V 后端 | 未实现 | 阶段 5 |
| 性能验证报告（实测数据） | 未产出 | 11.4 协议 |

### 13.2 路线图

| 阶段 | 目标 | 与 13.1 的关系 |
|------|------|----------------|
| 阶段 1 | 最小闭环（单平台） | 原型覆盖 |
| 阶段 2 | 核心语法：变量、运算、控制流 | 未实现 |
| 阶段 3 | 核心机制的**原型验证与标定**：Change、内存池、逻辑栈、引用完备性 | 规范已定 → 转为原型覆盖 |
| 阶段 4 | 高级特性：协程、闭包、异常、Mod | 未实现 |
| 阶段 5 | 多平台后端：ARM64、RISC-V | 未实现 |
| 阶段 6 | 工具链：调试器、性能分析器、符号与栈回溯 | 未实现 |

### 13.3 已知局限与未决问题（新增）

诚实列出当前设计中尚未解决或尚未验证的问题，作为后续版本与验证报告的输入：

1. **公共寄存器预算的折衷**（2.7）：C=8 保证跨平台，但在寄存器更丰富的后端上会产生额外 spill；代价未经量化，可能需要按后端族设置多档预算，而多档预算会削弱「单份 IR 平台无关」的简洁性。【待验证】
2. **运行期扩展与静态绑定的边界**（4.6）：`final_dispatch` 依赖编译期正确标注；若标注过宽，扩展将无法生效且需在加载期复核，标注策略尚未形式化。
3. **引用完备性**（5.7）：外部 ABI 必须改用句柄表，对既有 C/C++ 代码有侵入性；读屏障低延迟模式仅为设计，未验证。
4. **层级只能提示、不能指定**（5.1）：L1–L3 的「缓存亲和」依赖 OS/CPU 配合，实际收益因平台而异。
5. **评定值参数**（5.2/5.3/5.6）：`k_*`、阈值、K_2BASE、K_SPACE、δ 的 clamp 边界均为初始估计，缺乏灵敏度分析与自动标定。
6. **STW 与「低延迟」的张力**（5.7 / 11.3）：开启迁移后存在安全点停顿，需单独度量；本文不承诺 GC 开启时的尾延迟上界。
7. **侧表查询开销**（8.4）：2-ABI 对象的每次 JMS 视图访问需一次哈希查询，未量化。
8. **多平台后端未实现**：x86-64 之外的映射表、调用约定、REX 等价编码仅给出预算，未给出完整编码表。
9. **形式化语义缺位**：类型系统、求值顺序、并发内存模型、异常语义不在本文范围（13.4），因此「JMS 是一门通用编程语言」的完整论证尚不闭合。
10. **无实测数据**：第 11、12 章全部为模型与架构能力判断，验证协议（11.4）尚未执行。

### 13.4 文档族与边界

| 文档 | 承载内容 | 状态 |
|------|----------|------|
| 本文《JMS 技术白皮书》 | 执行架构、不变量、IR/文件格式、运行时协议、性能模型 | v1.1.0 |
| 《JMS 语言规范》 | 类型系统、求值顺序、并发内存模型、异常语义、语法 | 待编写 |
| 《JMS 平台后端规范》 | 各 ISA 映射表、调用约定、栈帧、指令编码 | 待编写 |
| 《JMS ABI 桥接规范》 | 各 ABI 的字段布局、类型映射、句柄与 thunk 约定 | 待编写 |
| 《JMS 性能验证报告》 | 按 11.4 协议产出的实测数据 | 待产出 |

---

# 第五部分：附录

## 附录 A 符号表

| 符号 | 类别 | 语义 | 示例 |
|------|------|------|------|
| `$` | 前缀 | 一等公民 | `$Core::MainClass` |
| `@` | 前缀 | 逻辑语义注解 | `@change`、`@Lchange`、`@effect` |
| `#` | 前缀 | 编译期操作 + 元数据 | `#if`、`#useFFI` |
| `` ` `` | 包围 | 插值字符串 | `` `Hello, ${name}` `` |
| `""` | 包围 | 无插值字符串 | `"Hello"` |
| `~>` | 中缀 | 底层访问符 | `a~>size`、`f() ~> [...]` |
| `[]` | 包围 | 任意下标 / 只读列表 | `arr[0]`、`~> [int, void]` |
| `<>` | 包围 | 泛型 | `Box<int>` |
| `::` | 中缀 | 访问静态对象成员 | `Math::PI` |
| `->` | 中缀 | 访问指针成员 | `ptr->field` |
| `.` | 中缀 | 访问动态对象成员 | `obj.field` |
| `<=>` | 中缀 | 三路比较 | `a <=> b` |
| `=>` | 中缀 | 映射 / 绑定 | `on_event => handler` |
| `:` | 中缀 | 继承 / 约束；亦用于 10.1 的键值声明 | `class A : B`、`{ abi: "c" }` |

`#useFFI` 的参数是 **ABI 标识符 + 可选库路径**的结构化列表，不再是动态库文件名列表（10.1）。

## 附录 B 文件格式（与 2.1 / 3.2 / 3.6 严格对齐）

### B.1 `.msrt`（version = 2）

固定头（40 字节，小端，pack(1)）：

```
偏移    长度  内容
0x00    4     魔数 "MSRT"
0x04    4     version = 2
0x08    4     header_size = 40
0x0C    4     entry_index
0x10    4     func_count
0x14    4     abi_count
0x18    4     placeholder_count
0x1C    4     flags (bit0 平台指纹, bit1 调试符号)
0x20    8     content_hash (低 64 位，覆盖除本字段外的全文件)
```

段落顺序（变长，按序紧邻，无填充）：

```
[1] FunctionTable × func_count
      每条 = MsrtFunctionRecord(20B)
             + name[name_len]
             + IRInst[inst_count]      (16B each)
             + Scope[scope_count]      (8B each)
[2] PlaceholderTable × placeholder_count
      每条 = MsrtPlaceholderRecord(8B) + data[data_size]
[3] AbiDeclTable × abi_count
      每条 = 4B abi_name_len + 4B lib_name_len + abi_name + lib_name
[4] PlatformFingerprint 16B        (仅 flags.bit0)
[5] DebugSymbols                   (仅 flags.bit1)
```

约束：`offset` 为**文件内绝对字节偏移**，必须落在 `[1]` 段内某条 `IRInst` 的合法字段上，且 `kind` 与该字段匹配；加载器须校验。占位符回填写入 `work_insts` 副本，不写只读映像（INV-2）。

### B.2 `.ump`（version = 2）

```
偏移    长度  内容
0x00    4     魔数 "UMP\0"
0x04    4     version = 2
0x08    16    platform[16]   平台描述符指纹（ISA + 特性位 + 调用约定）
0x18    8     msrt_hash      取自 MsrtHeader.content_hash
0x20    4     code_size
0x24    4     checksum       code[] 校验和
0x28    n     code[code_size]
```

命中条件：魔数、版本、平台指纹、`msrt_hash`、`checksum` 全部匹配（部署启用签名时还须验签）。任一不满足即丢弃重译。缓存文件名形如 `<runtime>/ump/<fp_hex>-<hash_hex>.ump`，路径由平台无关的 `fs::path` 拼接（3.6）。

### B.3 平台指纹

16 字节：`ISA 标识(4) | 特性位(4) | 调用约定(2) | 字节序/位宽(2) | 保留(4)`。由 `PlatformDesc` 生成，用于 `.ump` 命中判定与后端兼容性检查；缺省时后端按自身能力判定。

## 附录 C 术语表

| 术语 | 定义 |
|------|------|
| **JMS IR** | 平台无关、加载后只读的中间表示；优化在编译期完成 |
| **JER** | JMS Execution Runtime，平台特定的统一运行时，只做确定性映射 |
| **虚拟寄存器** | IR 中的逻辑寄存器编号（类别<<4 \| 索引，索引 0..15），不承诺物理驻留 |
| **公共寄存器预算 C** | 所有受支持后端可用 GPR 的下界；编译期按它分配并插入显式 spill（2.7） |
| **帧槽 / spill** | 超出预算的活跃值存放位置，由 `IR_SPILL`/`IR_RELOAD` 显式承载 |
| **占位符** | 编译期无法确定、加载期或运行期注入的信息；分 RS_LOAD / RS_FIRST_CALL / RS_RUNTIME |
| **延迟翻译** | 占位符齐备后调用与加载期相同的确定性翻译器；非 JIT、无 profiling、无去优化（3.7） |
| **Change 系统** | 基于 tag 分层编码的运行期扩展与分派机制 |
| **tag** | `(namespace_id:32 \| dispatch_index:32)` 的 64 位标识符 |
| **dispatch_index** | 函数内局部连续分派索引，主表按它寻址 |
| **主表** | 加载期定长、运行期只读的跳转表，O(1) 寻址 + 一次间接跳转 |
| **附表** | 运行期扩展链表，O(k) 最坏、配缓存槽后均摊 O(1) |
| **分派槽** | 运行期可写的数据页条目；机器码间接跳转的目标，注册/卸载只改槽不改代码（4.6） |
| **seq** | 用户书写的序列数字，经 Seq 管理器映射为 `(namespace_id, dispatch_index)` |
| **2-Base** | 把下沉倾向变换为迁移收益估计的指数饱和预筛选（5.3） |
| **评定值 eval** | **下沉倾向**：0 = 最热（L1），100 = 最冷（L6）（5.2） |
| **Token** | 反向引用追踪结构；完整版含去重集合，精简版为单指针槽地址 |
| **安全点 / 引用完备性** | 迁移前冻结 mutator 并枚举全部引用根，含栈根、句柄表与对象内部指针（5.7） |
| **逻辑栈** | 每线程一份的短路栈，仅用于无法静态裁剪的路径 |
| **短路裁剪** | 编译器把短路折叠为条件分支；`IR_SHORT_CIRCUIT_*` 是表达式内标记，非函数返回 |
| **侵入式指针** | 携带成员描述、可反推对象基址的跨 ABI 访问结构 |
| **句柄表** | 外部 ABI 持有的间接层；迁移只更新句柄条目，不暴露裸地址（7.3） |
| **侧表** | 2-ABI 对象的 JMS 元数据存放处，原 ABI 布局零改动（8.4） |
| **2-ABI 系统** | 对象同时提供原 ABI 视图与 JMS 视图，二者为视图共存而非同一内存布局 |
| **桥接库** | 把 ABI 操作翻译为 JMS 内核 `(基址, 偏移, 宽度)` 调用的实现库 |
| **JMS 内核** | ABI 无关的逻辑操作层（INV-3） |
| **RW→RX** | 代码页先可写不可执行、写入后一次性切换为只读可执行（W^X） |
| **平台描述符** | 加载期注入的 ISA、寄存器预算、映射表、调用约定与栈帧规则 |
| **编译器无关运行时** | IR 永不修改、运行期状态只落在受控容器的原则（INV-2） |

> 已废弃表述：v1.0 的「O(0) 分派」「附表 O(1)」「近似寄存器（可压缩格式）」「分配到 L1/L2 缓存级」「JIT 内联缓存」。对应修正见 4.4、2.3、5.1、4.5。

## 附录 D 不变量与契约索引

| 编号 / 契约 | 位置 | 可检验条件 |
|-------------|------|------------|
| INV-1 JER 不做优化 | 1.4 / 3.3 / 3.7 | 同 `.msrt` + 同平台描述符 → 机器码字节一致 |
| INV-2 IR 永不修改 | 1.4 / 2.8 / 3.2 / 4.6 | 运行期对 `.msrt` 映像与代码页写操作计数为 0 |
| INV-3 内核 ABI 无关 | 1.4 / 8.2 / 8.3 | 内核源码无平台/ABI 分支，只接受 `(基址, 偏移, 宽度)` |
| INV-4 内存池自治 | 1.4 / 5.5 / 5.7 | 迁移不产生 IR 或机器码改写 |
| 寄存器契约 | 2.7 / 3.4 | 编译期 spill 数 = `spill_count`；加载期无分配行为 |
| 占位符解析契约 | 2.4 / 3.2 | RS_RUNTIME 项永不写入 IR |
| 分派槽协议 | 4.6 | 注册/卸载前后代码页哈希不变 |
| 引用完备性协议 | 5.7 / 7.3 | 调试构建影子表校验无未登记解引用 |
| W^X | 3.5 / 4.6 | 代码页不存在同时可写可执行的时刻 |
| 验证协议 | 11.4 | 实测报告覆盖 W1–W7 与全部指标 |

---

*文档版本：1.1.0*
*修订日期：2026-11-14*
*作者：Lost_Forest*
*全文完*


