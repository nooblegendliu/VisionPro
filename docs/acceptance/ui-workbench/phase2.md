# 第二阶段右键交互验证记录

基线为 `codex/solution-orchestration` 的 `d24c897`。Windows 11、MSVC x64、Ninja Release、Qt 6.11.1，沿用 `out/build/desktop-release`。查阅项目内 VisionMaster 4.4.3 Lite 手册的图 6-1、图 10-10、图 13-531 和相关章节，按项目的权限、撤销和原生目录包契约实现。

## 分阶段结果

先构建并运行第一阶段的 15 个定向用例，全部通过。以下数量按业务用例计算，剔除各套件初始化和清理，同一用例在不同阶段重复运行时分别计入。

| 阶段 | 验证内容 | 定向回归 |
| --- | --- | --- |
| 2A | 已放置实例的名称匹配、同名定位、嵌套层级、空结果和取消。工具叶子动作与命令分开分发 | 18 通过 |
| 2B | 常量快照、模式与类型、目标订阅确认、无变化、校验失败、属性页和右键重置、文档替换 | 22 通过 |
| 2C | 非当前流程拷贝和导出、总览空白、普通组重命名和嵌套导入、旧回调、资源回滚、内部引用、硬触发隔离 | 17 个 Qt 用例及 5 组无界面测试通过 |
| 2D | 缩略图目录定位、清单刷新、预览和历史保持、局部几何命中、继承与拖动保护、全图回退和一步撤销 | 27 通过 |
| 2E | 设备、控制器、收发事件和格式化编辑，字段路径与焦点复制、文本原生菜单、历史锁定、两种清空范围 | 14 通过 |

复测修正了仅编辑屏蔽区时空区域策略阻止预览、结果树和画布争用 Ctrl+C、右击历史记录会切换轮次的问题。测试还按 Windows 文件系统身份核对托管目录，并在离屏平台补发上下文事件、用方向键展开总览子菜单。

## 完整回归

| Qt 目标 | 业务用例通过 | 失败 | 跳过 |
| --- | ---: | ---: | ---: |
| `visionpro_canvas_tests` | 18 | 0 | 0 |
| `visionpro_node_ui_tests` | 88 | 0 | 0 |
| `visionpro_module_config_tests` | 24 | 0 | 0 |
| `visionpro_image_view_tests` | 8 | 0 | 0 |
| `visionpro_roi_editor_tests` | 9 | 0 | 0 |
| `visionpro_formatting_editor_tests` | 9 | 0 | 0 |
| `visionpro_device_editor_tests` | 16 | 0 | 0 |
| `visionpro_device_runtime_tests` | 25 | 0 | 0 |
| 合计 | 197 | 0 | 0 |

Qt Test 原始统计含 16 个初始化和清理项，共 213 项通过。无界面复制测试的 `copy_solution`、`copy_subgraph`、`copy_boundaries` 分别通过 45、24、17 项检查，目录包测试的 `subgraph`、`branch-subgraph` 分别通过 54、23 项检查，合计 163 项，失败 0 项。

在已初始化 MSVC 的 PowerShell 7 开发终端运行以下命令。测试入口和截图环境见[测试指南](../../../tests/README.md#第二阶段右键回归)。

```powershell
$b = 'out/build/desktop-release'
$ui = 'canvas','node_ui','module_config','image_view','roi_editor','formatting_editor','device_editor','device_runtime' |
    ForEach-Object { "visionpro_${_}_tests" }
cmake --build $b --parallel 4 --target visionpro_gui visionpro_copy_tests visionpro_solution_save_tests @ui
if ($LASTEXITCODE) { throw '构建失败' }
$env:PATH = ((Get-Content "$b/tests/app/runtime-Release.txt") -join ';') + ';' + $env:PATH
$env:QT_QPA_PLATFORM = 'offscreen'
$env:QT_SCALE_FACTOR = '1'
$env:QT_QPA_FONTDIR = "$env:WINDIR/Fonts"
$env:VISIONPRO_CAPTURE_FONT = "$env:WINDIR/Fonts/msyh.ttc"
foreach ($test in $ui) {
    & "$b/tests/ui/$test.exe"
    if ($LASTEXITCODE) { throw $test }
}
foreach ($case in 'copy_solution','copy_subgraph','copy_boundaries') {
    & "$b/tests/workflow/visionpro_copy_tests.exe" $case
    if ($LASTEXITCODE) { throw $case }
}
foreach ($case in 'subgraph','branch-subgraph') {
    & "$b/tests/infrastructure/visionpro_solution_save_tests.exe" $case
    if ($LASTEXITCODE) { throw $case }
}
git diff --check
```

## 界面证据

Qt Test 在 1920 × 1080 离屏桌面上以 100% 缩放运行。使用 `capture_context_menu` 按窗口实际位置合并父窗口与 Qt 菜单。查询截图单独抓取查询对话框。第一阶段的六张 `context-*.png` 保留原样。

| 操作 | 截图与窗口尺寸 |
| --- | --- |
| 2A | [空白画布与工具级联](phase2-tool-menu.png) 1440 × 800 · [全流程同名查询](phase2-query.png) 660 × 390 |
| 2B | [禁用节点的参数组](phase2-parameters.png) 1440 × 800 |
| 2C | [非当前页签](phase2-workflow-tab.png) · [非当前卡片](phase2-workflow-card.png) · [普通 Group](phase2-group.png) 均为 1440 × 800 · [总览空白](phase2-overview.png) 1400 × 840 |
| 2D | [当前第 2 张、右击第 5 张](phase2-thumbnail.png) 1500 × 850 · [屏蔽区删除](phase2-roi.png) 1040 × 680 |
| 2E | [格式化行号](phase2-format.png) 752 × 300 · [选中图像、右击宽度](phase2-output.png) 1440 × 800 · [下方历史菜单](phase2-records.png) 1440 × 900 |

历史截图中的红色节点是用例故意用不支持的像素格式触发的单模块调试失败。右击时应保留该节点的失败状态与其他节点的正式成功状态。

## 使用限制与验证边界

- 参数复制限于二值化当前方法的算法常量、Blob 同模式阈值与查找个数及双方启用的筛选范围、条件检测匹配行的手填上下限和格式化的两个顶层分隔符。分支、条件分支、图像源、输出图像、发送数据无可安全独立迁移的白名单字段。重置按属性页规则单独判断。详见[参数复制与重置](../../design/node-common-contract.md#参数复制与重置)。
- 副本默认禁用。若直接采集配置会自动派生新的硬触发接收者，拷贝会说明原因并终止。原生包只支持 VisionPro 的 `subgraph.json` 目录。当前单主 ROI 模块不提供复制。详见[工作台操作](../../design/workbench.md)。
- 本次验证使用 Qt 离屏窗口、模拟设备和本机回环。打开目录由 URL 处理器记录目标，未调用系统文件管理器。未验证原生 Windows 桌面、多屏和高 DPI、真实相机、采集卡、现场 PLC 与硬触发。
