# MiaoUILite 2.0.8 — MinGW-w64 (GCC) 兼容补丁

上游：https://github.com/Maplespe/MiaoUILite （LGPL-3.0，`COPYING` / `COPYING.LESSER` 随源码保留）

官方只支持 VS2022 / MSVC v143。为了在无 MSVC 的机器上用 w64devkit 构建，做了下面 5 处最小改动
（均保持 MSVC 分支不变）：

1. `MiaoUI/src/source/Mui_Debug.cpp`
   `__ADDRESS__` 原来只有 `_MSC_VER` 与 `__clang__` 两个分支，增加 `defined(__GNUC__)` → `__builtin_return_address(0)`。
2. `MiaoUI/src/include/Mui_Error.h` / `MiaoUI/src/source/Mui_Error.cpp`
   `MError` 继承 `std::exception` 并调用 `std::exception(what)`（MSVC 扩展构造函数）。
   改为继承 `std::runtime_error`（同样派生自 `std::exception`），各构造函数补 `std::runtime_error("")` 初始化。
3. `MiaoUI/src/source/Render/Node/Mui_UINodeBase.cpp`
   `sizeof UIBkgndStyle` → `sizeof(UIBkgndStyle)`（GCC 不接受该写法）。
4. `MiaoUI/src/include/Mui_XML.h`
   `#define MXMLCODE(code) L#code`（MSVC 扩展：字符串化前加宽前缀）在 GCC 不成立；
   GCC 分支改为两段式 `L##x` 拼接宏 `_MUI_WIDEN_(#code)`。
5. `compat/textserv.h`（项目 compat 目录，编译时 `-Icompat` 优先）
   补 Windows SDK 里的 `ITextHost2` / `ITextServices2` 与 `TXTBIT_D2DDWRITE`（MinGW 的 `textserv.h` 没有）。
   `compat/ShObjIdl_core.h` 转发到 `shobjidl.h`（MinGW 没有大写 SDK 头名）。

编译参数（见 `scripts/build.sh`）：
`-include math.h -include cmath -include algorithm -include share.h -fno-access-control`
（补 `round`/`fabs`/`std::find`/`_SH_DENYNO` 等 MSVC 头文件传递引入的符号，`-fno-access-control` 绕过
`Mui_RenderDef.cpp` 里 MSVC 允许的私有成员访问）。
