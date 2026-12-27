# 打包格式：bundle / `.irp`

> 一个程序不再是一个文件。默认输出是一个**文件夹**：
> 一个 IR 文件 + 每个类一份完整的类型描述。`.irp` 是这个文件夹的压缩包。

## 1. 为什么拆分

单文件映像把两件事捆在一起，而它们变化的速度不同：

| | 变化频率 | 谁需要 |
|---|---|---|
| 指令与静态偏移 | 每次编译 | 执行引擎 |
| **类型布局** | 换平台、换 ABI、换版本 | 工具、宿主、未来的运行时构造 |

拆开之后：

- **速度**：IR 里的字段偏移仍然是立即数，取字段不需要查任何表；
- **可变 type**：类型布局变成文件，宿主可以替换、校验、比对，不必重编程序；
- **可检查**：布局有一份独立描述，可以在加载时验证，而不是靠"偏移对得上"的运气。

## 2. 目录形状

```
main/
  main.ir               IR 文件（就是原来的 MSRT 容器，字节完全相同）
  classes/
    Point.cls           Point 的完整布局
    Box.cls
```

```
$ jms -build a.jms main        # 输出到 ./main/
$ jms -run main                # 从文件夹运行
$ jms -pack main main.irp      # 打包（两个路径都必须给）
$ jms -run main.irp            # 从压缩包直接运行（不落地）
```

`-build a.jms x.msrt` 仍然只写一个文件——多文件是**默认**，不是唯一。

## 3. `.cls` 格式（JCLS v1 / v2 / v3）

小端，字段如下（v1 为基线；有 `sp_logic` 属性时升 v2，有方法表时升 v3，均向后兼容）：

| 偏移 | 大小 | 内容 |
|---|---|---|
| 0 | 4 | 魔数 `JCLS` |
| 4 | 4 | 版本 = 1 |
| 8 | 4 | flags：bit0 模板记录、bit1 含填充 |
| 12 | 4 | id（包内按名字排序的稳定序号） |
| 16 | 4 | **size**：实例总字节数，**含尾部填充** |
| 20 | 4 | align |
| 24 | 4 | 字段数 |
| 28 | 4 | 类名长度 |
| 32 | … | 类名（UTF-8，补齐到 4） |
| … | 12+ | 每字段：offset / size / **pad_before** / type_code / 保留 3 字节 / 名字长度 / 名字 / 类型名长度 / 类型名 |
| … | 4 | **tail_pad** |
| v2/v3 | 4 + n | `sp_logic` 段：条目数，每条 `(owner_len, owner, args_len, args)` |
| v3 | 4 + n | 方法表：方法数，每条 `(name_len, name, sig_len, sig)`，sig 形如 `int(int,str)` |
| 末尾 | 4 | CRC32（覆盖前面全部字节） |

### 3.1 「可变填充字节」

布局被描述成**字段 + 它们之间的洞**：

- `pad_before`：这个字段之前插了多少填充；
- `tail_pad`：最后一个字段之后到 `size` 之间的填充。

现在的实现里每个字段都占 8 字节、`pad_before` 恒为 0，但**格式不假设这一点**：
将来出现 4 字节字段、对齐填充、ABI 差异时，描述不需要改格式，只需要改数值。
`class_layout_ok()` 会在加载时检查：

```
offset == 上一个字段结尾 + pad_before
size   == align_up(最后字段结尾, align)
tail_pad == size - 最后字段结尾
```

任何一条不成立，加载就拒绝并说出原因（不是"偏移算错了"的事后调试）。

## 4. 布局指纹：让 `.cls` 与 `.ir` 对得上

IR 文件头带一个小段（`FLAG_CLASS_LAYOUT`）：**所有类型布局的 32 位指纹**。
加载时如果同时拿到了 `.cls`，运行时重算指纹并比对：

```
error: class files do not match this image: layout 0x0962585C but the image
       was built with 0xEBD7AEAD (stale classes/ folder, or a .cls was edited)
```

指纹按**名字排序**后折叠，所以打包顺序不影响结果。
这一条是"可变 type"的安全网：换个类文件可以，换成对不上的就不行。

## 5. 命令

| 命令 | 作用 |
|---|---|
| `-build <in> <out>` | **两个路径必填**；`out` 以 `.msrt`/`.ir` 结尾则输出单文件，否则输出 bundle |
| `-run <dir\|.irp\|.ir\|.msrt>` | 四种目标都能跑；`.irp` 在内存里解包，不写临时文件 |
| `-pack <folder> <out.irp> [--level=N]` | 打包；**两个路径都必须给**，压缩级别 1–10 |
| `dump <dir\|.irp>` | 连同类型描述一起打印 |

`jms build/run/...`（不带破折号）仍然可用，是同一套命令。

### 5.1 `-build` 与 `-pack` 都是给构建系统的

两个命令都**没有默认输出位置**，路径全必填——构建系统永远知道产物该去哪，
而"猜一个位置"是它无法从意外里恢复的错误：

```bash
jms -build src/app.jms build/out/app        # 显式、可重现
jms -pack  build/out/app dist/app.irp --level=9
```

| 行为 | 规定 |
|---|---|
| `-build` 缺输出 | `error: -build needs two paths: jms -build <input.jms|.msa> <out | out.msrt>` |
| `-pack` 缺参数 | `error: -pack needs two paths: jms -pack <folder> <out.irp>` |
| 源不是目录 | `error: '<dir>' is not a directory` |
| 输出是目录 | `error: output '<out>' is a directory, not a file` |
| 源里没有 `.ir` | `error: '<dir>' has no .ir file (not a bundle)` |
| 输出父目录不存在 | **自动创建**（构建系统通常自己管，但这里不制造额外失败） |

理由：一个"猜默认名"的打包命令会让脚本把产物写到源码目录旁边，
而构建工具没有办法从这种意外里恢复。**显式路径 = 可重现。**

## 6. 谁是权威

| 问题 | 答案 |
|---|---|
| 执行用哪份偏移？ | **IR 里的立即数**。这是速度的来源 |
| 类型描述从哪来？ | `.cls` 文件；IR 里没有类表 |
| 两者不一致怎么办？ | 加载时**报错**（指纹）+ 描述自身**自检**（布局） |
| 只有 `.ir` 能跑吗？ | 能。描述缺失不影响执行，只是没有类型信息可用 |
| 现在能用它做动态 `new` 吗？ | **不能**。`new t(...)` 仍是编译期静态解析（`docs/CIT.md` 4.1）；这套文件是为"运行时知道类型"准备的地基 |

## 7. 未做的

- bundle 里的 `$import` 依赖没有一起打包（多模块 bundle 还没做）；
- `.cls` 没有版本迁移（格式变了就是加载失败，这是有意的）；
- 压缩包没有签名/加密（`i2wC` 支持，但还没接）；
- 描述里没有写方法表（只有布局；方法与 IR 绑定）。
