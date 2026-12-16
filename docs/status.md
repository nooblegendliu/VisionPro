# 当前状态

2026-12-10（UTC+8）核对 `70169d28cf8931ed18681eee48496bca120f9d59` 的源码、测试入口、在用样例和已有验收。文档页后续更新时保留被测版本及配置。[文档导航](README.md)

## 正式产品入口

桌面与 CLI 由 `make_production_tool_registry()` 装配同一目录。Qt 工作台可以从空方案开始，也可以打开已有方案。工具组、循环是两种结构入口。[正式注册表](../source/app/production_tool_catalog.cpp)

| 正式节点 | 工具 ID | 注册条件 |
| --- | --- | --- |
| 图像源 | `visionpro.image.source` | 基础构建，来源能力取决于后端 |
| 条件检测 | `visionpro.logic.condition_detection` | 基础构建 |
| 分支模块 | `visionpro.logic.branch` | 基础构建 |
| 格式化 | `visionpro.logic.format` | 基础构建 |
| 发送数据 | `visionpro.communication.send_data` | 基础构建 |
| 图像二值化 | `visionpro.image.threshold` | OpenCV |
| Blob 分析 | `visionpro.locate.blob_analysis` | OpenCV |
| 输出图像 | `visionpro.image.output` | OpenCV |

32 个实验节点已退役，6 个 Demo 移入画布测试夹具。旧采集、阈值和部分输出配置有确定性迁移；其他退役节点保留草稿配置和连线，运行报告 `UnknownTool`。清单存在未知字段而无法保证无损往返时，保存也会受限。[持久化契约](data-model.md) · [历史索引](history/README.md)

## 模块配置更新

2026-12-16 的工作区版本已将 8 个正式节点接入公共配置窗口，按节点能力显示参数、结果、预览与 ROI。显示格式使用 `display.version = 2`，含旧布局显示字段的方案拒绝加载，详见[数据模型](data-model.md#模块显示配置)。

Windows x64 Release、Qt 6.11.1 离屏和 OpenCV 构建下，节点界面、配置、ROI 与图像视图四套测试通过。模块配置另覆盖 150% 离屏缩放。无 GUI 验证包含显示读写、引用重映射、绑定校验和视觉执行。模拟相机与本机回环结果不覆盖真实设备或物理多屏操作。[测试入口](../tests/README.md)

## 能力与证据

| 能力 | 当前入口与范围 | 验证边界 |
| --- | --- | --- |
| 流程和编排 | 流程画布、工具组、循环、整方案入口、端口映射、并发与有界重入 | 源码及独立测试入口可查。阶段样例中的实验节点依其冻结版本复现。[执行模型](design/execution-model.md) |
| 共享数据 | 会话变量、队列、关联键和工件汇合服务；发送数据提供部分写入和投递入口 | 服务有专项；旧独立计算、取项和共享读写节点已退役。[测试指南](../tests/README.md) |
| 桌面编辑与调试 | 流程/方案/节点运行与取消、结果历史、图像及 ROI、资源和设备窗口 | Windows Qt 离屏和历史桌面验收分别留档。原生高 DPI 跨屏仍待复核。[工作台](design/workbench.md) · [历史索引](history/README.md) |
| 相机管理 | 模拟相机和可选 MVS、共享硬触发顺序、批处理、撤防、重新布防 | SIM-001 已验证软件行为。工业相机的成像、线序和三项实机验收仍待完成。[设备管理](design/device-management.md) |
| 通信与设备管理 | 端点及 PLC 地址项、接收观察和动作、命名发送、通知、心跳、模拟控制器、通信配置包 | 回环和固定协议向量按操作取证。具体发送类型见节点页。原厂格式及型号支持依赖独立证据。[发送数据](design/send-data-node.md) · [离线验收](acceptance/device-management-desktop-completion.md) |
| 持久化和迁移 | 设备方案 `device_format_version: 2`，通信配置包格式 v2；工具配置版本独立 | 离线转换、地址改绑和回读有覆盖。独立执行从首次受理起激活设备。[设备管理](design/device-management.md) |

<a id="run-001"></a>
<a id="当前问题与关闭条件"></a>
## 问题与验证状态

| 编号 | 状态 | 关闭条件或验证入口 |
| --- | --- | --- |
| RUN-001 | 已修复独立执行环境在流程准入前连接设备的问题。初次请求被拒绝时不激活设备，有效的其他流程仍可独立运行。 | [执行契约](design/execution-model.md#admission) · [CLI 迁移回环](../tests/app/device_migration_loopback.py) · [首次受理与加载通知](../tests/infrastructure/workflow_signal_lifecycle_tests.cpp) |
| RUN-002 | 已修复独立引擎关闭后外部资源提供者仍占用连接的问题。已受理调用退出后按会话释放一次，未受理时不触碰设备。 | [关闭与异常](../tests/workflow/workflow_admission_tests.cpp) · [断开与重开回环](../tests/infrastructure/workflow_signal_lifecycle_tests.cpp) |
| RUN-003 | CLI 的 `run-solution` 在安装设备前检查方案图、入口和本次输入。 | [多端点预检回环](../tests/app/solution_preflight_loopback.py) |
| RUN-004 | 设备安装失败后禁止该快照继续受理运行，重新激活或发布成功后恢复。会话关闭会释放各次发布关联的设备管理器。 | [安装、失败与恢复](../tests/workflow/workflow_session_tests.cpp) · [多管理器断开](../tests/infrastructure/workflow_signal_lifecycle_tests.cpp) |
| UI-001 | 已修复独立调试命名发送节点时输入不匹配的问题。调试按发送定义收集字段，复用常量，取消时不发送。 | [调试约定](design/send-data-node.md#独立调试) · [TCP 和 PLC 回环](../tests/ui/editor_run_tests.cpp) |
| UI-002 | 图像独立调试的状态、图像及 ROI 按同一调用更新，手动锁定的历史保持不变。 | [图像源工作台](../tests/ui/workspace_tests.cpp) · [工作台约定](design/workbench.md) |
| VERIFY-001 | 默认 CTest 保留轻量检查，带 OpenCV 登记 3 项，基础构建登记 2 项。 | [分组回归](../tests/README.md#分组回归)按需构建兼容、运行、通信和离屏 UI 专项。 |
| HW-001 | A 临时覆盖曝光或增益后，B 第一帧使用什么参数。 | 用目标相机逐帧核对覆盖和恢复。 |
| HW-002 | 共用相机的流程全忙时，现场逐件确认帧归属和未检记录。 | 用真实触发及工件关联标识对照逐件记录。 |
| HW-003 | 断线、重连并重新布防后，首个真实触发只执行一次且没有旧帧。 | 用真实脉冲与帧号、连接代数及运行记录对照。 |
| COMPAT-* | 原厂 `.gtd`、TCP 上的 RTU 封装、原厂脚本和设备型号存在待取证边界。二值化的原厂数值对照、项目 `.dat` 与原厂格式互读也待验证。 | [设备与原厂取证](plans/device-management-follow-up.md)、[二值化](design/image-binarization-node.md)、[输出图像](design/image-output-node.md)。 |

UI 方案图的进一步交互、专用配置覆盖范围、固定运行视图和运行界面设计器属于候选方向。产品目标及验收条件见[需求](requirements.md)，当前操作见[工作台](design/workbench.md)。

## 验证记录

- 2026-12-16，第四轮清理在 Windows x64 通过五套配置的[完整离线回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各 156 次，无界面 OpenCV Release 181 次，普通和 MVS 桌面 Release 分别 191、192 次，共 876 次调用。按目标去重 92 个离线测试程序，零失败、零 Qt 跳过。两套基础 CLI 和无界面 OpenCV 另各通过 20 轮压力测试，含准入回调异常与监听、触发多端点回环。两套桌面各通过 10 轮清单编辑、预览和历史图像等复测，另通过 125% 和 150% 离屏专项及安装启动检查。MVS 实机枚举只编译，未做现场设备或实体屏幕验证。
- 2026-12-16，第三轮清理在 Windows x64 通过五套配置的[完整离线回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各 151 次，无界面 OpenCV Release 175 次，普通桌面 Release 185 次，MVS 桌面 Release 186 次，共 848 次调用。按目标去重实际运行 92 个测试程序，MVS 实机枚举只编译。两个基础 CLI 配置各通过 20 轮压力专项。两套桌面版另通过 125% 和 150% 缩放的 Qt 离屏专项及安装启动检查。设备使用模拟相机和本机回环。
- 2026-12-16，第二轮清理在 Windows x64 通过五套配置的[分组回归](../tests/README.md#分组回归)。按每套配置合并补测并去掉重复调用，基础 CLI Debug、Release 各覆盖 39 项，无界面 OpenCV Release 覆盖 41 项，普通和 MVS 桌面 Release 各覆盖 48 项。基础 CLI Release 另验证旧 PLC 迁移回环连续 20 轮，基础 CLI Debug、Release 各验证模拟相机租约连续 10 轮。两套桌面安装的启动参数检查、MVS 版 150% 离屏界面专项和清理后默认 CTest 13 项均通过。通信使用本机回环，相机使用模拟设备。
- 2026-12-16，基于 `70169d2` 的工作区在 Windows x64 从独立目录重建并通过[分组回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各通过 35 次调用，无界面 OpenCV Release 通过 37 次，普通和 MVS 桌面 Release 各通过 44 次。无界面配置按开关跳过不具备的能力。两套桌面安装均通过独立启动参数检查，MVS 版另通过 150% 离屏缩放下的模块配置、ROI、图像视图及发送数据、二值化、Blob 编辑用例。设备验证使用模拟相机和本机回环。
- 2026-12-16，Windows x64 基础 CLI Release 在本机连续执行 20 轮旧 PLC 迁移回环。两种迁移目标的退役节点均返回 `admission/UnknownTool`，模拟端点未收到 TCP 连接或 Modbus 请求。有效流程独立执行、首次受理后加载通知和激活异常后的重试通过专项验证。
- 2026-12-10，代码基线 `70169d2` 的工作区在 Windows x64 Release 执行了桌面设备编辑 12 项、设备运行 8 项、默认 CTest 3 项、方案往返 148 项检查，以及 PLC 协议、通信事件、模拟相机分派和 TCP 结束符专项。上述检查通过；独立 PLC 迁移回环仍复现 RUN-001。[该次提交](https://github.com/nooblegendliu/VisionPro/commit/70169d28cf8931ed18681eee48496bca120f9d59)
- 2026-12-10，退役工作区后来提交为 `6e95ca9`。无 Qt、OpenCV、MVS 的 Windows x64 Release CLI 构建默认 CTest 2 项通过。历史软件测试、原生界面走查和实机的证据分别查阅[历史索引](history/README.md)。
- 2026-12-10，文档整理基于 `70169d2`。Windows x64 Release 重新配置并构建了桌面和基础 CLI，默认 CTest 分别通过 3/3 和 2/2。Qt offscreen 设备编辑 12 项、设备运行 8 项通过；Blob、发送数据与 TCP 结束符 CLI 专项通过。旧 PLC 迁移回环再次命中 RUN-001 的零连接断言。该次复测使用模拟设备和本机回环，未执行实机、原生桌面跨屏或全量按需专项。
