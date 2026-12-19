# FuInstaller

<p align="center">
  <img src="resources/logo.png" alt="FuInstaller logo" width="120" />
</p>

<p align="center">
  <a href="https://github.com/monologue82/FuInstaller/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/monologue82/FuInstaller" /></a>
  <a href="LICENSE"><img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-blue.svg" /></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-Windows%20x64-lightgrey.svg" />
</p>

FuFumidi 的便携版安装器 —— 用 **MiaoUI（MiaoUILite）** 写的原生 Windows 小工具，用来取代 NSIS 安装包。

- 只让用户选三样东西：**安装目录**、**下载源（GitHub / CNB）**、**依赖源（国内镜像 / 官方 PyPI）**
- **不写死版本号**：每次运行自动向远端查询 FuFumidi 最新版本（GitHub `releases/latest` / CNB releases），按资产名后缀 `-win-x64-unpacked.zip` 动态匹配
- 不下载 NSIS 安装包：直接拉取官方「绿色版全量包」并解压成**独立目录**（自带 Python 运行时、引擎、模型等完整环境）
- 安装后自动校验 / 补装 Python 依赖；对已有安装执行**事务式升级**（暂存解压 → 目录交换 → 保留 `FuFumidiData` → 失败回滚）
- 界面风格参考 **MToolBox**（深灰绿底、圆角卡片、侧栏步骤），带动画：步骤指示条滑动、状态点呼吸、进度条缓动 + 流光、阶段标题淡入上浮、主按钮呼吸
- 单文件、静态链接、零运行库依赖（约 6 MB）

## 下载

从 [Releases](https://github.com/monologue82/FuInstaller/releases/latest) 下载 `FuInstaller.exe`，双击运行即可。安装器每次启动都会自动解析 FuFumidi 最新版，不需要随 FuFumidi 发版重新编译。

> 完整流程、状态机、失败回滚矩阵与断点恢复见 [`docs/UPDATE_FLOW.md`](docs/UPDATE_FLOW.md)。

## 工作流程

1. **解析版本**（后台线程）
   - GitHub：`GET https://api.github.com/repos/qdTXTbp/FuFumidi/releases/latest`（API 不可用时回退到 `releases/latest` 跳转页）
   - CNB：`GET https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases?page=1&page_size=100`，取 `is_latest` 的 release
   - 从资产里选以 `-win-x64-unpacked.zip` 结尾的文件；版本号 = `tag_name` 去掉前缀 `v`
2. **下载**（WinHTTP，**多线程分段并发**：初始 12 路、成功后逐步回到 16 路，每段 8 MiB、工作窃取，写入预分配的 `.part`；`range 0-0` 探测总大小与 Range 支持，不支持则回退单流下载。缓存于 `%LOCALAPPDATA%\FuInstaller\cache`，进度带速度 / 剩余时间）
   - **限流自适应**：遇到 `HTTP 429 / 503` 时自动减半并发（最低 2 路）、按 `Retry-After` 全局暂停所有线程再重试（每块最多 14 次尝试，退避 0.8s→15s），状态行提示「服务器限流（HTTP 429），已自动降低并发并等待重试」；探测请求同样带重试
   - 断点续传：完成的分段记录在同名 `.part.state` 里，中断后重开只补未完成分段；旧版单流下载留下的连续 `.part` 前缀也会自动接管（已完整覆盖的分段不重下）
   - 每段失败自动重试 4 次，某个连接慢不会拖住其它段（工作窃取）
3. **解压**（miniz，6 线程按连续区间写入目标目录，支持长路径与 UTF-8 条目名，逐文件 CRC 校验）
4. **校验**（`FuFumidi.exe`、`resources\app.asar` 存在；PE 文件版本与目标版本一致）
   - 若目标目录已有 FuFumidi：解压与校验在兄弟临时目录 `<目录>.fuinstaller_new_<pid>` 里完成，旧版本全程不动
   - 校验通过后交换目录：旧目录 → `<目录>.fuinstaller_old_<pid>`，临时目录 → 目标目录，再把旧目录里的 `FuFumidiData` 整体迁到新目录；任何一步失败自动回滚
5. **配置 Python 依赖**：用装好的内置 Python 运行 `resources\app.asar.unpacked\engine\deps.py install --group all`
   - 便携包自带完整 site-packages 时只做全组自检（约 20 秒，不需要联网）；缺失/损坏的包会由 deps.py 用 pip 自动补装
   - 依赖源可选：**国内镜像**（清华 → 阿里云 → PyPI，GitHub 资产走国内加速前缀）或 **官方 PyPI**（pypi.org，GitHub 资产直连）
   - 不改安装目录里的 `deps.py`，而是复制到 `%TEMP%\FuInstaller\deps_fi_<pid>.py` 并在 `__main__` 前覆盖镜像表（同时传 `FUFUMIDI_DEP_SOURCE` 环境变量）
6. **收尾**（写入 `FuInstaller.json` 版本记录，含 `pythonDeps`、`depsSource`，升级时还有 `previousVersion`；在桌面创建 `FuFumidi.lnk`；清理缓存 zip；升级时异步删除旧版本备份目录）

## 更新 / 升级已有安装

> 完整流程、状态机、失败回滚矩阵与断点恢复见 [`docs/UPDATE_FLOW.md`](docs/UPDATE_FLOW.md)。

- 选定目录下已有 `FuFumidi.exe` 时自动按升级处理：
  - 界面提示当前版本与目标版本（`检测到 v6.7.16，将升级到 v7.0.0 · 保留 FuFumidiData，旧版本文件自动清理`），主按钮相应变为 **升 级 / 重新安装 / 降 级**
  - 旧版所有程序文件（`resources/`、旧引擎、旧 site-packages 等）整体替换，不留残余；只有 `FuFumidiData` 被原样迁移保留
  - 升级前检查目标目录内是否有正在运行的进程（`FuFumidi.exe`、内置 `python.exe` 等），有则拒绝并提示先退出
  - 新版本依赖安装失败会自动回滚到旧版本
  - 旧版本备份由独立子进程 `FuInstaller.exe --rm-dir <目录>` 在后台删除（5 万个小文件实测需数分钟，不影响新版本使用；安装器关闭后子进程仍继续删）；若上次升级在两次改名之间异常中断，下次运行会自动把旧目录恢复回来，未删完的 `.fuinstaller_new_*` / `.fuinstaller_old_*` 也会被清扫

目标目录规则：目录不存在则新建；已存在且为空可用；已是 FuFumidi 目录则走事务式升级（整目录替换、`FuFumidiData` 保留、失败回滚）；非空普通目录会被拒绝。

## CNB 下载源说明

CNB 镜像（`FuFuCloud-mirror/FuFuMIDI`）的 `v7.0.0` release 已补传 `FuFumidi-7.0.0-win-x64-unpacked.zip`，选择 CNB 会直接从国内镜像下载。

兜底逻辑仍然保留：如果以后某个版本 CNB 未上传便携包，会自动回退到 GitHub 下载并在界面提示。

## 构建

发布用的 `FuInstaller.exe` 已用 **w64devkit（MinGW-w64 GCC 16, 静态链接）** 构建，产物单文件约 6 MB，无需额外运行库。

```bash
# 方式一：已有 w64devkit，用 W64DEVKIT 指定根目录
W64DEVKIT=/path/to/w64devkit bash scripts/build.sh
# 方式二：把任意 MinGW-w64 的 bin 放进 PATH，直接构建
bash scripts/build.sh
# -> dist/FuInstaller.exe
```

> 仓库里记录的默认路径是作者本机的 `D:/FuInstaller_work/w64devkit/w64devkit`，不存在时脚本会直接使用 PATH 中的 `g++`。

说明：
- MiaoUILite 官方推荐 VS2022(MSVC v143)，本机没有 MSVC，所以用 w64devkit 编译；为此在 `compat/` 放了两个 MinGW 兼容头（`textserv.h` 补 `ITextHost2 / ITextServices2`，`ShObjIdl_core.h` 转到 `shobjidl.h`），并对 `third_party/MiaoUILite` 打了 5 处 GCC 兼容小补丁，详见 `third_party/MiaoUILite/MINGW_PATCHES.md`（补丁都是 `#ifdef _MSC_VER` 分支/容忍性改动，MSVC 仍可原样编译）。
- 链接库：`winhttp gdiplus shlwapi msimg32 winmm uxtheme imm32 dwmapi ole32 oleaut32 uuid comdlg32 comctl32 gdi32 shell32 user32 advapi32 version`。
- 图标来自 `resources/app.ico`（由 `windres` 编译进 `app.res.o`）。

## 命令行 / 测试开关

```
FuInstaller.exe                                       # 正常界面
FuInstaller.exe --headless --resolve-only [--source cnb]
FuInstaller.exe --headless --install "D:\FuFumidi" [--source github|cnb] [--deps-source cn|global]
FuInstaller.exe --local-zip "D:\pkg.zip" --skip-version   # 开发用：用本地包跳过下载/版本校验
```

- `--headless` 模式日志写到 `%TEMP%\FuInstaller-headless.log`，退出码 0 成功 / 1 安装失败 / 2 解析失败 / 3 参数缺失。
- 环境变量 `FUINSTALLER_LOCAL_ZIP`、`FUINSTALLER_SKIP_VERSION_CHECK=1` 与命令行开关等价（测试用，不会删除本地包）。

## 目录结构

```
FuInstaller/
├─ src/
│  ├─ main.cpp        MiaoUI 界面、动画循环、事件、CLI/headless 入口
│  ├─ installer.h/cpp 版本解析、下载→解压→校验→Python 依赖→收尾流水线
│  ├─ http.h/cpp      WinHTTP：GET 文本 + 16 线程分段下载（Range 探测 / .state 断点续传 / 单流回退）
│  ├─ zipx.h/cpp      miniz 多线程解压（长路径/UTF-8/CRC）
│  ├─ json.h/cpp      极小 JSON 解析器
│  └─ strutil.h       字符串 / 时间 / 大小格式化
├─ compat/            MinGW 兼容头（textserv.h、ShObjIdl_core.h）
├─ third_party/
│  ├─ MiaoUILite/     MiaoUI Lite 2.0.8 源码（LGPL-3.0，已打 GCC 补丁）
│  └─ miniz/          miniz 3.1.2（MIT）
├─ resources/         app.ico / app.rc / logo.png
├─ docs/
│  └─ UPDATE_FLOW.md  FuFumidi 更新流程规范（状态机 / 事务升级 / 回滚 / 恢复）
├─ scripts/build.sh   构建脚本
├─ LICENSE            MIT License
├─ THIRD_PARTY_NOTICES.md  第三方组件与许可证声明
└─ dist/FuInstaller.exe（.gitignore 忽略，见 Releases）
```

## 状态与已知限制

- 界面只保留必需信息：左侧步骤（获取最新版本 / 安装设置 / 下载与安装 / 安装完成）、右侧版本卡片、安装目录 + 下载源 + 依赖源、进度与主按钮。
- 安装中关闭窗口不会中止后台解压线程之外的状态清理，可能在目标目录留下半成品；重新运行安装器覆盖即可。
- 没有取消按钮（需求要求不提供更多选择）。
- 自动更新自身：未实现（每次运行都会取最新版 FuFumidi）。

## 开源协议

- 本项目源码以 [MIT License](LICENSE) 开源，Copyright (c) 2026 FuFumidi。
- 第三方组件：**MiaoUI Lite**（LGPL-3.0，完整源码位于 `third_party/MiaoUILite/`，本地 GCC 兼容补丁与行为修复见 [`third_party/MiaoUILite/MINGW_PATCHES.md`](third_party/MiaoUILite/MINGW_PATCHES.md)）、**miniz**（MIT，`third_party/miniz/`）。
- 图标等品牌资源来自 FuFumidi 项目。
- 详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

## 相关项目

- [FuFumidi](https://github.com/qdTXTbp/FuFumidi) —— 离线 MIDI 桌面工作站（本安装器的安装目标）
- [MiaoUILite](https://github.com/Maplespe/MiaoUILite) —— 界面库
