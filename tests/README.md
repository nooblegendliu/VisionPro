# 测试指南

在仓库根目录运行。`$buildDir` 填写[已配置的 Ninja 构建目录](../docs/development.md)。桌面与视觉专项需设置 Qt、OpenCV Release DLL 路径。Qt 用例可用 `QT_QPA_PLATFORM=offscreen`。以下设备测试使用模拟器、固定向量和本机回环。

## 分组回归

在 PowerShell 7.2 或更高版本的 x64 MSVC 开发终端运行 [run_regression.ps1](run_regression.ps1)。先按开发指南配置 Ninja 目录并启用 `BUILD_TESTING`。全套回归需要 Python 3，桌面专项需要 Qt Test，MVS 运行库按开发指南设置。脚本构建选定目标，按 CMake 导入路径临时添加 Qt 和 OpenCV DLL 目录，并以 `offscreen` 平台执行 Qt 测试。

```powershell
./tests/run_regression.ps1 -BuildDir out/build/desktop-release -Group all -ListOnly
./tests/run_regression.ps1 -BuildDir out/build/desktop-release -Group all -Parallel 4 -ReportPath out/desktop-tests.json
./tests/run_regression.ps1 -BuildDir out/build/cli-release -Group stress -StressRounds 20
./tests/run_regression.ps1 -BuildDir out/build/cli-release -Group communication -MigrationRounds 20
./tests/run_regression.ps1 -BuildDir out/build/cli-release -Group storage
./tests/run_regression.ps1 -BuildDir out/build/vision-release -Group stress -StressRounds 20
./tests/regression_report_tests.ps1 -BuildDir out/build/cli-release
```

| `-Group` | 运行范围 |
| --- | --- |
| `smoke` | 下表中的默认 CTest |
| `core` | 标识、领域值、几何、图像、结果、类型和工具描述 |
| `model` | 绑定、引用解析、模型校验、快照、运行请求、结果隔离与事件及控制器引用复制 |
| `compatibility` | 四套历史方案、读写、另存、子图、冲突和迁移。启用 OpenCV 后增加输出图像兼容及 Blob 图层。另存和独立复制覆盖通信目标。 |
| `runtime` | 目标准入、取消、并发与排队、会话发布、文件资源、模拟相机租约、触发采集与路由预检 |
| `communication` | 发送数据、通知、轮询、PLC 协议、通信包和自动化，以及 CLI 结束符、切换方案和设备迁移回环 |
| `camera` | 模拟设备、采集流、相机路由、信号和 CLI 硬触发分派。MVS 构建另测离线帧转换。 |
| `storage` | 本地及打包归档、FTP 回环与恢复补传。启用 OpenCV 后增加 CLI 图像输出。 |
| `vision` | 图像源、判定、格式化与分支。启用 OpenCV 后增加算法、ROI、图像工具、样例执行和跳过缺图后的条目对应检查。 |
| `ui` | 发送格式与图像预览、流程画布、运行生命周期、设备编辑及运行、ROI 手势、模块配置和节点工作台 |
| `stress` | 重复设备安装和发布、连接释放、回调重入及异常、并发准入、分支汇合、相机租约、路由和 CLI 的方案、监听与触发预检。默认 20 轮。 |
| `hardware` | 仅显式选择时在 MVS 构建运行设备枚举，需具备现场条件。 |
| `all` | 默认选择，按清单运行当前配置的全部离线测试，重叠用例只跑一次。压力重复与实机枚举单独运行。 |

[测试清单](regression_suites.csv)登记测试程序、所需能力和参数模式。新增测试目标时同步更新。脚本先将清单与当前 `build.ninja` 的测试可执行目标核对，单列迁移夹具。`-ListOnly` 只检查和列出用例，不构建或运行。`-ReportPath` 将程序清单、排除原因、各次退出码和 Qt 跳过数写入 JSON，父目录需已存在。

运行报告在开始时原子替换为 `Running`，包含独立的 `RunId`、配置、分组和时间。完成时核对 `SelectedCount`（程序）、`SelectedCalls` 与 `ExecutedCalls`（调用），并查看 `Status`、`Reason`、`Excluded` 和 `Results`。组内程序全部因能力不足而排除时为 `NotRun`，不能计为通过。构建或执行失败、应运行却缺失时为 `Failed`。只有完成核对才为 `Passed`。`-ListOnly` 不改报告。[独立自测](regression_report_tests.ps1)使用已经构建过默认 CTest 目标的基础 CLI 目录，在临时报告中模拟构建与执行错误。

[监听和触发回环](app/command_preflight_loopback.py)使用 1 个或 6 个随机端口，分别核对加载通知开关、连接数、字节数和受理次数。模拟相机正向夹具为 4 个脉冲配置 4 个运行槽并禁用排队，核对每帧立即受理、完整执行且无重复或丢帧。单槽排队和忙碌由准入与路由用例单独验证。基础 CLI 跑 `core`，启用 OpenCV 时增加本地图像触发。该脚本接入 `runtime`、`camera`、`communication`、`stress` 和 `all`。[缺图清单](app/image_sequence_skip.py)在 OpenCV 配置的 `vision`、`runtime` 和 `all` 中执行。

`-MigrationRounds` 只控制旧 PLC 回环的重复次数，默认 1。`-StressRounds` 只用于 `stress`，CLI 预检在一次 Python 调用内重复。程序数按目标去重，调用数逐项累计，整套 CTest 或 Qt 测试各算一次调用。缺少构建能力或需显式选择的程序标为 `[SKIP]`，不计入通过数。清单不符、构建失败、漏跑或测试失败都会报错。

`visionpro_historical_compatibility_tests` 在临时目录复制 [历史夹具](fixtures/historical-samples)。S4 校验读图与阈值升级、图像资源及退役节点诊断。S6 计算、通信、并发方案校验类型、标识、绑定、连线及循环配置。通信夹具只走离线读写，零连接检查由 `device_migration_loopback.py` 单独执行。

独立引擎关闭的回归分两层。`runtime` 的 `atomic_admission` 检查拒绝、激活失败重试、并发关闭和释放异常，`communication` 的 `workflow_signal_lifecycle` 在外部继续持有资源对象时检查断开、快照复用及重开。桌面 `ui` 组中的 `visionpro_node_ui_tests` 可用 `debugs_named_tcp_send`、`debugs_named_plc_send`、`debugs_constant_named_send_and_rejects_invalid_edits`、`debugs_shared_send` 单独复测调试输入。

## 默认 CTest

| 条目 | 构建条件与目标 | 验证范围 |
| --- | --- | --- |
| `app.production_catalog` | `BUILD_TESTING=ON`；`visionpro_production_dependency_tests` | 正式注册目录和功能开关 |
| `app.production_dependency_smoke` | 同上 | 正式运行链及依赖边界 |
| `app.image_binarization_save` | 另需 OpenCV、Python 3 和 `visionpro_cli` | 从样例执行二值化、保存 BMP、核对像素 |

```powershell
$buildDir = 'out/build/desktop-release'
cmake --build $buildDir --config Release --target visionpro_cli visionpro_production_dependency_tests
if ($LASTEXITCODE -ne 0) { throw '冒烟目标构建失败' }
ctest --test-dir $buildDir -C Release --no-tests=error --output-on-failure
if ($LASTEXITCODE -ne 0) { throw '默认 CTest 失败' }
```

基础目录 `out/build/cli-release` 登记前两项；启用 OpenCV 时登记三项。下列专项通过 CMake 按需构建后直接执行，结果与默认冒烟分别记录。

## 节点专项

构建方式为 `cmake --build $buildDir --target <目标>`。可执行文件为 `$buildDir/tests/tools/<目标>.exe`。无参数执行主套件；另列的参数用于专项子组。

| 节点 | 目标 | 功能开关与参数 |
| --- | --- | --- |
| 图像源 | `visionpro_image_source_tests` | 基础；启用 OpenCV 时另测本地图像 |
| 条件检测 | `visionpro_condition_detection_tests` | 基础 |
| 分支 | `visionpro_integer_branch_tests` | 基础 |
| 格式化 | `visionpro_formatting_tests` | 基础 |
| 发送数据 | `visionpro_send_data_tests` | 基础；本机通信对端、队列与变量 |
| 二值化 | `visionpro_threshold_tests` | OpenCV；`geometry` 核对坐标与区域 |
| Blob 分析 | `visionpro_blob_analysis_algorithm_tests`、`visionpro_blob_analysis_runtime_tests` | OpenCV；算法结果与执行隔离 |
| 输出图像 | `visionpro_image_output_tests` | OpenCV；另用 `migration` 和 `blob_analysis` 核对兼容与正式 Blob 图层 |

## 设备、核心与桌面专项

| CMake 目标 | 可执行文件所在目录与参数 | 验证范围 |
| --- | --- | --- |
| `visionpro_camera_route_tests` | `tests/app`，无参数 | 模拟相机优先分派、全忙、重连 |
| `visionpro_camera_stream_tests` | `tests/app`，无参数或 `migration`、`route-preflight` | 采集生命周期、旧相机配置、受理前撤防 |
| `visionpro_camera_tests` | `tests/infrastructure`，传 `lease` 或 `workflow` | 模拟相机借用、重连、预览、基础设置、取消后重新布防、两次采集共用一个连接 |
| `visionpro_cli_camera_tests` | `tests/app`，传 `visionpro_cli.exe` 路径 | 相机和触发的独立 CLI 对照 |
| `visionpro_plc_protocol_tests`、`visionpro_plc_poll_tests` | `tests/infrastructure`，无参数 | 固定字节向量、本机 TCP/UDP、模拟串口时序及轮询 |
| `visionpro_communication_automation_tests` | `tests/infrastructure`，分别执行 `tcp`、`rules`、`plc`、`disable` | 规则观察、动作、回复、停用及重连，回环对端自分配端口 |
| `visionpro_communication_output_tests`、`visionpro_workflow_signal_lifecycle_tests`、`visionpro_camera_signal_lifecycle_tests` | `tests/infrastructure`，无参数 | 通知、心跳、忙闲及模拟相机状态 |
| `visionpro_solution_roundtrip_tests`、`visionpro_communication_package_tests` | `tests/infrastructure`，无参数 | 方案往返、通信配置包及重绑定 |
| `visionpro_tool_registry_tests` | `tests/core`，无参数 | 工具注册的通用契约 |
| `visionpro_concurrency_tests` | `tests/workflow`，如 `parallel_dispatch`、`bounded_admission`、`queued_file_snapshots` | 调度、在途限制和排队快照 |
| `visionpro_send_composition_tests` | `tests/ui`，无参数 | 文本、原始字节、重复字段和 PLC 浮点字节序的预览与保存 |
| `visionpro_device_editor_tests`、`visionpro_device_runtime_tests` | `tests/ui`，无参数或 Qt 测试函数名 | Qt Test；设备编辑、保存重开、终端回环和相机。部分运行用例需 Python 3。可单独运行 `saves_and_discards_managed_device_intent`。 |
| `visionpro_module_config_tests`、`visionpro_roi_editor_tests` | `tests/ui`，无参数 | Qt Test。前者需 OpenCV，覆盖 8 个正式节点、通用表单、运行参数重置和 ROI 提交。后者验证绘制手势、屏蔽区、局部撤销和取消。 |
| `visionpro_node_ui_tests`、`visionpro_canvas_tests` | `tests/ui`，无参数 | Qt Test；节点 UI 另需 OpenCV，画布 Demo 来自测试夹具。[历史 T01–T14 场景](../docs/history/ui-workbench-scenarios.md) |

```powershell
cmake --build $buildDir --target visionpro_device_editor_tests visionpro_device_runtime_tests visionpro_communication_automation_tests
if ($LASTEXITCODE -ne 0) { throw '设备专项构建失败' }
$env:QT_QPA_PLATFORM = 'offscreen'
foreach ($test in 'visionpro_device_editor_tests', 'visionpro_device_runtime_tests') {
    & "$buildDir/tests/ui/$test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Qt 专项失败 $test" }
}
foreach ($group in 'tcp', 'rules', 'plc', 'disable') {
    & "$buildDir/tests/infrastructure/visionpro_communication_automation_tests.exe" $group
    if ($LASTEXITCODE -ne 0) { throw "通信事件专项失败 $group" }
}
```

## Python 集成

`$cli` 指向 `$buildDir/source/app/visionpro_cli.exe`。视觉样例使用带 OpenCV 的构建。

| 脚本（`tests/app/`） | 参数顺序 | 用途 |
| --- | --- | --- |
| `blob_analysis_tests.py`、`condition_detection_tests.py`、`formatting_tests.py`、`integer_branch_tests.py`、`send_data_tests.py` | `$cli`、对应 `samples/<节点目录>` | 运行临时样例，核对输出 |
| `image_output_cli_tests.py` | `local`、`package` 或 `ftp`，随后为 `$cli`、`samples/blob-analysis` | 项目图像、归档与本机 FTP |
| `tcp_delimited_cli.py` | `$cli`、`visionpro_device_migration_fixture.exe` | 从正式样例提取 TCP 端点，临时由 LF 改为 CRLF，保存重开后逐字节核对回复 |
| `communication_switch_cli.py` | `$cli`、`samples/s6-communication/solution.json` | 在临时副本中仅启用旧方案的动态端口 TCP 回环，验证两次回复以及先失败、后成功的相对路径切换 |
| `device_migration_loopback.py` | `$cli`、`visionpro_device_migration_fixture.exe`、`tests/app/fixtures/legacy-plc.json` | 旧 PLC 改绑、保存和未知节点诊断；对迁移、无效目标和退役节点拒绝均断言零连接、零请求，见 [RUN-001](../docs/status.md#run-001) |

```powershell
cmake --build $buildDir --target visionpro_cli visionpro_device_migration_fixture visionpro_image_archive_tests
if ($LASTEXITCODE -ne 0) { throw 'CLI 或测试夹具构建失败' }
$cli = "$buildDir/source/app/visionpro_cli.exe"
$migrator = "$buildDir/tests/app/visionpro_device_migration_fixture.exe"
python -B tests/app/tcp_delimited_cli.py $cli $migrator
python -B tests/app/communication_switch_cli.py $cli samples/s6-communication/solution.json
python -B tests/app/device_migration_loopback.py $cli $migrator tests/app/fixtures/legacy-plc.json
python -B tests/infrastructure/image_ftp_test.py "$buildDir/tests/infrastructure/visionpro_image_archive_tests.exe"
```

早期阶段的 CTest、样例及验证记录使用[历史索引](../docs/history/README.md)中的冻结版本。
