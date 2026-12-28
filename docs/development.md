# 开发环境、构建与启动

在 Windows x64 的 MSVC 开发终端中执行命令。路径以仓库根目录为工作目录。每种配置使用独立构建目录。

| 项目 | 要求 |
| --- | --- |
| 编译器、生成器 | CMake 3.25 或更高，C++20。桌面或 OpenCV 构建要求 x64 MSVC、仅 Release、运行库 `/MD`。已验证环境使用 Visual Studio 18 的 MSVC 19.51 和 Ninja。 |
| Qt 桌面 | Qt 6.11.1，Widgets、OpenGL 和 Svg。Qt 专项还需 Qt Test。`CMAKE_PREFIX_PATH` 指向 Qt 安装前缀。构建时将 Qt 自带的 `translations/qtbase_zh_CN.qm` 嵌入程序。缺少该文件时 CMake 会提示，Qt 标准按钮将使用原文。 |
| QtNodes | 3.0.16，固定到 `7c6341a66a8e46b8988140b9e60d892b6a3560b3`。CMake 校验 SHA-256；离线用 `VISIONPRO_QTNODES_ARCHIVE` 指向对应归档。 |
| OpenCV | 4.14.0-pre Windows x64 Release，含 `core`、`imgproc`、`imgcodecs` 的导入库和 DLL。`OpenCV_DIR` 指向 `OpenCVConfig.cmake` 所在目录。 |
| MVS | 可选的海康 GigE/USB 后端，默认关闭。启用需 Windows x64 SDK 的 `MvCameraControl.h`、`MvCameraControl.lib` 和运行时 DLL。可用 `MVCAM_COMMON_RUNENV`，或显式给出 `VISIONPRO_MVS_INCLUDE_DIR`、`VISIONPRO_MVS_LIBRARY`。 |
| Python | OpenCV 与 `BUILD_TESTING` 同时启用时需要 Python 3；部分设备与 Qt 专项也依赖 Python 对端。 |

[根 CMake 配置](../CMakeLists.txt) · [QtNodes 归档](../cmake/QtNodes.cmake) · [MVS 配置](../source/infrastructure/CMakeLists.txt)

## 配置新目录

在 MSVC 开发终端中使用 Ninja。设置 `VISIONPRO_QT_PREFIX` 和 `OpenCV_DIR` 指向本机安装目录。离线配置时为桌面构建追加 `"-DVISIONPRO_QTNODES_ARCHIVE=<归档路径>"`。本机路径可写入本机的 `CMakeUserPresets.json`。MVS 构建需要设置上表列出的 SDK 路径及运行库环境。

| `out/build/` 下的目录 | 配置 | 用途 |
| --- | --- | --- |
| `cli-debug` | Debug | 调试基础 CLI |
| `cli-release` | Release | 基础 CLI |
| `vision-release` | Release + OpenCV | 无界面视觉执行 |
| `desktop-release` | Release + OpenCV + Qt | 桌面及离屏测试 |
| `desktop-mvs-release` | Release + OpenCV + Qt + MVS | 含相机 SDK 的桌面构建 |

本机 `CMakeUserPresets.json` 可为上表五个目录分别配置同名的 configure 和 build 预设。先用 `cmake --list-presets=all` 确认当前机器提供的预设。本机保留的 `Qt-Debug` 指向 `cli-debug`，`Qt-Release` 指向 `desktop-release`。这两个别名与对应配置共用目录。机器相关路径只存入本机配置。

```powershell
chcp.com 65001 | Out-Null
cmake --preset desktop-release
if ($LASTEXITCODE -ne 0) { throw '桌面配置失败' }
cmake --build --preset desktop-release --parallel 4
```

没有本机预设时，从下面的命令中选择所需配置。中文 MSVC 环境中建议在配置和编译前使用相同的 UTF-8 控制台编码，避免 Ninja 错读 `/showIncludes` 的依赖信息。

```powershell
chcp.com 65001 | Out-Null
$base = @('-S', '.', '-G', 'Ninja', '-DBUILD_TESTING=ON')
$release = $base + '-DCMAKE_BUILD_TYPE=Release'
$vision = $release + @('-DVISIONPRO_WITH_OPENCV=ON', "-DOpenCV_DIR=$env:OpenCV_DIR")
$desktop = $vision + @('-DVISIONPRO_WITH_GUI=ON', "-DCMAKE_PREFIX_PATH=$env:VISIONPRO_QT_PREFIX")

cmake @base -B out/build/cli-debug -DCMAKE_BUILD_TYPE=Debug
cmake @release -B out/build/cli-release
cmake @vision -B out/build/vision-release
cmake @desktop -B out/build/desktop-release -DVISIONPRO_WITH_MVS=OFF
cmake @desktop -B out/build/desktop-mvs-release -DVISIONPRO_WITH_MVS=ON
```

切换编译器或生成器时使用新目录。首次编译后用 `ninja -C out/build/cli-release -t deps` 查看依赖，确认 `id.cpp.obj` 能追踪到 `id.hpp`。若中文前缀乱码且依赖为零，切换编码后用 `cmake --fresh` 重新配置该目录并执行一次 `cmake --build <目录> --clean-first`。

## 构建和启动

已有配置可直接构建目标。以下产物路径对应以上 Ninja 配置。

```powershell
cmake --build out/build/desktop-release --target visionpro_gui visionpro_cli --parallel 4
if ($LASTEXITCODE -ne 0) { throw '桌面构建失败' }
cmake --build out/build/cli-release --target visionpro_cli --parallel 4
if ($LASTEXITCODE -ne 0) { throw '基础 CLI 构建失败' }
```

默认构建只包含轻量 CTest 所需的测试程序。在 PowerShell 7.2 及以上的 MSVC 开发终端运行 `./tests/run_regression.ps1 -BuildDir out/build/desktop-release -Group all -ListOnly` 查看离线回归范围。去掉 `-ListOnly` 后构建并运行，另可选择[压力与设备专项](../tests/README.md#分组回归)。

Windows 桌面目标 `visionpro_gui` 链接后会在程序旁部署 Qt 运行库、`platforms/qwindows.dll` 等插件和构建所用的 OpenCV DLL。可以直接从资源管理器启动，无需把 Qt、OpenCV 开发目录加入系统 `PATH`。启用 MVS 时仍需安装厂商的 x64 运行库。GUI 不带参数时打开空方案，位置参数接受方案目录或 `solution.json`。CLI 和独立测试程序按各自依赖设置运行库搜索路径。

```powershell
& ./out/build/desktop-release/source/ui/visionpro_gui.exe ./samples/blob-analysis/solution.json
& ./out/build/cli-release/source/app/visionpro_cli.exe --help
```

CLI 的 `run` 按流程 ID 运行，输入用 `--input id=value`。`run-solution` 按方案入口执行，`replay` 在同一会话逐轮执行，`trigger` 重放触发，`listen` 启动方案接收事件。`--root "id=目录"` 提供命名资源根。`save` 会修改清单，调试迁移使用副本。`archive-list` 与 `archive-extract` 用于项目图像归档。[当前样例](README.md#正式节点和当前样例) · [工作台](design/workbench.md)

## 桌面版安装验证

在新的安装目录验证部署，避免加载上一次构建留下的 DLL。以下命令更新支持真机的安装版。使用非 MVS 版本时将 `$tree` 改为 `desktop-release`。仅构建程序不会更新 `out/install`。

```powershell
$tree = 'desktop-mvs-release'
cmake --build "out/build/$tree" --target visionpro_gui --parallel 4
if ($LASTEXITCODE -ne 0) { throw '桌面构建失败' }
cmake --install "out/build/$tree" --config Release --component VisionProGui --prefix "$PWD/out/install/$tree"
if ($LASTEXITCODE -ne 0) { throw '桌面安装失败' }
& "./out/install/$tree/bin/visionpro_gui.exe"
```

安装目录包含 `bin/qt.conf`、Qt 与 OpenCV 运行库和 `plugins/platforms/qwindows.dll`。复制安装版时应保留整个目录结构。目标机器需提供 MSVC 运行库，MVS 版还需 x64 相机运行库。复核时从当前进程的 `PATH` 去掉 Qt 与 OpenCV 的开发目录，清除 Qt 插件路径覆盖。确认主窗口打开、界面可响应并正常退出，编辑操作另跑[桌面回归](../tests/README.md#分组回归)。

## 验证和排查

在已有 Ninja 目录用 `cmake --build <目录> --target help` 查看目标，用 `ctest --test-dir <目录> -C Release --show-only=json-v1` 查默认注册。功能复测按[测试指南](../tests/README.md)执行。历史构建与阶段日志参阅[历史索引](history/README.md)。
