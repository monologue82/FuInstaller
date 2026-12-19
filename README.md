# FuInstaller

FuFumidi 的便携版安装器 —— 用 **MiaoUI（MiaoUILite）** 写的原生 Windows 小工具，用来取代 NSIS 安装包。

- 只让用户选两样东西：**安装目录**、**下载源（GitHub / CNB）**
- **不写死版本号**：每次运行自动向远端查询 FuFumidi 最新版本（GitHub `releases/latest` / CNB releases），按资产名后缀 `-win-x64-unpacked.zip` 动态匹配
- 不下载 NSIS 安装包：直接拉取官方「绿色版全量包」并解压成**独立目录**（自带 Python 运行时、引擎、模型等完整环境）
- 界面风格参考 **MToolBox**（深灰绿底、圆角卡片、侧栏步骤），带动画：步骤指示条滑动、状态点呼吸、进度条缓动 + 流光、阶段标题淡入上浮、主按钮呼吸

## 工作流程

1. **解析版本**（后台线程）
   - GitHub：`GET https://api.github.com/repos/qdTXTbp/FuFumidi/releases/latest`（API 不可用时回退到 `releases/latest` 跳转页）
   - CNB：`GET https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases?page=1&page_size=100`，取 `is_latest` 的 release
   - 从资产里选以 `-win-x64-unpacked.zip` 结尾的文件；版本号 = `tag_name` 去掉前缀 `v`
2. **下载**（WinHTTP，可断点续传 `Range`，缓存于 `%LOCALAPPDATA%\FuInstaller\cache`，进度带速度 / 剩余时间）
3. **解压**（miniz，6 线程按连续区间写入目标目录，支持长路径与 UTF-8 条目名，逐文件 CRC 校验）
4. **校验**（`FuFumidi.exe`、`resources\app.asar` 存在；PE 文件版本与目标版本一致）
5. **收尾**（写入 `FuInstaller.json` 版本记录；在桌面创建 `FuFumidi.lnk`；清理缓存 zip）

目标目录规则：目录不存在则新建；已存在且为空可用；已是 FuFumidi 目录则原地覆盖升级（`FuFumidiData` 数据保留）；非空普通目录会被拒绝。

## CNB 下载源说明

CNB 镜像（`FuFuCloud-mirror/FuFuMIDI`）目前**只上传安装包与更新资产，没有上传 `-win-x64-unpacked.zip`**（仓库脚本注释：绿色版 zip 只放 GitHub，CNB 配额有限）。

因此选择 CNB 时：
- CNB 若已有该版本便携包 → 直接从 CNB 下载；
- CNB 缺包 → **自动回退到 GitHub 下载**，并在界面提示「CNB 尚未上传便携包，已自动改用 GitHub 下载」。

如果以后要让 CNB 源真正生效，发布时把 `FuFumidi-<ver>-win-x64-unpacked.zip` 一并上传到 CNB 的对应 release 即可（安装器按同样的资产名规则查找，无需改代码）。

## 构建

当前目录 `dist/FuInstaller.exe` 已用 **w64devkit（MinGW-w64 GCC 16, 静态链接）** 构建，产物单文件约 6 MB，无需额外运行库。

```bash
# 默认在 D:/FuInstaller_work/w64devkit/w64devkit 查找工具链，可用 W64DEVKIT 覆盖
bash scripts/build.sh
# -> dist/FuInstaller.exe
```

说明：
- MiaoUILite 官方推荐 VS2022(MSVC v143)，本机没有 MSVC，所以用 w64devkit 编译；为此在 `compat/` 放了两个 MinGW 兼容头（`textserv.h` 补 `ITextHost2 / ITextServices2`，`ShObjIdl_core.h` 转到 `shobjidl.h`），并对 `third_party/MiaoUILite` 打了 5 处 GCC 兼容小补丁，详见 `third_party/MiaoUILite/MINGW_PATCHES.md`（补丁都是 `#ifdef _MSC_VER` 分支/容忍性改动，MSVC 仍可原样编译）。
- 链接库：`winhttp gdiplus shlwapi msimg32 winmm uxtheme imm32 dwmapi ole32 oleaut32 uuid comdlg32 comctl32 gdi32 shell32 user32 advapi32 version`。
- 图标来自 `resources/app.ico`（由 `windres` 编译进 `app.res.o`）。

## 命令行 / 测试开关

```
FuInstaller.exe                                       # 正常界面
FuInstaller.exe --headless --resolve-only [--source cnb]
FuInstaller.exe --headless --install "D:\FuFumidi" [--source github|cnb]
FuInstaller.exe --local-zip "D:\pkg.zip" --skip-version   # 开发用：用本地包跳过下载/版本校验
```

- `--headless` 模式日志写到 `%TEMP%\FuInstaller-headless.log`，退出码 0 成功 / 1 安装失败 / 2 解析失败 / 3 参数缺失。
- 环境变量 `FUINSTALLER_LOCAL_ZIP`、`FUINSTALLER_SKIP_VERSION_CHECK=1` 与命令行开关等价（测试用，不会删除本地包）。

## 目录结构

```
FuInstaller/
├─ src/
│  ├─ main.cpp        MiaoUI 界面、动画循环、事件、CLI/headless 入口
│  ├─ installer.h/cpp 版本解析、下载→解压→校验→收尾流水线
│  ├─ http.h/cpp      WinHTTP：GET 文本 + 可续传下载（代理自动发现）
│  ├─ zipx.h/cpp      miniz 多线程解压（长路径/UTF-8/CRC）
│  ├─ json.h/cpp      极小 JSON 解析器
│  └─ strutil.h       字符串 / 时间 / 大小格式化
├─ compat/            MinGW 兼容头（textserv.h、ShObjIdl_core.h）
├─ third_party/
│  ├─ MiaoUILite/     MiaoUI Lite 2.0.8 源码（LGPL-3.0，已打 GCC 补丁）
│  └─ miniz/          miniz 3.1.2（MIT）
├─ resources/         app.ico / app.rc
├─ scripts/build.sh   构建脚本
└─ dist/FuInstaller.exe
```

## 状态与已知限制

- 界面只保留必需信息：左侧步骤（获取最新版本 / 安装设置 / 下载与解压 / 安装完成）、右侧版本卡片、安装目录 + 下载源、进度与主按钮。
- 安装中关闭窗口不会中止后台解压线程之外的状态清理，可能在目标目录留下半成品；重新运行安装器覆盖即可。
- 没有取消按钮（需求要求不提供更多选择）。
- 自动更新自身：未实现（每次运行都会取最新版 FuFumidi）。
