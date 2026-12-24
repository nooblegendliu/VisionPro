# 测试指南

在仓库根目录运行。`$buildDir` 填写[已配置的 Ninja 构建目录](../docs/development.md)。桌面与视觉专项需设置 Qt、OpenCV Release DLL 路径。Qt 用例可用 `QT_QPA_PLATFORM=offscreen`。以下设备测试使用模拟器、固定向量和本机回环。

## 分区配色回归

`visionpro_node_ui_tests` 在隔离目录中模拟旧版深色偏好，检查主工作台、日志、浮动诊断和属性表单。`visionpro_device_editor_tests` 检查通信弹窗、收发页签、心跳表头与响应配置的实际绘制。`visionpro_debug_configuration_tests` 和 `visionpro_runtime_view_tests` 检查图像视口、参数区、预览、禁用按钮和 OK／NG 状态的文字对比。

在 Windows 上复核[流程栏和通信响应的离屏渲染](../docs/acceptance/formatting.md#offscreen)时，分别在未设置 `QT_QPA_FONTDIR` 和将其设为系统字体目录（如 `C:/Windows/Fonts`）的 PowerShell 会话中运行 `./tests/run_regression.ps1 -BuildDir out/build/desktop-release -Group ui`。两次都应检查路由文字是否完整、禁用输入框是否可读。

发布前另从[安装目录](../docs/development.md#桌面版安装验证)启动 `visionpro_gui.exe`，不设置离屏平台或替换系统字体。检查「系统」菜单没有主题切换，进入「通信管理 → 设备管理 → ＋」确认“通信协议”“通信参数”“接收结束符”和“取消”完整可见。用停用的测试设备查看其他四个栏目，再检查相机管理、综合配置和模块属性。保留桌面实拍与离屏截图的来源标记。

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
| `ui` | 发送格式与图像预览、流程画布、运行生命周期、设备编辑及运行、ROI 手势、模块配置、节点工作台、流程设置、综合配置、运行界面及 Windows 通信切换回环 |
| `stress` | 重复设备安装和发布、连接释放、回调重入及异常、并发准入、分支汇合、相机租约、路由和 CLI 的方案、监听与触发预检。默认 20 轮。 |
| `hardware` | 仅显式选择时在 MVS 构建运行设备枚举，需具备现场条件。 |
| `all` | 默认选择，按清单运行当前配置的全部离线测试，重叠用例只跑一次。压力重复与实机枚举单独运行。 |

[测试清单](regression_suites.csv)登记测试程序、所需能力和参数模式。新增测试目标时同步更新。脚本先将清单与当前 `build.ninja` 的测试可执行目标核对，单列迁移夹具。`-ListOnly` 只检查和列出用例，不构建或运行。`-ReportPath` 将程序清单、排除原因、各次退出码和 Qt 跳过数写入 JSON，父目录需已存在。

验证[图像来源与对齐](../docs/design/node-common-contract.md#image-geometry)时，`core` 检查来源身份、描述符与结果发布，`vision` 检查 OpenCV 转换和正式节点，`ui` 中的 [visual_tests.cpp](ui/visual_tests.cpp) 覆盖 RGB 主图叠加、继承 ROI、独立图像和帧号冲突。`traces_declared_filter_ports` 使用仅在测试中注册的 `pixels → negative` 节点检查新增端口的追溯与缺少声明时的诊断。

`visionpro_node_ui_tests automatic_visual_configuration_and_history` 使用 BGR 图像、反相节点和仅输出计数的临时双输入节点，验证参数订阅及属性窗口、工作台、流程设置和综合配置的选图行为。交换绑定顺序后仍须显示指定的第二路，未指定参考图时须等待手选。用两轮不同的像素值检查刷新和历史回看，另检查同名端口共用流程输入、手选图层限制和执行尝试不匹配。

同一用例还用临时视觉节点验证 `Optional<Image>` 的精确绑定与 `WrapOptional`，覆盖混合输入、唯一可选输入、显式参考图、可选输出缩略图和有图、空值、历史回看的切换。`visionpro_module_config_tests optional_image_preview_ports` 检查可选输入的预览入口、格式提示、分组和 ROI 辅助掩膜排除规则。

`automatic_geometry_layers` 用测试专用的单圆来源和几何检测节点，验证五类默认图层、撤销重做、布局重开、下游叠加、同名裁剪掩膜错位拒绝与独立查看，以及双画面的异帧拒绝。`geometry_value_summaries` 核对几何量、坐标系和掩膜规则。

`visionpro_image_output_tests` 默认入口用临时圆检测节点验证同源、异源、静态标记、错位掩膜、同名裁剪窗口的偏移和尺寸差异，并覆盖漏声明参考图的同帧与异帧输入。`blob_analysis` 入口用正式 Blob 核对同源异帧、列表字段选择、同帧彩色与灰度派生图、根坐标平移和实际 PNG 像素。拒绝用例同时检查诊断和零写入。

`visionpro_tool_execution_tests` 检查继承排除项的诊断路径、缺少参考图及显式变换的帧限制。`visionpro_roi_runtime_tests` 用临时视觉节点在同源宽窄视图间验证显式变换和屏蔽像素，另测异源或缺少声明时拒绝继承。`visionpro_node_ui_tests upstream_display_uses_selected_invocation` 将首个 Blob 的旋转框实际绑定为第二个 Blob 的 ROI，检查同帧掩膜像素、历史预览、帧号冲突、异源及同名裁剪偏移。

`visionpro_module_config_tests shared_mask_after_roi_reset` 在正式 Blob 的 `mask` 和临时视觉节点的 `stencil` 槽上验证重置、修改与撤销，使用 2×2 PNG 对照方案重开后的预览、执行掩膜和资源记录。`preview_uses_active_roi_defaults` 对照默认屏蔽与平移叠加、显式清空及订阅缺值。`visionpro_threshold_tests` 覆盖自定义槽、动态屏蔽切换及图像 ROI 的缺省值、显式 `None`、必填约束和非法来源数量。

`visionpro_module_config_tests` 中的 `reset_respects_current_and_restored_modes`、`reset_checks_only_newly_required_parameters` 和 `reset_dormant_algorithm_without_run_page` 检查模式切换前后的参数角色、必填项、隐藏选项和撤销重做。恢复后缺少新增必填值时检查草稿与撤销栈均保持原状。

`visionpro_module_config_tests automatic_region_respects_value_constraints` 在画布添加只接受指定矩形的临时分割节点，检查待配置状态、合法区域、显式默认值和已有绑定。`visionpro_tool_registry_tests tool_registry` 检查常开图像 ROI 的参数类型与绑定策略。`visionpro_threshold_tests` 中的 `image_roi_by_descriptor` 检查按模式特化后的绑定编辑、方案校验、快照与执行配置，并以实际掩膜像素验证保存重开后的屏蔽效果。

第 10 章专项用 `-Group ui` 运行。启用 OpenCV 和 Qt Test 后，`visionpro_debug_configuration_tests` 检查独立窗口、分组切换、连续筛选、数值调节、参数撤销与保存、结果页折叠、双画面和十字线。将 `VISIONPRO_CAPTURE_DIR` 指向已存在的目录，可留存图像源、当前结果、历史结果、模块结果、帮助、双画面及弹窗的实际控件截图。离屏环境缺少中文字体时，可将 `VISIONPRO_CAPTURE_FONT` 设为已安装的中文字体文件路径。

其中 `continuous_blob_history_groups_each_call` 从主窗口连续执行五张图，检查每次执行只占一行、每轮统计和各目标明细，以及无方向、零目标、输出截断和回看后恢复跟随。截图包括常规宽度的 `continuous-compact.png`、展开完整列的 `continuous-table.png`、`continuous-history.png` 和 `continuous-workbench.png`。`visionpro_runtime_view_tests` 覆盖入口、只读预览与真实试运行、连续任务交接、旧布局修复，以及同轮执行成功而检测 NG 的情况。Windows 下的 `visionpro_switch_settings_tests` 用本机 TCP 回环验证目标校验、切换及接续，使用临时方案和独立设置。

复查运行屏和报告时，运行 `visionpro_runtime_view_tests` 中的 `product_requires_a_matching_solution_round`、`incomplete_template_is_a_draft_until_sources_are_resolved`，分别核对本轮整件判定来源和未绑定布局的运行限制。队列详情跟随选中项、刷新移位和淘汰由 `visionpro_device_runtime_tests` 中的 `tracks_queue_message_across_eviction` 覆盖。

运行和调试收尾用例随 `ui` 分组执行。`current_flows_survive_history_eviction` 核对两条入口流程、历史容量 1 和 0 以及下一轮跳过的结果。`continuous_republishes_only_at_round_boundary` 与 `continuous_stops_before_incompatible_publication` 分别检查调参生效时机和结构变更停机。`visionpro_switch_settings_tests` 覆盖预检中停止、同方案重复命令、目标监听冲突及断开重试。

### 工位综合验收

[三件托盘检测工位](../samples/inspection-station/README.md)的 CLI 测试覆盖六种工况、四种异常和[模拟 PLC](app/inspection_station_plc.py) 的 FC16 写入。桌面 `ui` 分组另用 `visionpro_runtime_view_tests` 验证操作屏和在途控制。构建该目标时会同时构建 `visionpro_cli`。

| Qt 用例 | 核对内容 |
| --- | --- |
| `inspection_station_import_and_continuous` | 从设计器导入正式布局、只读预览、保存至临时设置并重开。用 Tab 和空格启动连续运行，核对自动停止、六条实际报文及两张 OK、四张 NG 图片 |
| `inspection_station_matches_cli` | 按六个起始索引分别启动真实 CLI 和桌面单次检测。核对五个公开输出、屏幕读数、TCP 实收及解码为 RGB888 的 640 × 480 标注图。首张成功后还会注入坏图，核对旧图和整件判定清除 |
| `inspection_station_history` | 连续检测中退出运行模式，第三轮在工作台操作历史后重新进入。按容量 6、1、0 核对锁定、淘汰、跟随最新、调用身份和图像像素。每例只允许 6 条 TCP 消息和 6 张 PNG |
| `inspection_station_batches` | 同一会话连续启动 20 批。按 `cases.json` 逐件检查五个公开值、发送计数和实收字节，逐批核对存图回执、实际 PNG 集合与标注像素。每档应有 120 个不同运行、120 条消息和 120 张图 |
| `inspection_station_stops_on_failure` | P0001 成功后分别损坏或移除 P0002、阻塞 NG 目录、复位已连接的 TCP 对端，核对诊断、当前显示和历史隔离、存图、实收和停止状态 |
| `inspection_station_plc` | 暂扣 FC16 确认，重复 20 次「本轮后停止」。另测在途取消、丢应答、地址回显错误和明确拒绝。核对操作标识、尝试号、回执、公开结果和归档，检查原连接与故障重连上的额外字节 |

在仓库根目录使用已构建的 Windows 桌面 Release 执行。下面的命令在 100% 下覆盖全部工位用例，在 125% 和 150% 下复查操作屏、历史和 20 批检测。每个进程使用独立的临时目录与回环端口。需要留图时，在循环内将 `VISIONPRO_CAPTURE_DIR` 设为各档独立的已有目录。离屏中文字体按上文配置。

```powershell
$build = 'out/build/desktop-release'
$env:PATH = ((Get-Content "$build/tests/app/runtime-Release.txt") -join ';') + ';' + $env:PATH
python -B tests/app/inspection_station_tests.py "$build/source/app/visionpro_cli.exe" samples/inspection-station
if ($LASTEXITCODE) { throw 'Station CLI failed' }
$previousScale = $env:QT_SCALE_FACTOR
try {
    foreach ($scale in '1','1.25','1.5') {
        $env:QT_SCALE_FACTOR = $scale
        $checks = @('inspection_station_import_and_continuous', 'inspection_station_matches_cli',
                    'inspection_station_history', 'inspection_station_batches')
        if ($scale -eq '1') { $checks += 'inspection_station_stops_on_failure','inspection_station_plc' }
        $log = "out/inspection-station-$scale.log"
        & "$build/tests/ui/visionpro_runtime_view_tests.exe" -platform offscreen @checks -o "$log,txt"
        if ($LASTEXITCODE) { throw "Station tests failed. See $log" }
        Get-Content $log | Select-String 'batch 20 |Totals:'
    }
} finally {
    $env:QT_SCALE_FACTOR = $previousScale
}
```

### 其他专项与回归报告

额外的长时间检查在已配置桌面运行依赖的 PowerShell 中执行。`continuous_history_is_bounded` 默认跑 6 轮，可用环境变量指定 6 到 5000 轮。使用临时目录中的 Blob 样例，关闭存图，核对快照、轮序、历史上限和清空结果。`--timeout` 关闭回环监听端口，实测 30 秒等待期。

```powershell
$buildDir = 'out/build/desktop-release'
$env:QT_QPA_PLATFORM = 'offscreen'
$env:VISIONPRO_SERIES_ROUNDS = '500'
& "$buildDir/tests/ui/visionpro_runtime_view_tests.exe" continuous_history_is_bounded
Remove-Item Env:VISIONPRO_SERIES_ROUNDS
& "$buildDir/tests/ui/visionpro_switch_settings_tests.exe" --timeout
```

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
| 条件分支 | `visionpro_condition_branch_tests` | 基础 |
| 条件检测 | `visionpro_condition_detection_tests` | 基础 |
| 分支 | `visionpro_integer_branch_tests` | 基础 |
| [格式化 v2](../docs/design/formatting-node.md) | `visionpro_formatting_tests` | 基础。核对格式串、逐行结束符、成组下标与数组等长校验、分支执行和输出字节 |
| 发送数据 | `visionpro_send_data_tests` | 基础；本机通信对端、队列与变量 |
| 二值化 | `visionpro_threshold_tests` | OpenCV。默认用例含临时分割节点的图像 ROI 绑定、保存重开和掩膜像素核对。`geometry` 核对坐标与区域 |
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
| `visionpro_formatting_editor_tests` | `tests/ui`，无参数 | Qt Test、OpenCV。工具栏、编辑快捷键、文本和订阅、数组配对预览、失配定位与撤销 |
| `visionpro_formatting_display_tests` | `tests/ui`，无参数 | Qt Test、OpenCV。颜色、内容与位置订阅、显示配置保存重开、所选调用的图像叠加与原文保留 |
| `visionpro_device_editor_tests`、`visionpro_device_runtime_tests` | `tests/ui`，无参数或 Qt 测试函数名 | Qt Test；设备编辑、保存重开、终端回环和相机。部分运行用例需 Python 3。可单独运行 `saves_and_discards_managed_device_intent`。 |
| `visionpro_module_config_tests`、`visionpro_roi_editor_tests` | `tests/ui`，无参数 | Qt Test。前者需 OpenCV，覆盖 9 个正式节点，并以临时视觉工具验证自动页面、输入格式、预览切换、同名字段、批量重置、撤销及 ROI 模式切换。后者验证绘制手势、屏蔽区、局部撤销和取消。 |
| `visionpro_node_ui_tests`、`visionpro_canvas_tests` | `tests/ui`，无参数 | Qt Test；节点 UI 另需 OpenCV，画布 Demo 来自测试夹具。[历史 T01–T14 场景](../docs/history/ui-workbench-scenarios.md) |

将 `VISIONPRO_COMM_SCREENSHOTS` 设为可写目录后，运行 `visionpro_node_ui_tests`、`visionpro_device_editor_tests` 和 `visionpro_device_runtime_tests` 可留存工作台、全局触发、通信各栏目、协议表单和本机回环试发截图。未设置时不写截图。设备页可核对启用时的锁定状态、结束符展开和收发切换。事件页分别覆盖文本解析、比对、字节匹配、PLC 和发送组装。心跳和响应页验证行内编辑、切页校验和状态预览。

将 `VISIONPRO_WORKSPACE_SCREENSHOTS` 设为可写目录后，运行 `visionpro_node_ui_tests` 中的 `blob_analysis_workspace_layout` 和 `condition_detection_history_and_overlay` 可留存工具箱、流程节点、执行状态和图像叠加截图。可配合 `QT_SCALE_FACTOR=1.25` 检查高分屏显示。

普通分支使用 `visionpro_integer_branch_tests` 和 `visionpro_solution_save_tests branch-subgraph` 验证选路与迁移。画布用例 `wires_integer_branch_by_target`、`keeps_exported_integer_routes` 覆盖判重、断线、撤销、复制和公开出口。节点界面用例 `edits_integer_branch_routes`、`replays_integer_branch_choices_by_run` 检查试跑、提交与历史回看。设置 `VISIONPRO_CONDITION_SCREENSHOTS` 可留存两种模式的参数窗截图。

条件分支的画布测试为 `wires_condition_branch_by_target`。节点界面测试 `edits_condition_branch_rules`、`condition_branch_history` 覆盖编辑与历史回看。命令行运行 `python -B tests/app/condition_branch_tests.py $cli samples/condition-branch` 验证生产样例、保存重载、重新编号和断线诊断。

将 `VISIONPRO_FORMAT_SCREENSHOTS` 设为可写目录，运行 `visionpro_formatting_editor_tests` 可留存不同宽度的编辑区、文本与订阅弹窗、数组配对和长度不一致提示。匹配点 X、Y 来自测试夹具。运行 `python -B tests/app/formatting_tests.py $cli samples/formatting` 可核对[正式样例](../samples/formatting/solution.json)中的 Blob 面积和状态配对。

将 `VISIONPRO_CONDITION_SCREENSHOTS` 设为可写目录后，`condition_detection_history_and_overlay` 留存条件检测的范围和条件订阅弹窗、结果显示、内容与位置字段下拉列表，以及运行结果。`debugs_dynamic_condition_inputs` 留存默认及 508 宽的参数窗。`edits_and_subscribes_condition_rows` 验证数组下标、取消修改及恢复手填值。Windows 下用 `QT_QPA_PLATFORM=windows` 复核系统字体和控件外观。

`migrates_legacy_toolbar_rows` 用临时设置重建旧版双行停靠布局，检查无参启动时的快捷按钮可见区域、通信管理入口、流程栏下方空白和折叠后重启。窗口升级应同时验证旧版和全新设置，仅检查 `isVisible()` 无法发现被父控件裁掉的按钮。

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
| `blob_analysis_tests.py`、`condition_detection_tests.py` | `$cli`、对应 `samples/<节点目录>` | 运行临时样例，核对输出 |
| [`formatting_tests.py`](app/formatting_tests.py) | `$cli`、`samples/formatting` | 双行 CRLF、数组配对与动态下标、独立分支、长度不等或缺值时整条失败、保存重开及旧版拒载后原文件不变 |
| [`integer_branch_tests.py`](app/integer_branch_tests.py)、[`condition_branch_tests.py`](app/condition_branch_tests.py) | `$cli`、分别配 `samples/integer-branch` 和 `samples/condition-branch` | 核对选路、各路独立文本和保存重开 |
| [`send_data_tests.py`](app/send_data_tests.py) | `$cli`、[`samples/send-data`](../samples/send-data/README.md) | 本机 TCP 逐字节核对工件号 000123 和 000124，另查队列、变量和末轮无效输入未误发 |
| [`inspection_station_tests.py`](app/inspection_station_tests.py) | `$cli`、[`samples/inspection-station`](../samples/inspection-station/README.md) | OpenCV 构建的 `vision`、`runtime`、`communication` 和 `all` 分组。保存重开后比对逐件执行和连续回放的测量、判定、标注图及 TCP 字节。另测坏图、缺图、存图失败、对端不可用和 FC16 正常确认、丢应答、地址或数量回显错误、异常响应 |
| `image_output_cli_tests.py` | `local`、`package` 或 `ftp`，随后为 `$cli`、`samples/blob-analysis` | 项目图像、归档与本机 FTP |
| `tcp_delimited_cli.py` | `$cli`、`visionpro_device_migration_fixture.exe` | 从正式样例提取 TCP 端点，临时由 LF 改为 CRLF，保存重开后逐字节核对回复 |
| `communication_switch_cli.py` | `$cli`、`samples/s6-communication/solution.json`、可选的 `$migrator` | 临时 TCP 回环验证三次回复、无效路径及离线草稿被拒后成功切换。提供夹具时额外验证同 ID 和不同 ID 的目标提交后旧设备释放失败 |
| `device_migration_loopback.py` | `$cli`、`visionpro_device_migration_fixture.exe`、`tests/app/fixtures/legacy-plc.json` | 旧 PLC 改绑、保存和未知节点诊断；对迁移、无效目标和退役节点拒绝均断言零连接、零请求，见 [RUN-001](../docs/status.md#run-001) |

```powershell
cmake --build $buildDir --target visionpro_cli visionpro_device_migration_fixture visionpro_image_archive_tests
if ($LASTEXITCODE -ne 0) { throw 'CLI 或测试夹具构建失败' }
$cli = "$buildDir/source/app/visionpro_cli.exe"
$migrator = "$buildDir/tests/app/visionpro_device_migration_fixture.exe"
python -B tests/app/tcp_delimited_cli.py $cli $migrator
python -B tests/app/communication_switch_cli.py $cli samples/s6-communication/solution.json $migrator
python -B tests/app/device_migration_loopback.py $cli $migrator tests/app/fixtures/legacy-plc.json
python -B tests/infrastructure/image_ftp_test.py "$buildDir/tests/infrastructure/visionpro_image_archive_tests.exe"
```

早期阶段的 CTest、样例及验证记录使用[历史索引](../docs/history/README.md)中的冻结版本。
