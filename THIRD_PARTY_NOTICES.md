# Third-Party Notices

FuInstaller 以 MIT License 发布（见 [LICENSE](LICENSE)）。构建产物包含或链接了以下第三方组件：

## MiaoUI Lite

- 版本：2.0.8
- 用途：Windows 原生界面库（窗口、控件、布局、GDI+ 渲染）
- 许可证：LGPL-3.0（`third_party/MiaoUILite/COPYING`、`third_party/MiaoUILite/COPYING.LESSER`）
- 源码位置：`third_party/MiaoUILite/`（完整源码随仓库提供，可直接用 `scripts/build.sh` 重新编译链接）
- 本地修改：
  - GCC / MinGW 兼容补丁（`MINGW_PATCHES.md`）
  - 行为修复补丁：最小化时 0×0 客户区不再触发 GDI+ 画布空指针崩溃（`MiaoUI/src/source/Window/Mui_BasicWnd.cpp`、`MiaoUI/src/source/Render/Graphs/Mui_GdipRender.cpp`）
- 上游项目：<https://github.com/Maplespe/MiaoUILite>

依据 LGPL-3.0，任何获取到本可执行文件的用户都可以使用仓库中提供的 MiaoUI Lite 源码（含上述修改）及 `scripts/build.sh` 重新构建并替换该库。

## miniz

- 版本：3.1.2
- 用途：zip 解压（`third_party/miniz/miniz.c`）
- 许可证：MIT（`third_party/miniz/LICENSE`）
- 上游项目：<https://github.com/richgel999/miniz>

## 品牌资源

- `resources/app.ico`、`resources/logo.png`：来自 FuFumidi 项目的品牌图标。
- `src/main.cpp` 中嵌入的字体名为系统字体（Microsoft YaHei UI），未随附任何字体文件。

## 构建工具链（不随仓库分发）

- 构建脚本默认使用 w64devkit（MinGW-w64 GCC）编译；该工具链仅用于构建，不包含在本仓库内。
