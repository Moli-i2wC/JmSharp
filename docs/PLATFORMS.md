# 托管编译平台调研（2026-12）

目标：在没有 macOS / Linux 实机的情况下，得到这两个平台的构建产物。

## 1. 结论先行

| 需求 | 推荐 | 理由 |
|---|---|---|
| **Linux x86_64** | **GitHub Actions（public 仓库）** | 公开仓库**免费且不限分钟**，`ubuntu-latest` 现成 |
| **macOS arm64** | GitHub Actions `macos-latest`（少量额度）+ 第三方 runner | 每月 $12 额度 ≈ 190 分钟 macOS，够偶尔跑 |
| 两者都要、长期高频 | 自托管 runner | 免费（GitHub 2026-03 曾计划收 $0.002/min，已推迟） |

## 2. 各平台现状（2026-12）

| 平台 | Linux | macOS | 免费额度 | 备注 |
|---|---|---|---|---|
| **GitHub Actions** | ✅ $0.006/min | ✅ $0.062/min | **public 无限**；private $12/月 | 首选 |
| GitLab CI | ✅ | ⚠️ 仅 Premium/Ultimate，beta | 400 分钟/月 | macOS 门槛高 |
| CircleCI | ✅ | ❌（部分资料称无 macOS） | 30,000 credits | — |
| Travis CI | ✅ | ✅ | 开源项目可申请 | 生态老化 |
| Azure Pipelines | ✅ | ✅ $0.10/min | 有限 | Windows 强 |
| Buildkite | ✅ | ✅ $0.02/vCPU-min | 自托管无限 | BYO 机器 |
| **Cirrus CI** | ✅ | ❌ | — | **2026-04 起停止接新客户** |
| **BuildJet** | — | — | — | **2026-03 已关闭** |

**两条要特别注意的时效信息**：Cirrus CI 曾是开源项目免费 macOS 的主要来源，现在不接新客户了；
BuildJet 已经关停。网上很多 2024–2025 的教程还在推荐这两家。

## 3. 对 JmSharp 的具体建议

### 3.1 最小可行

`.github/workflows/build.yml`：

```yaml
jobs:
  linux:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - run: sudo apt-get install -y libffi-dev
      - run: cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
      - run: python tests/run_tests.py --bin build/jms

  macos:
    runs-on: macos-latest        # arm64, M1
    steps:
      - uses: actions/checkout@v4
      - run: brew install libffi
      - run: cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
      - run: python tests/run_tests.py --bin build/jms
```

公开仓库下 Linux 那一格是**零成本**的，可以每次推送都跑。

### 3.2 要注意的适配点

| 点 | 说明 |
|---|---|
| **libffi** | Linux 需 `libffi-dev`，macOS 用 Homebrew 的 `libffi`（keg-only，需 `PKG_CONFIG_PATH`） |
| **CMake 里的 mingw64** | **已修**：非 Windows 走 pkg-config → Homebrew HINTS → 明确报错，Windows 分支原样保留 |
| **平台后端** | `--platform=sysv`（Linux）与 `arm64`（Apple Silicon）已在 codegen 里，但**从未在真机跑过** |
| **测试期望值** | 77/84 全部在 Windows 上通过，macOS/Linux 的整数/浮点行为应一致（都是 64 位二补码），但 `full` 定点与 FFI 调用约定需要实测 |

### 3.2.1 已落地

- `CMakeLists.txt`：非 Windows 分支改为「pkg-config → Homebrew `HINTS` → 报错并给出安装命令」；
- `.github/workflows/ci.yml`：新增 **macos-arm64** job（`macos-latest`，Homebrew libffi + `PKG_CONFIG_PATH`），
  与 linux-arm64 一样验证「native 必须拒绝、template 能跑」。

### 3.3 macOS 频繁跑的话

GitHub 的 macOS 额度每月约 190 分钟，`cmake` 全量构建 + 测试大概率超过。
替代：NoMac / Namespace / WarpBuild 等第三方 runner（$0.03–0.06/min，按 `runs-on` 标签切换，一行改动）。

## 4. 不推荐的方案

- **Cirrus CI**：不接新客户。
- **BuildJet**：已关停。
- **CircleCI 的 macOS**：免费档没有 macOS 并发。
