# FuFumidi 更新流程（FuInstaller 便携版）

> 适用版本：FuInstaller 1.0.1+ · FuFumidi 7.0.0 起
> 对应实现：`src/main.cpp`（界面状态机 / CLI）、`src/installer.cpp`（流水线）、`src/http.cpp`（分段下载）、`src/zipx.cpp`（并发解压）
> 本文描述的是 **FuInstaller 的「安装 / 升级 / 重装 / 降级」全流程**，以及每一步的失败处理与数据保护规则。

---

## 0. 设计目标与不变量

| 目标 | 落地方式 |
| --- | --- |
| **不写死版本号** | 每次运行向远端查询最新 release，按资产名后缀 `-win-x64-unpacked.zip` 动态匹配；升级 / 新装走同一套逻辑 |
| **独立目录、完整环境** | 直接使用官方绿色版全量包（Electron + 内置 Python 运行时 + site-packages + 引擎），解压即可运行，不依赖系统 Python |
| **取代 NSIS 安装包** | 不下载安装器 exe；按需拉取全量 zip 并解压到用户指定的独立目录 |
| **事务式升级** | 新版本先在兄弟暂存目录解压并校验，旧版本全程不动；通过后才交换目录；任何一步失败可回滚 |
| **用户数据永不丢** | 目标目录下的 `FuFumidiData/` 整目录迁移到新版本目录，升级不重新下载模型 / 曲库 |
| **只让用户做三个选择** | 安装目录、下载源（GitHub / CNB）、依赖源（国内镜像 / 官方 PyPI） |

核心不变量（写代码 / 改流程时不能破坏）：

1. 升级过程中，目标目录在任意时刻要么是**完整旧版**，要么是**完整新版**（中间只有一次目录改名交换）；不会有「新旧混杂」状态暴露给用户。
2. `FuFumidiData/` 只做同卷目录改名（`MoveFileExW` on same volume），不复制、不删除；交换或迁移失败必须能放回原位。
3. 暂存目录、备份目录都在目标目录的**同级兄弟目录**（同卷），命名固定带 pid，便于崩溃恢复与清扫：
   - 暂存：`<目录>.fuinstaller_new_<pid>`
   - 备份：`<目录>.fuinstaller_old_<pid>`
4. 下载缓存（`.part` / `.state`）在安装成功后才删除；失败 / 中断保留，供下次续传。

---

## 1. 界面状态机

```
            ┌─────────────┐  解析成功   ┌─────────┐  点击主按钮  ┌────────────┐  成功  ┌──────┐
  启动 ───▶ │  Resolving  │ ─────────▶ │  Ready  │ ──────────▶ │ Installing │ ─────▶ │ Done │
            │ 获取最新版本 │            │ 安装设置 │             │ 下载与安装  │        │完成  │
            └─────────────┘            └─────────┘             └────────────┘        └──────┘
                  ▲                          ▲                        │ 失败
                  │        切换下载源 / 重试  │                        ▼
                  └──────────────────────────┴───────────────────  ┌────────┐
                                                                     │ Failed │
                                                                     └────────┘
```

- 左侧四个步骤固定为：**获取最新版本** → **安装设置** → **下载与安装** → **安装完成**，对应 `Resolving / Ready / Installing / Done`；蓝色指示条随阶段平滑滑动。
- 切换下载源（GitHub ↔ CNB）会从当前状态发起一次新的解析（`Resolving`），解析完成回到 `Ready`。
- 解析期间：目录输入框、浏览按钮可改但主按钮为「请稍候…」禁用；安装期间：目录、浏览、两个下拉、主按钮全部禁用；`Done` / `Failed` 时主按钮变为「启动 FuFumidi」/「重 试」。

### 主按钮文案（`Ready` 状态）

由目标目录里已有的 FuFumidi 版本与远端最新版本比较决定：

| 目标目录状态 | 版本关系 | 按钮 | 完成页标题 |
| --- | --- | --- | --- |
| 无 `FuFumidi.exe` | — | **安 装** | 安装完成 |
| 有 `FuFumidi.exe`，但读不出 PE 版本 | — | **更 新** | 更新完成 |
| 有 `FuFumidi.exe` | 已装 `<` 远端 | **升 级** | 更新完成 |
| 有 `FuFumidi.exe` | 已装 `==` 远端 | **重新安装** | 更新完成 |
| 有 `FuFumidi.exe` | 已装 `>` 远端（降级） | **降 级** | 更新完成 |

目录提示行（`detail`）同步显示，例如：

- `检测到 v6.7.16，将升级到 v7.0.0 · 保留 FuFumidiData，旧版本文件自动清理`
- `已安装 v7.0.0（与最新版相同），将重新安装并保留 FuFumidiData`
- `已安装 v7.1.0（高于远端 v7.0.0），将降级为 v7.0.0（保留 FuFumidiData）`
- `将新建独立目录，解压完整环境并安装 Python 依赖`
- CNB 缺包时前缀 `CNB 尚未上传 vX 的便携包，已自动改用 GitHub 下载 · …`

> 已安装版本读取：取 `<目录>\FuFumidi.exe` 的 PE 文件版本（`VS_FIXEDFILEINFO`），固定输出 `major.minor.build` 三段（如 `7.0.0`）；读不出则视为「未知版本」，按钮显示「更 新」。版本比较按数字分段（`.` / `-` 分隔），逐段补 0 对齐。

---

## 2. 流程总览

```
                         ┌──────────────────────────────────────────────┐
 启动 / 切换下载源 ─────▶ │ 1. 解析最新版本（GitHub API / CNB releases） │
                         └──────────────────────┬───────────────────────┘
                                                ▼
                         ┌──────────────────────────────────────────────┐
 用户选目录 / 下载源 / ─▶ │ 2. 目录检查 + 中断恢复 + 进程检查            │
 依赖源，点主按钮         └──────────────────────┬───────────────────────┘
                                                ▼
                         ┌──────────────────────────────────────────────┐
                         │ 3. 下载（16 线程分段 / 缓存 / 断点续传）     │
                         └──────────────────────┬───────────────────────┘
                                                ▼
              ┌──────────────────────────── 目标目录已有 FuFumidi.exe？ ─────────────────────────────┐
              │ 否（全新安装）                                                      │ 是（升级 / 重装 / 降级）
              ▼                                                                     ▼
  ┌───────────────────────────┐                        ┌──────────────────────────────────────────────┐
  │ 解压到 <目录>             │                        │ 解压到 <目录>.fuinstaller_new_<pid>（暂存）  │
  │ 校验                      │                        │ 校验                                          │
  └─────────────┬─────────────┘                        └──────────────────────┬───────────────────────┘
                │                                                              ▼
                │                                       ┌──────────────────────────────────────────────┐
                │                                       │ 事务交换：旧目录→备份，暂存→目标目录，        │
                │                                       │ FuFumidiData 迁移（失败自动回滚）            │
                │                                       └──────────────────────┬───────────────────────┘
                └──────────────────────────────┬───────────────────────────────┘
                                               ▼
                         ┌──────────────────────────────────────────────┐
                         │ 4. 配置 Python 依赖（deps.py install --group all）│
                         └──────────────────────┬───────────────────────┘
                                                ▼
                         ┌──────────────────────────────────────────────┐
                         │ 5. 收尾：FuInstaller.json / 快捷方式 / 清缓存 │
                         │    升级时异步删除旧备份目录                   │
                         └──────────────────────────────────────────────┘
```

### 进度刻度（0–1000）

| 刻度 | 阶段 | 说明 |
| --- | --- | --- |
| 0 → 600 | 正在下载 | 按已下载字节线性映射；已有完整缓存 zip 时直接跳到 600 |
| 600 → 840 | 正在解压 | 按已解出文件数线性映射 |
| 870 | 正在校验 | 固定刻度 |
| 870（不变） | 正在更新（仅升级） | 目录改名交换 + `FuFumidiData` 迁移，通常毫秒级 |
| 880 → 930 | 正在配置 Python 依赖 | 起始 880，按耗时每 0.8 秒爬 1‰，上限 930；完成后 950 |
| 1000 | 收尾完成 | 写元数据 / 快捷方式 / 清理缓存 |

---

## 3. 详细步骤

### 3.1 目录检查、运行中拦截与中断恢复

执行顺序（`RunInstall` 开头）：

1. **中断恢复** `RecoverInterruptedUpgrade(dir)`：若目标目录没有 `FuFumidi.exe`，但存在含 `FuFumidi.exe` 的兄弟备份目录 `<dir>.fuinstaller_old_*`，取修改时间最新的一个改回为 `<dir>`；若 `<dir>` 当时存在半成品则先改名为 `.fuinstaller_new_<pid>` 再异步删除。用于「旧目录已改名、新目录尚未就位」时断电 / 强杀的恢复。
2. **判断已有安装**：`existingInstall = 存在 <dir>\FuFumidi.exe`；读取 `existingVersion`。
   - 若是升级：先查**运行中进程**——枚举全部进程（`CreateToolhelp32Snapshot`），用 `QueryFullProcessImageNameW` 取映像路径，凡路径落在 `<dir>\` 下的进程（`FuFumidi.exe`、内置 `resources\python\python.exe`、引擎子进程等）都算占用，直接拒绝并提示「检测到 FuFumidi 正在运行（进程名），请先完全退出后再更新」。
   - 再清扫历史残留 `SweepStaleUpgradeDirs(dir)`：把所有 `<dir>.fuinstaller_new_*`、`<dir>.fuinstaller_old_*` 交给独立子进程异步删除（不在界面线程同步删）。
3. **目录合法性**：
   - 目录不存在且同名文件也不存在 → 之后创建，记为 `createdNew`（失败时整体删掉）；
   - 目录存在、无 `FuFumidi.exe` 且非空 → 拒绝：「目标目录已存在且不是 FuFumidi 安装目录，请选择一个新目录」；
   - 目标路径被同名文件占用 → 拒绝；
   - 空目录 → 允许全新安装。
4. **升级暂存目录**：`stagingDir = <dir>.fuinstaller_new_<pid>`，`extractDir` 指向它；全新安装 `extractDir = dir`。

> 安装目录字符串会先做规范化（去引号、展开环境变量、去掉尾随 `\`、转绝对路径）。

### 3.2 远端版本解析（后台线程）

| 下载源 | 请求 | 取值 |
| --- | --- | --- |
| GitHub | `GET https://api.github.com/repos/qdTXTbp/FuFumidi/releases/latest`（带 `Accept: application/vnd.github+json`）；API 不可用（限流 / 网络）时回退到 `releases/latest` 跳转页解析 tag | `tag_name` 去掉前缀 `v` 得版本号；资产名以 `-win-x64-unpacked.zip` 结尾者为目标；`browser_download_url` 为下载地址；`size` 为期望大小 |
| CNB | `GET https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases?page=1&page_size=100` | 取 `is_latest` 的 release；同样按 `-win-x64-unpacked.zip` 后缀选资产；下载地址 `https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases/download/<tag>/<asset>` |

- 资产缺失：GitHub 直接报错「GitHub vX 没有发布便携包」；CNB 缺包则**自动回退到 GitHub 解析同一版本**（实际是重新解析 GitHub 最新版），并在结果里带 `note`：「CNB 尚未上传 vX 的便携包，已自动改用 GitHub 下载」，界面提示行会显示该 note。
- 解析结果 `ReleaseInfo` 字段：`version / tag / assetName / assetUrl / assetSize / source / note`。

### 3.3 下载（`HttpDownloadFile`）

缓存目录：`%LOCALAPPDATA%\FuInstaller\cache\`

| 文件 | 含义 |
| --- | --- |
| `FuFumidi-<版本>-win-x64-unpacked.zip.part` | 下载中的预分配文件（大小 = 资产总大小） |
| `FuFumidi-<版本>-win-x64-unpacked.zip.part.state` | 已完成分块记录（文本，见下） |
| `FuFumidi-<版本>-win-x64-unpacked.zip` | 下载完成后改名得到的完整 zip |

**复用已缓存 zip**：若完整 zip 已存在且大小等于 `assetSize`（或资产未给大小），直接跳过下载，刻度置 600。

**分段并发下载**：

1. 探测：`Range: bytes=0-0`，期望 `206` 且 `Content-Range: bytes 0-0/<total>` 解析出总大小。
2. 分块：`8 MiB` 一块，最多 `16` 个线程**工作窃取**（原子计数器取下一块），每个线程独立 `CreateFileW` 句柄按**绝对偏移**写入 `.part`；读取缓冲 256 KiB。并发上限初始 12 路，每连续完成 6 块 +1 路回到 16 路。
3. **限流自适应（HTTP 429 / 503）**：任一 worker 收到 429/503 时，把全局并发上限减半（最低 2 路），并按 `Retry-After`（缺省 429 用 1.5 s、503 用 0.8 s，上限 30 s，加随机抖动）设置全局限流暂停时间，所有 worker 在发新请求前等待到暂停结束；状态行通过 notice 回调显示「服务器限流（HTTP 429），已自动降低并发并等待重试」。
   普通分块失败最多尝试 14 次（非全局限流时退避 150ms × 次数）；每块校验返回长度与 `Content-Length` 等于期望值；`range 0-0` 探测请求同样对 429/503/5xx 做重试。
   其它 4xx（403/404 等）不重试；单流兜底下载同样对 429/408/5xx 退避重试最多 8 次。
4. 不支持 Range（服务器返回 200 且分块数 > 1）→ 删除 `.part` / `.state`，回退旧的**单流下载** `HttpDownloadSingle`（同样支持 `.part` 续传，URL 带 302 跳转时自动跟随）。
5. **断点续传**：
   - `.state` 格式：`FUFI1\n<total> <chunkSize> <chunkCount>\n<已完成块下标…>\n`（每完成一块就重写一次，先写 `.tmp` 再 `MoveFileExW` 替换）。
   - 重开时若 `total / chunkSize / chunkCount` 一致则加载已完成块集合，只补未完成块；
   - 若没有 `.state` 但存在旧版单流下载留下的连续 `.part` 前缀，则按整块把 `[0, floor(size/chunkSize))` 标记为已完成，直接从下一个未完成块开始。
6. 进度：主线程每约 100ms 聚合 `已完成字节 + 各线程已写入字节` 上报（先加 done 再减 inflight，保证单调不回退），界面显示 `v<版本> · <百分比>% · <速度>/s · 剩余 <时间>`。
7. 成功后删除 `.state`，`.part` 改名 `.zip`（改名失败则直接把 `.part` 当 zip 使用）。

### 3.4 解压（`ExtractZipToDir`，miniz）

- 线程数：`max(2, min(6, hardware_concurrency))`；任务按「256 个条目」为一个动态块，工作线程领取连续区间，兼顾磁盘局部性与负载均衡。
- 每个条目：支持长路径（`\\?\` 前缀）、UTF-8 文件名、自动建目录、流式解压 + 逐文件 CRC 校验、失败立即停止并返回错误文本。
- 解压目标 `extractDir`：全新安装 = 目标目录；升级 = 暂存目录 `<dir>.fuinstaller_new_<pid>`。
- 进度按已解出条目数从 600 线性爬到 840。

### 3.5 校验

在 `extractDir` 中检查：

1. `FuFumidi.exe` 存在；
2. `resources\app.asar` 存在；
3. `FuFumidi.exe` 的 PE 文件版本与目标版本**数字分段完全相等**（`VersionEqual`，补 0 对齐；读不出 PE 版本时跳过该项）。
   - 开发开关 `--skip-version` / `FUINSTALLER_SKIP_VERSION_CHECK=1` 可跳过第 3 项（仅测试用）。

校验失败 → 走 `fail()`：删除暂存目录（升级）或新建的目标目录（全新安装），**旧版本不受任何影响**。

### 3.6 事务交换（仅升级）

校验通过后进入「正在更新」：

| 步骤 | 操作 | 失败时 |
| --- | --- | --- |
| ① 旧目录让位 | `MoveFileExW(dir → <dir>.fuinstaller_old_<pid>)` | 报错「无法替换旧版本目录（可能被杀毒软件/资源管理器占用）：…」，删除暂存目录；旧目录原样 |
| ② 新版本就位 | `MoveFileExW(staging → dir)` | 立即把备份改回 `dir`，删除暂存目录；报错「无法启用新版本目录：…」 |
| ③ 迁移用户数据 | 若 `<backup>\FuFumidiData` 存在：新目录若已有同名目录先删，再 `MoveFileExW(backup\FuFumidiData → dir\FuFumidiData)` | 新树改名 `<dir>.fuinstaller_new_<pid>_rb` 并异步删，备份改回 `dir`；报错「迁移 FuFumidiData 失败（已回滚到旧版本）：…」 |
| ④ 配置依赖（见 3.7） | 在**新目录**上运行 | 回滚交换：先把 `dir\FuFumidiData` 改回 `backup\FuFumidiData`，再把 `dir` 改名为 `_rb` 临时目录、`backup` 改回 `dir`，异步删 `_rb`；错误文案追加「（已回滚到旧版本）」。若回滚本身失败，追加「（回滚失败，旧版本保留在 <backup 路径>）」 |

说明：

- ①② 只是同卷目录改名，通常在同一瞬间完成；③ 也是同卷改名（`FuFumidiData` 不跨盘、不复制）。
- 升级会**整体替换旧版全部程序文件**（旧 `resources/`、旧 site-packages、旧引擎等随备份目录一起被淘汰），只保留 `FuFumidiData/`。
- 用户数据以「目标目录旁的 `FuFumidiData/`」为准（FuFumidi 便携版的数据根规则：默认在安装目录旁的 `FuFumidiData/`，可在设置里改写；安装器只负责搬运安装目录里的这一份）。
- 只有**全新安装**的 `Fail` 会删除整个新建目录；升级失败后目标目录始终是完整的旧版本。

### 3.7 配置 Python 依赖（`EnsurePythonDeps`）

目标：让刚装好的内置运行时把六组依赖（通用转录 / 钢琴 / 分离 / 歌声合成 / Aria / Transkun）全部就绪。

- 解释器：`<dir>\resources\python\python.exe`；脚本：`<dir>\resources\app.asar.unpacked\engine\deps.py`（工作目录 = 该 `engine` 目录）。
- 参数：`install --group all`；隐藏窗口启动，stdout/stderr 合并重定向到管道，轮询读取并解析 `###RESULT {json}` 行：
  - `ok: true` 时为通过；`installed` / `repaired` 数组用于拼提示（「已补装 Python 依赖：…」或「Python 依赖已齐备（转录 / 钢琴 / 分离 / 歌声合成）」）；
  - `ok: false`、退出码非 0、或全程未出现 `###RESULT` → 失败（错误取 `error` 字段，否则取最后一行输出 / 退出码）。
- 环境隔离：进程环境里清空 `PYTHONHOME` / `PYTHONPATH` / `PYTHONSTARTUP`，设置 `PYTHONUTF8=1`、`PYTHONIOENCODING=utf-8`、`FUFUMIDI_DEP_SOURCE=cn|global`。
- **依赖源覆盖**（不改安装目录里的 `deps.py`）：
  1. 读取 `<dir>\resources\app.asar.unpacked\engine\deps.py`，在最后一个 `if __name__` 之前插入覆盖代码，写入临时文件 `%TEMP%\FuInstaller\deps_fi_<pid>.py` 并运行该副本，跑完删除临时文件（读不到 / 写不出时退回直接运行原脚本）。
  2. 覆盖的镜像表：

    | 依赖源 | `MIRRORS`（pip index，顺序回退，`None` 表示不走镜像） | `GIT_MIRROR_PREFIXES` | `RAW_MIRROR_PREFIXES` |
    | --- | --- | --- | --- |
    | 国内镜像（`cn`，默认） | `pypi.tuna.tsinghua.edu.cn/simple` → `mirrors.aliyun.com/pypi/simple` → `pypi.org/simple` → `None` | `gh.jasonzeng.dev/https://github.com/` → `ghfast.top/https://github.com/` → `gh-proxy.com/https://github.com/` → `https://github.com/` | 同上三个前缀 + `https://raw.githubusercontent.com/` |
    | 官方 PyPI（`global`） | `https://pypi.org/simple` → `None` | `https://github.com/` | `https://raw.githubusercontent.com/` |

- 便携包已带完整 `site-packages` 时这一步是纯自检（约 20–26 秒，**无需联网**）；缺失 / 损坏（如半更新导致 import 失败）才会 pip 补装。
- 超时 45 分钟；期间每 60ms 轮询一次，可被取消（取消同样触发回滚）。
- 若 `python.exe` 或 `deps.py` 不存在 → 标记 `skipped`（提示「未找到 Python 运行时或依赖脚本，已跳过依赖检查」），不视为失败。

### 3.8 收尾

1. 写 `<dir>\FuInstaller.json`（UTF-8），字段：

   ```json
   {
     "product": "FuFumidi",
     "version": "7.0.0",
     "tag": "v7.0.0",
     "source": "cnb",
     "asset": "FuFumidi-7.0.0-win-x64-unpacked.zip",
     "size": 975604822,
     "installedAt": "2026-12-19T12:00:00Z",
     "previousVersion": "6.7.16",
     "installer": "FuInstaller 1.0.1",
     "pythonDeps": "ok",
     "depsSource": "cn"
   }
   ```

   - `previousVersion` 仅升级（发生了交换）时写入；
   - `pythonDeps`：`ok` 或 `skipped`；`depsSource`：`cn` 或 `global`；`source`：`github` 或 `cnb`。
2. 创建 / 更新桌面快捷方式 `FuFumidi.lnk`（指向 `<dir>\FuFumidi.exe`，工作目录 `<dir>`，描述「FuFumidi 便携版」）；创建失败**不致命**，只在状态行提示。
3. 清理缓存：删除 `cache\*.zip`、`*.part`、`*.part.state`（`--local-zip` / `FUINSTALLER_LOCAL_ZIP` 的本地测试包不删）。
4. 升级时：`SpawnRmDirAsync(backupDir)` —— 启动独立子进程 `<本 exe> --rm-dir "<backup>"`（`CREATE_NO_WINDOW`，不继承句柄，安装器退出后仍继续删）。**不同步删**：5 万个小文件实测需数分钟，放后台不影响新版本立刻可用。
5. 置进度 1000，`InstallOutcome { ok, upgraded, previousVersion, installDir }`；界面显示完成页。

---

## 4. 失败恢复与残留目录

| 断点 / 场景 | 下次运行时的行为 |
| --- | --- |
| 升级已把旧目录改名，新目录尚未就位（① 后 ② 前断电 / 强杀） | `RecoverInterruptedUpgrade` 把 `<dir>.fuinstaller_old_*` 里最新的含 `FuFumidi.exe` 的目录改回 `<dir>`；若 `<dir>` 是半成品先挪走异步删除。之后按正常升级处理 |
| 新目录已就位，依赖阶段前中断 | 目标目录已是完整新版（含 `FuFumidiData`），`FuInstaller.json` 尚未写入或为旧值；用户重新运行 → 按「升级 / 重新安装」重新走一遍（缓存 zip 可能已删需重下；备份目录由 `SweepStaleUpgradeDirs` 异步删除） |
| 备份目录后台删除未完成，或上次遗留 `.fuinstaller_new_*` / `.fuinstaller_old_*` | 下次进入升级流程时 `SweepStaleUpgradeDirs` 重新派发 `--rm-dir` 子进程清理 |
| 全新安装解压中途被关闭 | 全新安装直接解压到目标目录。若此时尚未解出 `FuFumidi.exe`，下次运行会因「目录非空且不是 FuFumidi 安装目录」被拒绝 —— 删除该目录后重试；若已解出 `FuFumidi.exe` 则按升级 / 重装的暂存流程继续 |
| 下载中断 / 被限流 | `.part` + `.state` 留在 `%LOCALAPPDATA%\FuInstaller\cache`，下次点安装自动续传；若是旧版单流留下的连续前缀也会被接管。`HTTP 429` 不再直接判定失败：先减并发 + 按 `Retry-After` 全局限流暂停并重试（状态行会显示提示），只有重试耗尽才报「下载失败：服务器返回 HTTP 429（请求过多被限流），请稍后重试」 |
| 目标目录内有 FuFumidi 正在运行 | 升级开始前即拒绝：「检测到 FuFumidi 正在运行（FuFumidi.exe），请先完全退出后再更新」 |
| 依赖安装失败 | 升级：自动回滚到旧版本并在错误后标注；全新安装：删除新建目录后报错 |
| 回滚也失败 | 报错并给出备份目录绝对路径「（回滚失败，旧版本保留在 …）」，旧版本文件未丢失 |

---

## 5. 与 FuFumidi 应用内自动更新的区别

FuFumidi 有两条更新路径，互不依赖：

| | 应用内自动更新（FuFumidi 自带） | FuInstaller 便携版更新（本文） |
| --- | --- | --- |
| 入口 | 应用菜单「检查更新」/ 启动提示 | 运行 `FuInstaller.exe`，选同一安装目录 |
| 来源 | CNB / GitHub 的 `latest.yml`、`FuFumidi.Update*.zip` 差分事务包 | 官方 `FuFumidi-<ver>-win-x64-unpacked.zip` 全量绿色包 |
| 校验 | Ed25519 签名清单 `update-manifest.json` + 启动运行库兼容闸门 | HTTPS + 解压逐文件 CRC + `FuFumidi.exe` PE 版本校验 |
| 替换方式 | 事务更新器只替换改动文件（不搬运 `resources/python`） | 整目录暂存 + 同卷改名交换（含内置 Python 全量替换） |
| 数据 | 保留 `FuFumidiData/` 与 `%APPDATA%` 配置 | 只迁移安装目录内 `FuFumidiData/`；`%APPDATA%` 配置本就不动 |

> 注意：FuInstaller 是「全量替换」路径，不做差分下载；如果 CNB / GitHub 更新了运行时（如 6.6.0 的 Python 3.12），走 FuInstaller 升级是推荐的兜底方案。

---

## 6. 命令行与测试开关

```
FuInstaller.exe                                                     # 正常界面（自动查最新版）
FuInstaller.exe --headless --resolve-only [--source github|cnb]     # 仅解析并打印日志
FuInstaller.exe --headless --install "D:\FuFumidi" [--source github|cnb] [--deps-source cn|global]
FuInstaller.exe --local-zip "D:\pkg.zip" --skip-version             # 开发 / 测试：本地包、跳过 PE 版本校验
FuInstaller.exe --rm-dir "D:\path"                                  # 递归删除目录（内部后台清理用）
```

- `--headless` 日志写入 `%TEMP%\FuInstaller-headless.log`；退出码：`0` 成功 / `1` 安装失败 / `2` 解析失败 / `3` 参数缺失。
- 环境变量 `FUINSTALLER_LOCAL_ZIP`、`FUINSTALLER_SKIP_VERSION_CHECK=1` 与命令行开关等价；本地 zip 用完不删除、不进缓存。
- `--headless --install` 也支持对已有安装目录做升级测试（会走完整的事务交换 + 回滚逻辑）。

---

## 7. 已知限制与后续可做

- **界面没有取消按钮**（产品约定只保留最小选择）；关闭窗口会中断安装，残留目录按第 4 节处理。
- **新装中断的半成品目录不会自动清理**：当前只在升级路径用暂存目录；如果希望全新安装也具备同样的原子性，可统一走 `<dir>.fuinstaller_new_<pid>` 再改名（需同步调整 `createdNew` 判定与桌面快捷方式逻辑）。
- **未校验 release 资产的 SHA-256**：目前依赖 HTTPS、zip 内逐文件 CRC 与 PE 版本校验；GitHub / CNB API 的资产摘要可作为后续增强（`asset.digest`）。
- **仅 Windows x64**：假设全量包为 `-win-x64-unpacked.zip`；其他平台无对应资产。
- **安装器自身不自动更新**：每次运行都会解析最新 FuFumidi；FuInstaller 自身升级需重新分发 exe。
- **CNB 依赖兜底**：CNB 若缺便携包会自动回退 GitHub 并提示；要彻底走国内镜像，发版时需把 `-win-x64-unpacked.zip` 一并上传到 CNB 对应 release。
- **备份目录删除较慢**：`--rm-dir` 单线程递归删除 5 万小文件约需数分钟，已在后台子进程执行；若安装器立即再次启动升级，旧的 `.fuinstaller_old_*` 会被再次派发删除（幂等）。
