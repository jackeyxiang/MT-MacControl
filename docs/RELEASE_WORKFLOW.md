# 自动构建与发布 DMG 操作手册

本文档记录 MT-MacControl 仓库从**推 tag 到自动产出 DMG 安装包**的完整流程，基于 2026-12-03 发布 `v0.1.33`（完整版）与 `v0.1.33`（轻量版）的实测验证。

适用于：fork 仓库（`jackeyxiang/MT-MacControl`），未配置 Cloudflare secrets，只需 GitHub Release 产物。

---

## 0. 两种构建模式

| 模式 | 内容 | DMG 体积 | 触发方式 |
|---|---|---|---|
| **lite（默认）** | 无头模式 + 显示器音量/亮度控制 + 菜单栏 + Web 控制台 | **2.5 MB** | 推 `v*` tag，或手动触发时选 `lite` |
| **full** | lite 全部功能 + 5 个监控/穿透集成二进制 | **94.4 MB** | 手动触发时选 `full` |

**为什么差这么多**：完整版打包了 5 个 Universal 第三方二进制——cloudflared 78MB、tailcat 41MB、nezha-agent 36MB、frpc 32MB、serverstatus-client 3.1MB，合计 190MB（App 解压后 201MB）。这些是监控/内网穿透集成工具，与无头模式和显示器控制完全无关。

lite 模式在 CI 里跳过二进制下载和 Go 环境准备，App 本体只有 11MB。所有 Service 在二进制缺失时优雅降级（打印日志 + 返回，不崩溃），核心功能不受影响。

---

## 1. 一句话流程（lite 版，默认）

```bash
git tag -a v0.1.33 -m "release notes"
git push origin v0.1.33
```

然后打开 Actions 页面等待约 2 分钟，Release Assets 里就会出现 `MacHead-v0.1.33-macos-universal-lite.dmg`。就这么简单——但前提是下面几件事已经就位。

---

## 2. 前置条件（缺一不可）

### 2.1 启用 GitHub Actions

fork 仓库的 Actions **默认可能是禁用的**，这是最常见的"推了 tag 却没反应"的原因。

1. 打开 `https://github.com/jackeyxiang/MT-MacControl/settings/actions`
2. 勾选 **Enable Actions for this repository**
3. Workflow permissions 选 **Read and write permissions**（`softprops/action-gh-release` 上传 DMG 需要写权限）
4. 保存

验证是否启用成功：访问 `https://github.com/jackeyxiang/MT-MacControl/actions`，左侧应能看到两个 workflow：
- `Deploy Website to GitHub Pages`
- `Build and Release OTA`

> 注意：如果打开的是显示 "Choose a workflow" 的页面，那是 `/actions/workflows/new`（新建工作流模板页），不是运行主页。正确入口是 `/actions`。

### 2.2 确认 remote 用 SSH

HTTPS + 密码推送早已被 GitHub 拒绝，必须走 SSH：

```bash
cd /Users/jackey/code/mt-mac/MT-MacControl
git remote set-url origin git@github.com:jackeyxiang/MT-MacControl.git
ssh -T git@github.com    # 应显示 Hi jackeyxiang!
```

### 2.3 workflow 已适配 fork（已内置，无需重复操作）

`.github/workflows/release.yml` 已做以下改造，使 fork 无 secrets 也能出包：

- **4 个 Cloudflare 步骤**加了条件 `if: env.CF_API_TOKEN != '' && env.CF_ACCOUNT_ID != ''`，无 secrets 时自动跳过（R2 上传、appcast 更新、commit 回推、Pages 部署）。
- **支持 `workflow_dispatch` 手动触发**，Build / Package 步骤在手动触发时从 `inputs.tag_name` 读版本号，不依赖 `GITHUB_REF`。
- **新增 `BUILD_FLAVOR` 构建开关**：tag 推送默认 `lite`；手动触发可通过 `build_flavor` 选 `lite` / `full`。lite 跳过 setup-go 和二进制下载，DMG 文件名带 `-lite` 后缀。

上游有 secrets 时完整版行为不变；改动只加 `if` 与 `env` 映射，没删步骤，未来 `git merge upstream/main` 冲突面最小。

---

## 3. 完整操作步骤（以 v0.1.33 为例）

### 步骤 1：确认代码已提交并推送

```bash
cd /Users/jackey/code/mt-mac/MT-MacControl
git status --short --branch    # 应为 ## main...origin/main，无 ahead
git log --oneline -1
```

如果有未推送的提交，先 `git push origin main`。

### 步骤 2：确认 tag 不存在

```bash
git tag -l 'v0.1.33'           # 应为空
git ls-remote --tags origin | grep 'v0.1.33'   # 应无输出
```

### 步骤 3：创建附注 tag 并推送

```bash
git tag -a v0.1.33 -m "轻量版：仅保留无头模式与显示器音量亮度控制"
git push origin v0.1.33
```

推送成功的标志：

```
To github.com:jackeyxiang/MT-MacControl.git
 * [new tag]         v0.1.33 -> v0.1.33
```

`git ls-remote --tags origin | grep v0.1.33` 应同时看到轻量 tag 和附注 tag 对象两条记录（`xxx refs/tags/v0.1.33` 和 `xxx refs/tags/v0.1.33^{}`）。

### 步骤 4：确认 CI 被触发

```bash
curl -sL "https://api.github.com/repos/jackeyxiang/MT-MacControl/actions/runs?per_page=5" | \
  python3 -c "import json,sys; d=json.load(sys.stdin); [print(r['id'], r['event'], r['status'], r['created_at']) for r in d['workflow_runs']]"
```

应看到一条 `event=push`、`status=queued/in_progress` 的新记录。也可以在浏览器打开 `https://github.com/jackeyxiang/MT-MacControl/actions` 看实时进度。

### 步骤 5：等待构建完成（lite 约 2 分钟，full 约 4 分钟）

workflow 各步骤在两种模式下的行为：

| # | 步骤 | lite（默认） | full |
|---|---|---|---|
| 1 | Checkout | ✅ 执行 | ✅ 执行 |
| 2 | Setup Go | ⏭️ 跳过 | ✅ 执行 |
| 3 | Fetch and Merge Latest Nezha, ServerStatus & FRP Binaries | ⏭️ 跳过 | ✅ 执行（**最慢**，下载 190MB 二进制） |
| 4 | Build Application | ✅ 执行（Universal 编译） | ✅ 执行 |
| 5 | Package DMG | ✅ 执行 | ✅ 执行 |
| 6 | Upload DMG to Cloudflare R2 | ⏭️ 跳过 | 有 secrets 才执行 |
| 7 | Update appcast.json | ⏭️ 跳过 | 有 secrets 才执行 |
| 8 | Commit and Push appcast.json | ⏭️ 跳过 | 有 secrets 才执行 |
| 9 | Deploy Website & appcast to Cloudflare Pages | ⏭️ 跳过 | 有 secrets 才执行 |
| 10 | Create GitHub Release | ✅ 执行（上传 DMG） | ✅ 执行 |

### 步骤 6：确认 DMG 已挂载到 Release

```bash
curl -sL "https://api.github.com/repos/jackeyxiang/MT-MacControl/releases/tags/v0.1.33" | \
  python3 -c "import json,sys; d=json.load(sys.stdin); [print(a['name'], a['size'], a['browser_download_url']) for a in d['assets']]"
```

v0.1.33（lite）实测结果：

- 文件名：`MacHead-v0.1.33-macos-universal-lite.dmg`
- 大小：**2.5 MB**（对比完整版 94.4 MB）
- 下载地址：https://github.com/jackeyxiang/MT-MacControl/releases/download/v0.1.33/MacHead-v0.1.33-macos-universal-lite.dmg
- Release 页面：https://github.com/jackeyxiang/MT-MacControl/releases/tag/v0.1.33

---

## 4. 踩坑记录

### 坑 1：推了 tag 但 Actions 没跑

**现象**：`git push origin v0.1.31-beta2` 成功，但 Actions 运行记录 `total_count=0`。

**根因**：fork 仓库的 Actions 默认是禁用的。当时还没在 Settings 里启用，GitHub 收到 tag 也不会触发 workflow。

**关键**：GitHub **不会补跑**"禁用期间"推的 tag。旧 tag（beta1/beta2）必须重新推一个**新 tag** 才会触发。

**解决**：按 2.1 启用 Actions，然后推新 tag。

### 坑 2：网页创建 Release 不会触发 CI

**现象**：在 GitHub 网页点 "Draft a new release" 时新建 tag，Release 里只有源码包，没有 DMG。

**根因**：网页创建 Release 时生成的 tag 不走 `git push` 事件，无法触发 `on: push tags: 'v*'`。那两个 `Source code (zip/tar.gz)` 是 GitHub 自动生成的，跟 CI 无关。

**解决**：必须用命令行 `git push origin <tag>`。

### 坑 3：手动触发构建成功但 Release 步骤失败

**现象**：在 Actions 页面点 "Run workflow" 手动触发，Build / Package 都成功，但 `Create GitHub Release` 步骤失败。

**根因**：`softprops/action-gh-release` 未显式指定 `tag_name`，手动触发时 `github.ref` 是分支（`refs/heads/main`），action 拿 `main` 当 tag 去建 Release，失败。

**现状**：tag 推送路径不受影响（走标准 ref，正常工作）。如需让手动触发也能完整成功，需给 Release 步骤补 `tag_name: ${{ steps.package.outputs.tag_name }}`。

### 坑 4：HTTPS + 密码推送被拒

**现象**：SourceTree 报 `Invalid username or token. Password authentication is not supported for Git operations.`

**根因**：GitHub 2021 年起禁用密码认证。

**解决**：切 SSH remote（见 2.2）。本机 `~/.ssh/id_ed25519` 已绑定 `jackeyxiang` 账户。

### 坑 5：匿名 API 拿不到 job 日志

**现象**：`GET /actions/jobs/{id}/logs` 返回 403 `Must have admin rights to Repository.`

**说明**：排查 CI 失败时，匿名 API 能看步骤状态（哪个 step failure），但看不了日志正文。需要认证或去网页看日志。

---

## 5. 验证记录（2026-12-03）

### lite 版（v0.1.33）

| 项目 | 结果 |
|---|---|
| Tag | `v0.1.33`（附注 tag，指向 `9fa2171`） |
| 触发 run | `47065418694`，`event=push` |
| 结果 | `conclusion=success`；setup-go 与二进制下载均 `skipped` |
| DMG | `MacHead-v0.1.33-macos-universal-lite.dmg`，**2.5 MB** |
| 核心功能实测 | 本地无二进制构建：DDC 亮度写入 45% 回读一致；无头模式状态正常 |

### full 版（v0.1.32，改造前）

| 项目 | 结果 |
|---|---|
| Tag | `v0.1.32`（附注 tag，指向 `cba1c99`） |
| 触发 run | `47033973663`，`event=push`，约 4 分钟 |
| 结果 | `conclusion=success`，11 步全部成功（4 步按预期跳过） |
| DMG | `MacHead-v0.1.32-macos-universal.dmg`，94.4 MB |
| 对比 | 手动触发 run `47032346159` 失败（坑 3），推 tag 后成功 |

---

## 6. 日常发版速查

```bash
cd /Users/jackey/code/mt-mac/MT-MacControl
VER=v0.1.34   # ← 改成新版本号

# 1. 确认干净
git status --short --branch

# 2. 推 tag（默认出 lite 版）
git tag -a "$VER" -m "release notes"
git push origin "$VER"

# 3. 看进度
open https://github.com/jackeyxiang/MT-MacControl/actions

# 4. 约 2 分钟后确认产物
curl -sL "https://api.github.com/repos/jackeyxiang/MT-MacControl/releases/tags/$VER" | \
  python3 -c "import json,sys; d=json.load(sys.stdin); [print(a['name'], a['browser_download_url']) for a in d['assets']]"
```

需要完整版时：进 Actions 页面 → `Build and Release OTA` → `Run workflow` → `build_flavor` 选 `full` → 填 tag → 运行。产物为 `MacHead-<tag>-macos-universal.dmg`（不带 `-lite`）。

版本号约定：与上游 MacHead 保持同步（当前 `v0.1.33` 为轻量版），显示器控制功能从 v0.1.32 起纳入正式版。
