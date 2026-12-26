# LSP Layer 与跨平台管道通信

JmSharp 的编辑器支持被拆成两层新基础设施，不触碰编译内核（`jdk/`）与运行时（`jer/`）：

| 层 | 目录 | 职责 |
|---|---|---|
| **LSP Layer** | `lsp/` | 把 `.jms` 源分析成自定义短文件 **JLSF v1**，并基于短文件回答 LSP 查询 |
| **Pipe Layer** | `pipe/` | 自研跨平台命名管道通信（Windows Named Pipe / POSIX Unix domain socket），帧协议 **JMP1** |

**不使用网络代理，不占用 TCP 端口**：编辑器与语言服务之间只通过本地命名管道通信。

---

## 1. JLSF v1 短文件格式（`.jlsf`）

LSP Layer 每一次分析产生一个紧凑二进制短文件，作为编辑器侧唯一的索引真相源。所有整数小端，行/列 1-based，`end_col` 为独占边界，与 `.msrt` 端序一致。

### 头部（24 字节）

| 偏移 | 大小 | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | magic | `"JLSF"` |
| 4 | 2 | version | 1 |
| 6 | 2 | flags | 0 |
| 8 | 4 | body_size | 头部之后的字节数 |
| 12 | 4 | body_crc32 | IEEE CRC32(body) |
| 16 | 4 | source_fnv1a | FNV-1a(源文本) |
| 20 | 4 | record_count | 全部记录总数 |

### 主体

```
u16 path_len + path UTF-8
u16 str_count; 每条 (u16 len + UTF-8)          -- 内部字符串表
u16 sym_count; 每条:
      u8 kind       1=Function 2=Class 3=Field 4=Param 5=Var
                    6=ChangeRoot 7=ChangeImpl 8=Keyword 9=Builtin
      u16 name, u16 detail, u16 parent        -- parent=0xFFFF 表示无
      u32 line, col, end_line, end_col
u16 diag_count; 每条:
      u8 severity (1=error), u16 code, u16 message
      u32 line, col, end_col
u16 occ_count; 每条:
      u16 name, u16 symbol (0xFFFF=未解析)
      u32 line, col, end_col; u8 kind (1=def 2=ref 3=call)
u16 scope_count; 每条: u16 name; u32 start_line, start_col, end_line, end_col
u16 tok_count; 每条（语义高亮，delta 编码）:
      u32 line_delta; u16 col, length; u8 type, mods
```

语义 token 类型：1 keyword、2 number、3 string、4 function、5 type、6 variable、7 operator、8 annotation、9 comment。

**诊断来源**：复用真实的 `lex_jms` / `parse_jms` / `compile_jms`，因此 `E0001`–`E0701` 错误码、行列与 CLI `jms build` 完全一致；词法或语法失败时仍产出有效短文件，让编辑器至少能显示诊断与高亮。

**体积**：`examples/lang_change_v2.jms` 的 JLSF 为 3716 B，等价全量 JSON 索引的 **59.6%**，且解析是定长顺序读取，无 JSON 解析开销。

---

## 2. Pipe Layer 与 JMP1 帧

| 平台 | 端点 |
|---|---|
| Windows | `\\.\pipe\jms-<name>`（默认 `\\.\pipe\jms-lsp`） |
| POSIX | `${TMPDIR:-/tmp}/jms-<name>.sock`（默认 `/tmp/jms-lsp.sock`） |

帧头 16 字节（小端）：

```
0  char[4] "JMP1"
4  u32 kind    1=LSP JSON-RPC, 2=JLSF 短文件, 3=ping, 4=pong
8  u32 size    payload 长度（上限 64 MiB）
12 u32 crc32   IEEE CRC32(payload)
16 u8[] payload
```

`kJsonRpc` 帧的 payload 内部继续使用 LSP 标准的 `Content-Length` 分帧 JSON-RPC 2.0；`kJlsf` 帧的 payload 直接是 JLSF v1 二进制，不做 Base64 或 JSON 包装。

---

## 3. CLI 用法

```bash
# 生成与查询短文件
jms lsp-gen examples/lang_change_v2.jms build/doc.jlsf [--no-diag]
jms lsp-query build/doc.jlsf documentSymbol
jms lsp-query build/doc.jlsf definition 15 5      # 1-based line/col
jms lsp-query build/doc.jlsf references 15 5
jms lsp-query build/doc.jlsf hover 15 5
jms lsp-query build/doc.jlsf completion
jms lsp-query build/doc.jlsf diagnostics
jms lsp-query build/doc.jlsf semanticTokens

# 启动命名管道语言服务（默认管道名 lsp）
jms lsp-bridge [--pipe=lsp] [--once] [--no-diag]

# 编辑器/工具适配：stdio <-> 命名管道（JMP1 帧）
jms lsp-bridge --client [--pipe=lsp]
```

`lsp-proxy` 保留为 `lsp-bridge` 的兼容别名，但已不再监听任何 TCP 端口。

---

## 4. 支持的 LSP 能力

- `initialize` / `initialized` / `shutdown` / `exit`
- `textDocument/didOpen`、`didChange`、`didClose`（每次变更重建 JLSF 并主动 `publishDiagnostics`）
- `textDocument/definition`、`references`、`hover`、`completion`、`documentSymbol`、`semanticTokens/full`
- `workspace/symbol`
- `jms/shortFile`：返回当前文档 JLSF 统计 JSON
- `jms/shortFile.binary`：直接返回 `pipe::kJlsf` 二进制短文件帧
- `pipe::kPing` → `pipe::kPong`

`capabilities.experimental` 声明 `jmsPipe: true`、`jlsfVersion: 1` 与 `jlsfBinaryMethod`。

---

## 5. 设计取舍

1. **短文件而非大 JSON 索引**：LSP 的全部查询都落在定长小端记录上，代理层无语义逻辑；文件可通过管道整帧传输，或落盘给编辑器做离线缓存。
2. **命名管道而非 TCP 代理**：无端口冲突、无 HTTP 代理干扰、仅限本机同用户访问；Windows 与 POSIX 各用系统原生 IPC。
3. **真实编译诊断**：不做"只看语法"的假诊断；`E` 错误码与 `jms build` 一致，`--no-diag` 供需要极速响应的场景使用。
4. **单句柄单读者**：Windows 命名管道上避免同一 `HANDLE` 并发 `ReadFile`/`WriteFile`，客户端适配器按请求-响应顺序收发，按序透传异步 `publishDiagnostics`。

---

## 6. 验证

```bash
python3 tests/lsp_layer_check.py ./build/jms.exe examples/lang_change_v2.jms
python3 tests/run_tests.py --bin build/jms.exe
```

覆盖：JLSF 魔数/版本/长度/CRC32、与等价 JSON 的体积比、七类查询、CRC 损坏拒绝、JMP1 ping/pong、完整 LSP 会话、原始 JLSF 二进制帧传输。该检查已接入 `tests/run_tests.py` 与 Linux x64 CI（Windows CTest 同步覆盖 Named Pipe）。
