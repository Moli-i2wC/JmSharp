# Change 系统 v2：对象级 change（设计对照）

> 状态：**语义已定，语言层已实现，执行层待接入**。本文把「v0.1.0 文档的函数级 change」与「新提出的对象级 change」对齐，
> 标 ★ 的是我必须先问清楚才能写的点。

## 1. 两套模型

| | v0.1.0（`v0.1.0 ... change篇.md`） | 新模型（本轮口述） |
|---|---|---|
| 挂载点 | `@root` 标一个函数 | `@root::change` 标一个 **class** |
| 参数 | 函数参数 | 本体 `slot:` 区的字段 |
| 入口 | 函数本身 | 本体里的 `@main` 函数（调度器） |
| 变体 | `@change` / `@Lchange` 同名函数 | `@change` 函数 + `~> [本体, {参数: 槽位}, 标签]` |
| 选择 | `f[seq](args)`，seq 是用户写的数字 | 按**参数类型**匹配；多个匹配时用 tag |
| 开关 | 无（编译期全量） | `$load(本体, 标签)` / `$unload(本体, 标签)` |
| 分派 | 主表 O(0) / 附表 O(1) | ★ 待定（见 §4） |

## 2. 新模型的最小形态

```jms
@root::change
class Damage {
    slot:
    int amount;          // 槽位：本体实例的字段
    int times;

    @main
    int result() {                 // 调度器：它的返回类型 = 子 change 的返回类型
        int r = run_change();      // 空体等价于直接 `return run_change();`
        return r;                  // 可以在前后加工
    }
};

@change
int hit(int x) { return x - 1; } ~> [Damage, {x: amount}, "v2"];
//                                          ↑本体  ↑参数←槽位   ↑标签

@entry
class Main {
    @main
    int main() {
        $load(Damage, "v2");       // 启用该标签的子 change
        int a = Damage(10);        // 调用本体：10 进 amount，返回值来自 @main
        $unload(Damage, "v2");     // 关闭
        return a;
    }
}
```

三条已经确定的规则：

1. **子 change 的名字不参与调用**。`hit` 只是它的身份，调用一律写 `Damage(10)`。
2. **匹配靠参数类型**。实参类型与子 change 的形参类型匹配；匹配到多个时由 tag 决定。
3 . **`run_change()` 无参**，槽位按 `{参数: 槽位}` 自动绑定。

## 3. 旧语法的处理

`@root` 标函数的写法**放弃**。当前唯一使用它的是 `examples/lang_change.jms`：

```jms
@root
int add(int x) { return x; } ~> [int, {x}, 0]

@change
int add(int x) { return x + 1; } ~> [tag(0), {x = input[0]}]
```

迁移后应写成：

```jms
@root::change
class Add {
    slot:
    int x;
    @main
    int result() { return x; }          // 无子 change 时的行为
};

@change
int add_one(int x) { return x + 1; } ~> [Add, {x: x}, "0"];

@entry class Main {
    @main int main() {
        $load(Add, "0");
        return Add(5);                   // 6
    }
};
```

## 4. 已确认的语义（本轮问答定稿）

| 项 | 结论 |
|---|---|
| `$load` 时机 | **两者并存**：默认编译期；标了 `@Lchange` 的走运行期附表 |
| `Damage(10)` | **显式对象**：每次 new 一个，可以存起来（同 `Point p = new Point(...)`） |
| 匹配依据 | **两层都校验**：实参类型 → 槽位类型；槽位按 `{参数: 槽位}` 绑给子 change 形参 |
| 未匹配 | **落到 `@main` 自身**：`@main` 的函数体就是默认实现，`run_change()` 返回零值并置错误码 |
| 分派方式 | **统一走可写槽位（B）**：`run_change()` 一律编译成 `IR_DISPATCH`，读一张可写槽；即使当前没有 `@Lchange`，也不做"编译期直连"的优化——因为使用者随时可能临时加 `@Lchange`，调用点不该因此失效 |
| 错误查询 | `error()` 返回 **int 错误码**，可直接 `switch(error())`；`str_error()` 给字符串描述 |

错误码表（本轮定义，可扩）：

| 码 | 含义 |
|---|---|
| 0 | 无错误（子 change 已接管） |
| 1 | 没有匹配的子 change |
| 2 | 本体尚未 `$load` 任何标签 |
| 3 | 参数类型与槽位类型不一致 |
| 4 | 子 change 返回类型与 `@main` 不一致（编译期就该拦住，运行期兜底） |

典型写法：

```jms
@main
int result() {
    int r = run_change();
    switch (error()) {
        case 0: { return r; },
        case 1: { return amount * 2; },          // 没有子 change：自己算
        else:   { cout << str_error(); return 0; }
    }
}
```

## 4.1 附表（extension chain）与动态链接

`@Lchange` 现在走**附表**，不再写可写槽。三层的优先级是：

```
slot 页（$load 显式覆盖）  →  附表（@Lchange，加载期注册）  →  default_impl（$none）
```

| 层 | 谁写 | 何时 | 卸载 |
|---|---|---|---|
| slot 页 | `$load` / `$unload`（`kind=0/1`） | 执行到该语句时 | `$unload` 清成 -1，回落到下一层 |
| 附表 | `@Lchange`（`kind=2`） | 加载期 `register_ext` | `unregister_ext`，逐个 (owner, di) |
| default | 编译器为每个本体发的 `$none` | 构造 `ChangeTable` 时 | 不可卸 |

这样动态库场景不再碰冻结的主表：注册只加附表项，调用点不重定位。

**附表已经是节点链**（`std::vector<ExtEntry{lib_id, di, impl}>`，注册顺序）：

- `dispatch` 从链尾往前找，**后注册者优先**；
- `register_ext(owner, di, impl, lib_id)` 追加一个节点；
- `unregister_lib(lib_id)` 只删这个库贡献的节点，其他库继续生效；
- `unregister_ext(owner, di)` 删掉该槽位的所有节点（自检用）。

自检里已经断言了多库共存：库 7 与库 8 先后注册同一槽，分派取 8；`unregister_lib(8)`
之后仍能取到 7；再卸 7 才彻底没有。

**仍未做**：`lib_id` 目前恒为 0（单映像）。等真正有多库加载时，由加载器给每个库分配 id，
`ChangeSetSpec.kind == 2` 的条目带上它——结构已经就位，只差这一处传参。

## 5. 实现步骤（确认后按此推进）

1. **语法**：`@root::change class`、`slot:` 区、`@main`、`@change ... ~> [本体, {参数: 槽位}, 标签]`、`$load/$unload`、`run_change()`。
   - [x] 本体 `@root::change class` + `slot:` + `@main`（本体同时注册成一个类，`__cerr` 是最后一个字段）
   - [x] 子 change `~> [本体, {参数: 槽位}, "tag"]` 的解析与归属（记为 `v2_impls_`）
   - [x] `Root(args)` 构造：分配对象、按顺序填槽、调用 `Root$main(this)`（`Damage(10)` → 20）
   - [x] `$load` / `$unload` 语句（`IR_CHANGE_SET` + `ChangeTable::set`）
   - [x] `run_change()` → `IR_DISPATCH`（读可写槽），槽的默认实现是 `Root$none`
   - [x] 子 change 的 thunk：`Root$impl$<tag>(this)`，按 `{参数: 槽位}` 从本体取参
   - [x] 两层类型校验的第二层：槽位类型必须等于子 change 形参类型，否则编译期报错
   - [x] `@Lchange`：**加载期自动生效**（槽的默认实现就是它），不需要 `$load`；
     `$unload` 回落的是这个默认，而不是空的 `$none`
   - [] `error()` / `str_error()`（`__cerr` 字段已就位，读它即可）
   - [x] 本体 `@root::change class` + `slot:` + `@main`（本体同时注册成一个类，`__cerr` 是最后一个字段）
   - [x] 子 change `~> [本体, {参数: 槽位}, "tag"]` 的解析与归属（记为 `v2_impls_`）
   - [x] `Root(args)` 构造：分配对象、按顺序填槽、调用 `Root$main(this)`（`Damage(10)` → 20）
   - [x] `$load` / `$unload` 语句（`IR_CHANGE_SET` + `ChangeTable::set`）
   - [x] `run_change()` → `IR_DISPATCH`（读可写槽），槽的默认实现是 `Root$none`
   - [x] 子 change 的 thunk：`Root$impl$<tag>(this)`，按 `{参数: 槽位}` 从本体取参
   - [] `error()` / `str_error()`（`__cerr` 字段已就位，读它即可）
2. **语义检查**：本体必须有 `@main`；子 change 的返回类型必须与 `@main` 一致；同参数类型只能有一个子 change（除非带不同标签）。
3. **可执行**：`$load` 启用 → `Damage(10)` 走子 change；`$unload` 后回落 `@main` 自身。
4. **迁移**：`examples/lang_change.jms` 改写成新形式；旧 `@root` 报"已废弃，请用 @root::change"。
