# 闭包设计（P1）

## 1. 语法

```jms
[捕获列表](参数) { 体 }
```

```jms
int base = 10;

// 无捕获
int a = [](int x) { return x * 2; }(5);          // 10

// 有捕获
int b = [base](int x) { return x + base; }(5);   // 15
```

捕获是**按值拷贝**，不是引用。改外层的量不会影响已创建的闭包——这和多线程下的
"共享可变状态"问题直接相关，先切断它。

## 2. 核心：代码共享 + 环境隔离

这是设计要求里最硬的一条：

> **所有相同代码全部共用同一份源码，然后相互隔离的传参。**

落地方式：

```
同一源码位置的 lambda  →  一个隐藏函数  __lambda@<line>:<col>
每个闭包实例           →  一个环境对象（池块），按捕获顺序存值
调用                   →  CALL 隐藏函数，环境对象作为第 0 个隐藏参数
```

三份闭包实例（不同的 `base`）共享**同一份函数体**，差异只在环境对象里。这就是"代码一份、环境隔离"。

## 3. 参数布局

```
隐藏函数签名：  ret __lambda@L:C(env, p0, p1, ...)
                      ↑ 环境对象（valt）   ↑ 用户写的参数
```

体里对捕获变量的引用，编译成 `env[i]`（i 是捕获列表里的位置）。

## 4. 实现阶段

| 阶段 | 内容 | 阻塞点 |
|---|---|---|
| ① 语法与 AST | `[caps](params){body}` → `ExprKind::Lambda` | 无 |
| ② 函数提升 | codegen 能新增函数并加入函数表 | **`m_` 是 `const JModule&`**，需要 codegen 自持一份 `lambdas_`，在发射阶段合并 |
| ③ 环境对象 | 捕获值打包成池块，作为隐藏首参 | 池块的分配时机（调用点还是创建点） |
| ④ 逃逸闭包 | 赋给变量、间接调用 | 需要 `CALL_INDIRECT`（IR 新指令）与环境生命周期管理 |

## 5. 当前进度

| 阶段 | 状态 | 说明 |
|---|---|---|
| ① 语法与 AST | **完成** | `[caps](params){body}` → `ExprKind::Lambda`，支持立即调用 |
| ①.5 IIFE 内联 | **完成** | 立即调用内联展开：捕获按值进局部，体须是单个 `return <expr>;` |
| ② 函数提升 | **完成** | 走 `extra_` 通道，捕获作为前置参数；同一源码位置只生成一个函数 |
| ③ 环境对象 | **完成（隐藏首参）** | 环境是第 0 个参数，r0 放闭包块，显式参数从 r1 起 |
| ④ 逃逸闭包 | **完成** | 无捕获与有捕获都支持；捕获在创建时求值并写进环境块 |

**①.5 已被 ② 取代**：`eval_iife` 现在先 `add_lambda` 再发 CALL，不再内联展开。

**验收已通过**（`examples/lang_lambda_share.jms`）：

```jms
int helper(int base, int x) {
    return [base](int y) { return y + base; }(x);   // 一个源码位置
}
helper(10, 5);    // 15
helper(100, 5);   // 105
```

映像里 `__lambda@<line>:<col>` **只出现一次**，两次结果不同 —— 代码一份、传参隔离。

**不做假实现**：如果只解析语法、codegen 报"未实现"，那不算"支持闭包"。
所以阶段 ② 必须落地，闭包才算真的能用。

## 6. 已知风险

| 风险 | 说明 |
|---|---|
| `m_` 只读 | 隐藏函数必须由 codegen 自己持有，发射时拼接。改动会碰到函数索引分配（`sigs_` 的 index）。 |
| 环境对象的释放 | 池块谁释放？如果闭包逃逸，必须进入 GC 视野——**闭包和 GC 必须一起设计**，不能只做一半。 |
| 捕获 `valt` | 捕获一个池块句柄时，拷贝的是句柄；环境对象存的是句柄，不复制数据。要写进文档，否则用户会以为深拷贝。 |

---

## 7. 阶段 ② 的实施方案（已定，待实施）

### 7.1 为什么不能直接做

| 障碍 | 说明 |
|---|---|
| `StmtPtr` 是 `unique_ptr` | 函数表要长期持有 body，而 AST 节点里的 body 无法拷贝 |
| `Expr` 是 `const` | `eval` 拿到的是 `const Expr&`，不能把 `lbody` 移出来 |
| 同一位置多次出现 | parser 每次解析都新建一个 Lambda 节点，body 各不相同 |

### 7.2 方案：body 用共享所有权 + 位置去重

**第一步（parser）**：`Expr::lbody` 从 `vector<StmtPtr>` 改为
`std::shared_ptr<std::vector<StmtPtr>>`。
parser 维护 `map<(line,col), shared_ptr<vector<StmtPtr>>>`，同一位置复用同一个 body。
这样"同一源码位置的 lambda 本来就共享 body"，和语言语义一致，不是取巧。

**第二步（codegen）**：`add_lambda` 走现成的 `extra_` 通道：

```cpp
// sig.index = m_.funcs.size() + extra_.size()   -- 追加在末尾，不动已有编号
JFunc* f = new JFunc;                       // 由 lam_store_ 持有
f->name   = "__lambda@L:C";
f->params = [捕获..., 显式参数...];           // 捕获作为隐藏的前置参数
f->body   = *lam.lbody;                     // shared_ptr 解引用后深拷贝一次
extra_.push_back({f, f->name});
sigs_[f->name] = {index, ret, params};
```

**第三步（调用点）**：`[x](int a){...}(3)` 编成
`CALL __lambda@L:C`，实参顺序 = 捕获值 + 显式实参。

### 7.3 为什么选"捕获作为参数"而不是"环境对象"

原设计（`§3`）用环境对象（池块）。改成参数有两个好处：

1. **不需要新的对象类型**，也不碰内存布局；
2. **按值传参天然隔离**——这正是要求里"相互隔离的传参"的字面意思。

代价：捕获很多时参数列表会很长，且每个调用点都要传一遍。等 `CALL_INDIRECT` 和
GC 就位后，再切回环境对象。

### 7.4 验收标准

- 同一 `[base](int x)` 源码位置，出现在两个不同 `base` 的上下文里，**映像里只有一个 `__lambda` 函数**；
- 两次调用结果不同（`base` 各按各的传）；
- `jms dump` 里能看到该函数只出现一次。

---

## 8. 阶段 ④ 的第一次尝试与失败（2026-12-07）

### 已落地

`IR_CALL_INDIRECT = 0x47`：

- `common/jms_core.h`：opcode 与名字；
- `jer/runtime.cpp`：从 src1 的池块里按 `imm` 偏移读 8 字节作为函数索引，`push_frame`；
- `jer/native.cpp`：归入服务指令（交回解释器执行，不做内联）。

这三处是**独立可用的地基**，与 codegen 无关。

### 失败点

按设计生成闭包块（`POOL_ALLOC` → `MOV_IMM 索引` → `STORE` → `CALL_INDIRECT`），
反汇编看起来完全正确：

```
POOL_ALLOC d=r0 imm=8
MOV_IMM   d=r1 imm=2        ; 函数索引 2
STORE     d=r1 a=r0 imm=0   ; 块[0] = 2
...
CALL_INDIRECT d=r0 a=r0 imm=0
```

运行时报 `call target out of range: 4` —— 读到的是**池块句柄本身**（4），不是块里的内容。
说明 `STORE` 与 `CALL_INDIRECT` 对"句柄 + 偏移"的解释不一致，或 STORE 未生效。

### 处理

**撤回 codegen 侧的两处改动**（lambda 作为值、valt 变量的间接调用），
只保留 IR 指令定义。理由：半成品比没有更危险——它看起来能编译，跑起来却是错的。

### 下一步要先确认的事

| # | 问题 |
|---|---|
| a | `STORE` 的 `src1` 到底是句柄还是块指针？LOAD 的 `src1` 是句柄（`pool_.get`） |
| b | `POOL_ALLOC` 写入 dst 的是句柄还是别的值？`slot_ref(f,dst) = pool_.alloc(...)` 的返回值含义 |
| c | 池块句柄的编号是否为 1-based，而 `pool_.get` 期望 0-based |

一条对照实验就能定性：写 `valt b = alloc(1); b[0] = 7; return b[0];`，
看 `STORE` + `LOAD` 这一对是否自洽。

---

## 9. 阶段 ③④ 落地（2026-12-07 续）

### 根因

第一次失败的原因是**寄存器约定冲突**：`CALL_INDIRECT` 把闭包句柄放在 r0，
而 lambda 的第一个显式参数也期望 r0——参数拿到的是句柄值（1），`1 * 3 = 3`。

这正好印证了原设计：**环境必须是隐藏首参**。

### 改动

| 位置 | 内容 |
|---|---|
| `add_lambda` | 参数表最前面插入 `__env`（valt） |
| iife 调用点 | 传一个空块作为环境 |
| `CALL_INDIRECT` | 句柄在 r0，显式参数从 r1 起 |
| lambda 作为值 | `POOL_ALLOC` + **静态 STORE（值在 src2）** + 返回 valt |

### 一个值得记住的坑

`IR_STORE` 有两种编码：

- **静态偏移**：`STORE d=(空) a=句柄 b=值 imm=offset`
- **动态偏移**（imm = -1）：`STORE d=值 a=句柄 b=偏移`

我第一次按"值在 dst"写，块里存的不是函数索引，于是 `CALL_INDIRECT` 读到的是句柄本身（4）。
`runtime.cpp` 的注释里写清了这条规则，但我是在调试时才回头读的。

### 仍不支持

有捕获的逃逸闭包（`valt f = [x](int a){...}`）仍报错。原因：捕获值必须在**创建时**求值并存进环境块，
而当前"捕获作为前置参数"是在**调用时**传值。要做它，需要把捕获打包进闭包块（真正意义上的环境对象）。

---

## 10. 有捕获的逃逸（2026-12-07 续）

### 闭包块布局

```
[0]      函数索引
[1..n]   捕获值，按捕获列表顺序
```

### 谁读、何时写

| 时机 | 动作 |
|---|---|
| **创建**（`valt f = [base](int x){...};`） | 立即求值 `base`，写进 `block[1]` |
| **调用**（`f(5)`） | 只传显式参数；函数体从 `__env[1]` 读回 `base` |

这是"闭包"与"参数"的分水岭：**参数在调用时求值，捕获在创建时求值**。

### 验收（`examples/lang_closure_cap.jms`）

```jms
int base = 100;
valt f = [base](int x) { return x + base; };

f(5);        // 105
base = 0;    // 改外层
f(5);        // 仍是 105 —— 捕获值已固定
```

### 实现要点

- `JFunc::caps_from_env` 记住捕获名顺序；
- `gen_func` 在函数体生成前，从 `__env` 按 `(i+1)*8` 偏移 LOAD 出每个捕获，注册成局部变量；
- 因为 `gen_func` 的参数绑定会占用 r0，环境句柄必须先 SPILL 再 LOAD。

### 闭包的完整状态

| 能力 | 状态 |
|---|---|
| lambda 语法 | ✅ |
| 多语句体 | ✅ |
| 同一源码位置一份代码 | ✅ |
| 立即调用（IIFE） | ✅ |
| 逃逸（存进变量） | ✅ |
| 按值捕获 + 创建时求值 | ✅ |
| 引用捕获 `[&x](...)` | ✅ `__env` 保存 `&x` 栈指针，读写走 `IR_ADDR_LOAD`/`IR_ADDR_STORE`，共享可变状态 |
| 捕获本身是闭包（嵌套闭包） | ✅ `JFunc::caps_types` 保留捕获类型，`valt` 捕获在闭包体内仍可 `f(x)` 间接调用 |
| `__env` 池块 GC 视野 | ✅ `HT_ENV` 分配时自动 `pool_.track()`，冷块可 `$Core::GC::collect()` 降级而非钉住 RAM |
