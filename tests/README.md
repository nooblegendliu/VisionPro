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
| `camera` | 未发布配置会话、模拟设备、采集流、相机路由、信号和 CLI 硬触发分派。MVS 构建另测离线帧转换。 |
| `storage` | 本地及打包归档、FTP 回环与恢复补传。启用 OpenCV 后增加 CLI 图像输出。 |
| `vision` | 图像源、判定、格式化与分支。启用 OpenCV 后增加算法、ROI、图像工具、样例执行和跳过缺图后的条目对应检查。 |
| `ui` | 发送格式与图像预览、流程画布、运行生命周期、设备编辑及运行、ROI 手势、模块配置、节点工作台、流程设置、综合配置、运行界面及 Windows 通信切换回环 |
| `stress` | 重复设备安装和发布、连接释放、回调重入及异常、并发准入、分支汇合、相机租约、路由和 CLI 的方案、监听与触发预检。默认 20 轮。 |
| `hardware` | MVS 构建显式执行定位与预留离线校验、SDK 枚举和不存在的序列号校验。枚举允许零设备。 |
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

图像源按[六阶段验收表](../docs/design/image-source-acceptance.md)复核。无窗口运行 `visionpro_image_source_tests`、`visionpro_image_entry_tests` 以及 `visionpro_camera_route_tests`、`visionpro_camera_stream_tests`。桌面运行 `visionpro_module_config_tests image_source_window`、`visionpro_node_ui_tests` 和 `visionpro_device_runtime_tests`。使用 Qt 离屏截图时，把 `QT_QPA_FONTDIR` 和 `VISIONPRO_CAPTURE_FONT` 指向系统字体目录和中文字体文件，`VISIONPRO_SOURCE_CAPTURE_DIR` 指向已有输出目录，`VISIONPRO_CAPTURE_IMAGES` 指向至少 4 张 PNG 的目录，`VISIONPRO_IMAGE_SOURCE_WORKBENCH_SCREENSHOT` 指向结果区 PNG。使用 `QT_SCALE_FACTOR=1.5` 另存高缩放图。采集与触发真机验证单独记录。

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

### 正式入口与交付核验（阶段 7）

在 `desktop-mvs-release` 和 `desktop-release` 分别执行 `tests/run_regression.ps1` 的 `camera` 组、方案往返、图像源和通信输出测试。按下列用例名选择 Qt 测试，使用上文的运行库路径和 `-platform offscreen`。涉及首帧序号的保存重开用例分别用新进程运行。

- **7A** 在 `visionpro_device_runtime_tests` 运行 `camera_configuration_entry_points camera_reference_removal camera_feature_favorites camera_card_management camera_card_forms camera_card_serial`。对照 VM 4.4.3 Lite 图 5-1～5-3、5-8、10-13、10-16、13-3，检查四处入口、设备编号、长名称、两个页签顺序、分组编辑与切页不重发命令、三类卡单页及确认。将 `VISIONPRO_STAGE7_SCREENSHOT` 设为 PNG 路径可输出常用页下半部、触发页和分组窗口。分别在 1280×720 的 100% 和 1920×1080 的 150% 下核对。
- **7B** 在同一目标分别运行 `configures_and_acquires_saved_camera`、`receives_saved_camera_after_reconnect`、`multicast_listener_keeps_preview_read_only`、`binds_camera_trigger_and_frame_as_one_edit` 和 `camera_tuning_and_user_set`。从正式入口修改参数、保存再打开，按各自采集会话核对桌面及 CLI 的新帧、来源和像素。检查掉线后的首个新脉冲、监听角色只读取流和旧绑定一次撤销。
- 在 `visionpro_device_editor_tests` 运行 `camera_order_follows_solution_and_legacy_references previews_and_applies_only_equivalent_camera_settings software_timeout_clears_current_result browses_resource_definitions_and_edits_an_endpoint saves_and_discards_managed_device_intent configures_notifications_and_heartbeats_without_sending opens_communication_management_at_the_bound_device edits_plc_addresses_and_rebinds_by_id`。在 `visionpro_run_lifecycle_tests` 运行阶段 4 列出的两项，在 `visionpro_runtime_view_tests` 运行 `designer_preview_and_saved_controls`。核对旧方案顺序兼容、忙时跳过、流程开关、非相机触发和通知编号。检查菜单、快捷键和命令注册，确认无排序、布防列表与定位、单独布撤防、组播高级设置或试拍入口。用 `visionpro_node_ui_tests toolbox_search_add_and_compact_view workflow_and_clipboard_share_history` 核对搜索和流程管理。
- **7C** 按 [HW-006](../docs/plans/device-management-follow-up.md#hw-006-第七阶段真实工作流) 单独记录实机、命令和帧证据。离屏截图、替身测试和空枚举均不计入真机通过。

### 采集卡表单与方案持久化（阶段 6）

在 `desktop-release`（关闭 MVS）和 `desktop-mvs-release` 分别按以下目标验证。所有用例均不需要接入采集卡或串口。

- `visionpro_solution_roundtrip_tests` 和 `visionpro_solution_save_tests failures` 验证方案版本 1、2、旧设备编号迁移、同类多条、未知内容保护、非法配置和注入保存失败后重开。
- `visionpro_copy_tests copy_solution` 和 `visionpro_solution_file_tests publication` 检查独立复制与另存的标识、混排位置、中文空格路径、外部引用、命名根、同名文件及文件移走后的流程执行。
- `visionpro_cli_camera_tests <visionpro_cli.exe 的绝对路径>` 会保存并重载仅含卡配置的无硬件方案，调用实际 CLI 执行图像流程。另用已有模拟全局相机比较卡增删前后的资源、触发、连接代次、计数和帧号。
- Qt 离屏运行 `visionpro_device_runtime_tests camera_card_forms camera_card_serial camera_card_management`。检查选文件、取消与错误后缀、面阵和线阵选择器、未填值与零增益、模式切换、串口禁用、图像源引用保留、同类多条独立编辑、重命名、删除、关闭、撤销重做、设备计数和移走 .dcf 后从磁盘重载到管理窗口的控件状态。设置 `VISIONPRO_CARDS_SCREENSHOT` 为 PNG 路径可按页面分别输出截图。

### 相机设备控制和特殊成像（阶段 5）

- 桌面 MVS 和无 SDK 构建分别运行 `./tests/run_regression.ps1 -BuildDir out/build/desktop-mvs-release -Group camera -Parallel 4` 与同命令的 `out/build/desktop-release` 版本。`visionpro_camera_tests setup` 检查选线、占用、只读、反相、电平发令次数、结果未知、掉线和光源权限。仅 MVS 构建运行 `visionpro_mvs_frame_tests` 核对时间单位和已知图案的离线拆分。
- 分别运行 `visionpro_solution_roundtrip_tests` 和 `visionpro_image_source_tests`，验证多线路、旧配置与非法值，及同帧独立通道、缺路、尺寸错误与 Mono8 互斥。
- Qt 离屏运行 `visionpro_device_runtime_tests camera_device_controls`，检查类别联动、触发源列表、OFF 禁发、重复点击保护、切线、换机、光源时序和拆图保存重开。设置 `VISIONPRO_CONTROLS_SCREENSHOT` 可保存设备控制区截图。实际脉冲、光源和光路顺序按 [HW-004](../docs/plans/device-management-follow-up.md#hw-004-第五阶段设备控制与分时频闪) 验收。

### 采集与触发（阶段 4）

- 在桌面构建运行 `./tests/run_regression.ps1 -BuildDir out/build/desktop-mvs-release -Group camera -Parallel 4`。另跑 `visionpro_image_source_tests` 核对成功、软触发超时 NG、恢复新帧以及错误区分。MVS 格式测试使用内存图案，不能代替相机实拍。
- `visionpro_device_runtime_tests` 分别运行 `configures_and_acquires_saved_camera`、`receives_saved_camera_after_reconnect`、`camera_trigger_settings`，检查软触发单次、硬触发重连首帧、来源和延迟回读及条件参数。设置 `VISIONPRO_TRIGGER_SCREENSHOT` 可保存触发页截图。
- `visionpro_device_editor_tests` 运行 `camera_order_follows_solution_and_legacy_references previews_and_applies_only_equivalent_camera_settings software_timeout_clears_current_result`，核对历史顺序兼容、预览与流程复用、超时清图及历史隔离。
- `visionpro_run_lifecycle_tests` 运行 `routes_one_camera_stream_across_busy_workflows trigger_busy_diagnostic_and_cancel_wait_for_cleanup`，核对同机单流、忙时跳过、重连期间流程开关和非相机触发。实机按 [HW-001～003](../docs/status.md) 单独记录。

### 未发布相机直连与释放

在已初始化 MSVC 的 PowerShell 中执行。第二条需要启用 MVS 并安装运行库。

```powershell
./tests/run_regression.ps1 -BuildDir out/build/desktop-mvs-release -Group camera
./tests/run_regression.ps1 -BuildDir out/build/desktop-mvs-release -Group hardware
```

- **1A、1B**　[setup](infrastructure/camera_tests.cpp) 用既有测试适配器核对一次打开和一次释放、正式借用不中断、取消 A 后选择 B、旧文档与旧连接拒绝访问。检查未发布时节点和流无权借用，无采集和通信输出。
- **1C**　初始化和关闭失败应保留资源 ID 与原因，关闭后可重新预留。[`--offline`](infrastructure/mvs_inventory_tests.cpp) 验证序列号、IP、GenTL 的占用冲突，重复提交无效 IP 和缺失 CTI 应得到原始错误。默认枚举另以不可能存在的序列号检查真实 SDK 的未找到路径。
- **1D**　确认后不运行，测试断线时自动恢复、关闭重连、超时、重试中断开或移除、文档停止和关闭。确认旧会话失效，新连接不启动采集。

实机验收时，显式指定现场设备。以下为独立的测试程序参数，不在分组中自动执行。

```powershell
$probe = 'out/build/desktop-mvs-release/tests/infrastructure/visionpro_mvs_inventory_tests.exe'
& $probe --setup-serial $serial
& $probe --setup-ip $localIp $cameraIp
& $probe --cti $absoluteCtiPath
& $probe --setup-cti $absoluteCtiPath $interfaceId $deviceId
```

逐路径核对铭牌序列号、型号及实读曝光，检查 SDK 打开和释放计数。指定的 CTI 须支持 `MV_CC_EnumInterfacesByGenTL`。测试使用当前参数，不加载或保存用户集。另需在现场验证实际竞争占用、同机多路径、拔线重连及原地址换机拒绝恢复。空枚举和离线计数均不能证明实机验收通过。

### 统一相机 ID、管理窗口、草稿与配置入口

| 检查范围 | 关键用例与预期 |
| --- | --- |
| 连接归属和复用 | `visionpro_camera_tests setup` 包含移交、批量确认失败、替换、失效借用和释放。`visionpro_camera_stream_tests` 检查同方案发布失败和过期清单不会释放已确认连接。桌面 `visionpro_device_runtime_tests camera_document_handoff` 分别先保存和先运行，确认仅预览取流、独立采集两种初态，经过另存、再次发布和连续运行，检查两个图像源分别得到新帧、一次打开、中途无关闭、切到独立副本时退出旧连接。 |
| 入口与一次编辑 | 同一 Qt 目标的 `camera_configuration_entry_points`、`camera_reference_removal`、`configures_and_acquires_saved_camera`、`binds_camera_trigger_and_frame_as_one_edit` 和 `tracks_queue_message_across_eviction`。核对四入口、绑定作用域、重名、三类采集卡单页、无效定位、删除改绑与放弃、撤销、结果视图隔离和预览。可将 `VISIONPRO_CAMERA_SCREENSHOT` 设为 PNG 文件路径，使用系统字体对照设备列表、页签、底栏。 |
| 编号与真实回环 | `visionpro_solution_roundtrip_tests`、`visionpro_solution_save_tests transfer` 和 `conflict` 检查迁移、冲突保护与编号稳定。通信输出、通信包、相机通知生命周期专项检查两个接收目标、改绑、旧队列和 PLC。桌面 `visionpro_device_editor_tests configures_notifications_and_heartbeats_without_sending` 检查预览。 |

离屏测试只通过原有模拟资源验证采集。另在关闭 MVS 的桌面构建运行相机入口用例。实机需分别从顶栏与图像源新建不同设备，检查立即连接与确认回填、撤销新增、跨网段和 GenTL、重复保存和运行期间 SDK 打开与关闭次数、用户集调用次数与参数保持。与阶段 1 一并保留实机记录。

### 实时调参与自定义参数

在启用和关闭 MVS 的构建中使用已有测试适配器。设备层执行 `visionpro_camera_tests setup`。桌面层向 `visionpro_device_runtime_tests` 传入下表中的用例名。设置 `VISIONPRO_TUNING_SCREENSHOT` 为 PNG 路径可检查已连接时的管理窗。

| 阶段 | 关键验证 |
| --- | --- |
| 3A | `setup` 内的 `live_features` 核对写入计数、拒写、模式与实值、采集中禁止改幅面、预览间隙改曝光、放弃和撤销。启用 MVS 时，`visionpro_mvs_frame_tests` 使用离线转换句柄，核对四种 Bayer8 排列与四档插值共 16 种组合的 BGR 通道。桌面 `camera_tuning_permissions` 检查增益联动、Gamma、Bayer 插值及输入后直接点「确定」。 |
| 3B | `setup` 检查连接、重连、重新加载、监听角色和失败边界。`camera_tuning_and_user_set` 检查修改加载策略不立即加载，显式保存失败不重试，再点一次仅执行一次。与 `camera_document_handoff` 一起核对保存、发布和运行。 |
| 3C | `camera_feature_favorites` 从目录收藏曝光和字符串属性，重复添加被拒。新增组、整组移动、取消删除不写设备，收藏编辑与专用字段同步。另存重开核对顺序和显式值，换机保留收藏并清空旧机设置。 |
| 3D | `camera_tuning_and_user_set` 检查结果区独立修改、单次撤销、共编时双向回读、× 放弃与一次确定。验证没有第二次写入或重复打开。 |
| 3E | `camera_tuning_isolation` 保留未完成的输入和焦点，写入后立即切换相机，核对迟到回读、拒写、历史结果和帮助页保持。再验证另一台相机的管理窗确认不会覆盖独立编辑。 |

实机验收保留前三阶段项目。第三阶段需逐机核对属性目录、读写权限、步长与量化、自动调节结束时间、行频及实际帧率、各像素格式图像与插值、预览调参和监听限制。用 SDK 调用记录核对加载策略开关、物理断线重连、显式保存失败和重试次数，并确认窗口放弃后相机维持现场值。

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

`visionpro_historical_compatibility_tests` 在临时目录复制 [历史夹具](fixtures/historical-samples)。S4 校验旧读图节点统一为仅保留路径、原件不变，以及阈值升级与退役节点诊断。S6 计算、通信、并发方案校验类型、标识、绑定、连线及循环配置。通信夹具只走离线读写，零连接检查由 `device_migration_loopback.py` 单独执行。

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
| `visionpro_camera_stream_tests` | `tests/app`，无参数或 `migration`、`route-preflight` | 采集生命周期、条件批次、旧相机配置、直接关联派生、流程启用代次 |
| `visionpro_camera_tests` | `tests/infrastructure`，传 `lease`、`workflow` 或 `setup` | 模拟相机借用、重连、预览、基础设置、停采与恢复、未发布直连与释放 |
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

将 `VISIONPRO_WORKSPACE_SCREENSHOTS` 设为可写目录后，运行 `visionpro_node_ui_tests` 中的 `toolbox_floating_grid`、`blob_analysis_workspace_layout` 和 `condition_detection_history_and_overlay` 可留存工具箱、流程节点、执行状态和图像叠加截图。可配合 `QT_SCALE_FACTOR=1.25` 检查高分屏显示。

工具箱回归使用 `toolbox_floating_grid` 检查三列布局、悬停、分类切换和收起，`drag_icon_onto_canvas` 检查拖动阈值、缩放后的落点、取消、无效投放和对齐后保留原入口，`remembers_and_resets_workspace_layout` 检查旧版固定布局兼容性。

右键交互专项在 `visionpro_canvas_tests` 运行 `right_click_hits_visible_content_once`、`right_click_does_not_wire_ports` 和 `rejects_invalid_clipboard_fragment`，覆盖鼠标按下、释放、原生上下文事件去重、临时线取消和无效剪贴内容。在 `visionpro_node_ui_tests` 运行 `canvas_menu_batch_commands`、`canvas_menu_placement_and_paste`、`canvas_menu_disconnect`、`canvas_menu_permissions`、`workflow_context_targets` 和 `workflow_removal_references`，检查菜单操作、撤销、引用与权限。设置 `VISIONPRO_CONTEXT_CAPTURE_DIR` 为已有可写目录可抓取工作台和弹出菜单，测试按全局位置合并各自的 Qt 窗口截图。离屏中文字体设置同上。

`canvas_status_follows_execution` 使用同一截图目录，按顺序记录初始状态、缩略图调试、取消选中、改选输出、正式运行、读图失败、改选后保留失败、点选历史、按 Esc 恢复最新和清空结果。用例在临时目录运行图像二值化样例，检查工具栏紧贴页签、图标颜色、统计文字、调试与正式轮次隔离及参数修改后的状态。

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

## 第二阶段右键回归

使用 `desktop-release` 和上文的 Qt 运行库路径。先运行第一阶段右键专项和 `canvas_status_follows_execution`。使用已有的空目录作为 `VISIONPRO_CONTEXT_CAPTURE_DIR`，避免覆盖历史验收截图。

| 阶段 | 目标与用例 | 重点 |
| --- | --- | --- |
| 2A | `visionpro_node_ui_tests queries_module_instances canvas_menu_placement_and_paste toolbox_floating_grid` | 同名实例、嵌套循环、跨流程定位、空结果、取消、旧结果失效和工具新增隔离 |
| 2B | `visionpro_node_ui_tests transfers_module_parameters canvas_menu_batch_commands canvas_menu_permissions` | 常量快照、剪贴板隔离、模式与权限、确认和撤销、属性页重置、跨流程及换方案 |
| 2B | `visionpro_module_config_tests transfer_blob_filters_atomically transfer_condition_manual_limits transfer_format_separators_only restore_run_page_preserves_roi_and_undo reset_respects_current_and_restored_modes reset_checks_only_newly_required_parameters reset_dormant_algorithm_without_run_page automatic_reset_preserves_region_and_judgement` | 组合校验、订阅保护、结构化参数和批量重置边界 |
| 2C | `visionpro_node_ui_tests context_packages_and_workflow_copy overview_blank_menu workflow_context_targets workflow_removal_references imports_reusable_subgraphs_as_undoable_edits workflow_and_clipboard_share_history` | 非当前流程、子控件命中、总览工具、嵌套组定位、回调过期、通用文件入口和硬触发隔离 |
| 2C | `visionpro_copy_tests` 分别运行 `copy_solution`、`copy_subgraph`、`copy_boundaries`，`visionpro_solution_save_tests` 分别运行 `subgraph`、`branch-subgraph` | 自有身份和共享引用、错包拒绝、资源发布与回滚 |
| 2D | `visionpro_node_ui_tests image_source_thumbnail_menu image_source_latest_preview image_source_preview_preserves_manual_and_history displays_binarized_image_and_roi_mask_separately reopens_feature_roi_and_display_configuration` | 使用 URL 处理器记录同名文件和托管文件的实际目录，验证预览与历史不变、底图菜单和必填 ROI 撤销 |
| 2D | `visionpro_image_view_tests`、`visionpro_roi_editor_tests` | 图像坐标、主检测区确认和取消、多个屏蔽区、无合法回退、继承及绘制中保护 |
| 2E | `visionpro_node_ui_tests source_dynamic_result_fields canvas_status_follows_execution condition_detection_history_and_overlay image_source_workbench` | 字段命中和刷新、焦点复制、输入框原生菜单、历史锁定与两种清空范围 |
| 2E | `visionpro_formatting_editor_tests context_row_delete_and_clear context_fragment_and_ending context_rejects_changed_target` | 删除行和清空行、结束符、片段及过期操作 |
| 2E | `visionpro_device_runtime_tests camera_configuration_entry_points camera_reference_removal camera_feature_favorites camera_card_management camera_menu_production_guard`、`visionpro_device_editor_tests communication_row_menus` | 模拟相机、生产占用和引用改绑、收藏去重、通信设备与收发事件命中及取消 |

复核第二阶段菜单截图时，使用 1920 × 1080 的 Qt 离屏桌面避免弹窗被默认离屏桌面边缘挤到工作台左侧。以下命令在仓库根目录执行，使用前文设置的 Release 运行库路径。常规回归仍可直接使用 `offscreen`。

```powershell
$shots = New-Item -ItemType Directory -Path (Join-Path $buildDir ('phase2-' + (Get-Date -Format 'yyyyMMdd-HHmmss')))
$env:VISIONPRO_CONTEXT_CAPTURE_DIR = $shots.FullName
$env:QT_SCALE_FACTOR = '1'
$config = Join-Path $shots.FullName 'screen.json'
Set-Content -LiteralPath $config -Encoding utf8NoBOM -Value '{"screens":[{"name":"VisionPro","x":0,"y":0,"width":1920,"height":1080,"logicalDpi":96,"logicalBaseDpi":96,"dpr":1}]}'
$env:QT_QPA_PLATFORM = "offscreen:configfile=$config"
& "$buildDir/tests/ui/visionpro_node_ui_tests.exe" canvas_menu_placement_and_paste queries_module_instances transfers_module_parameters workflow_context_targets context_packages_and_workflow_copy overview_blank_menu image_source_thumbnail_menu source_dynamic_result_fields canvas_status_follows_execution
if ($LASTEXITCODE) { throw '工作台截图测试失败' }
& "$buildDir/tests/ui/visionpro_roi_editor_tests.exe" deletes_hit_geometry_in_draft
if ($LASTEXITCODE) { throw 'ROI 截图测试失败' }
& "$buildDir/tests/ui/visionpro_formatting_editor_tests.exe" context_row_delete_and_clear
if ($LASTEXITCODE) { throw '格式化截图测试失败' }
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

## 第三阶段流程运行策略回归

按 [开发环境](../docs/development.md) 初始化 MSVC 与 Qt。在仓库根目录执行下列命令。报告写入新的证据目录。Qt 测试抓取实际控件和弹出菜单，不覆盖前两阶段的截图。

```powershell
$build = 'out/build/desktop-release'
$evidence = (New-Item -ItemType Directory -Path (Join-Path $build ('phase3-' + [guid]::NewGuid().ToString('N')))).FullName
$env:VISIONPRO_CONTEXT_CAPTURE_DIR = $evidence
cmake --build $build --parallel 4 --target visionpro_gui visionpro_cli
if ($LASTEXITCODE) { throw 'Build failed' }
foreach ($group in 'model','compatibility','runtime','ui','camera','communication','vision') {
    $report = Join-Path $evidence "$group.json"
    pwsh -NoProfile -File ./tests/run_regression.ps1 -BuildDir $build -Group $group -Parallel 4 -ReportPath $report
    if ($LASTEXITCODE) { throw $group }
    $result = Get-Content -Raw -LiteralPath $report | ConvertFrom-Json
    if ($result.Status -ne 'Passed' -or !$result.ExecutedCalls) { throw $group }
    $result | Select-Object Group,ExecutedCalls,Failed,Excluded,QtSkipped
}
```

| 范围 | 定向复核入口 |
| --- | --- |
| 模型和目录包 | `model_structure`、`copy_solution`、`copy_boundaries`、方案往返、`subgraph`、`branch-subgraph` |
| 无 GUI 调度 | `trigger_clock_and_reopen`、`solution-graph`、`publication`、`timeout_retry`、`logical_timeout_and_cancel`、`recovery_and_judgement`、`async_completion`、`fork_join`、`group_exports_and_debug` 和结构化循环 |
| 页签、卡片及运行详情 | `visionpro_node_ui_tests workflow_context_targets workflow_removal_references workflow_policy_context workflow_policy_guards workflow_policy_details`。最后一项将同一方案交给 CLI，核对停止原因、输出和退出码。 |
| 自主来源 | `visionpro_run_lifecycle_tests continuous_trigger_policy_stop continuous_trigger_rearm continuous_trigger_publication` |
| 连续整方案 | `visionpro_runtime_view_tests solution_series_observes_independent_intervals solution_interval_wait_can_cancel_restart_and_retire continuous_stops_before_incompatible_publication product_requires_a_matching_solution_round inspection_station_import_and_continuous` |

在不构建 GUI 的目录另跑 `model` 和 `runtime`，按报告区分缺少的可选能力。相机只用模拟器，通信使用本机回环，存图写入临时目录。[验收记录与操作步骤](../docs/acceptance/ui-workbench/phase3.md)

早期阶段的 CTest、样例及验证记录使用[历史索引](../docs/history/README.md)中的冻结版本。
