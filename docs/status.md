# 当前状态

2026-12-10（UTC+8）核对 `70169d28cf8931ed18681eee48496bca120f9d59` 的源码、测试入口、在用样例和已有验收。文档页后续更新时保留被测版本及配置。[文档导航](README.md)

## 正式产品入口

桌面与 CLI 由 `make_production_tool_registry()` 装配同一目录。Qt 工作台可以从空方案开始，也可以打开已有方案。工具组、循环是两种结构入口。[正式注册表](../source/app/production_tool_catalog.cpp)

| 正式节点 | 工具 ID | 注册条件 |
| --- | --- | --- |
| 图像源 | `visionpro.image.source` | 基础构建，来源能力取决于后端 |
| [条件检测](design/condition-detection-node.md) | `visionpro.logic.condition_detection` | 基础构建。上下限分别订阅，模块状态按 OK/NG 输出 1/0。桌面参数窗支持独立试跑与结果显示。 |
| [条件分支](design/condition-branch-node.md) | `visionpro.logic.condition_branch` | 基础构建。每行按数值范围和 OK/NG 选择直连后继。支持同时命中多路，零命中仍返回状态 1。 |
| [分支模块](design/integer-branch-node.md) | `visionpro.logic.branch` | 基础构建。每个直连目标一行，按值或按位选路，输出模块编号。旧方案的重复目标在加载时清理。 |
| [格式化](design/formatting-node.md) | `visionpro.logic.format` | 基础构建。仅支持工具配置 v2，旧节点需重新配置。[验收记录](acceptance/formatting.md) |
| 发送数据 | `visionpro.communication.send_data` | 基础构建 |
| 图像二值化 | `visionpro.image.threshold` | OpenCV |
| Blob 分析 | `visionpro.locate.blob_analysis` | OpenCV |
| 输出图像 | `visionpro.image.output` | OpenCV |

32 个实验节点已退役，6 个 Demo 移入画布测试夹具。旧采集、阈值和部分输出配置有确定性迁移；其他退役节点保留草稿配置和连线，运行报告 `UnknownTool`。清单存在未知字段而无法保证无损往返时，保存也会受限。[持久化契约](data-model.md) · [历史索引](history/README.md)

## 模块配置更新

2026-12-16 的工作区版本已将 8 个正式节点接入公共配置窗口，按节点能力显示参数、结果、预览与 ROI。显示格式使用 `display.version = 2`，含旧布局显示字段的方案拒绝加载，详见[数据模型](data-model.md#模块显示配置)。

通用视觉模块可按[参考图和显示项声明](design/node-common-contract.md#image-geometry)生成点、线、圆、区域和掩膜图层。属性预览、工作台和双画面对照按所选调用核对图像来源。几何摘要和图层测试使用测试注册表中的临时工具，正式节点清单和方案格式保持不变。

P3.0 将参考图来源与帧标识传递到输出图像节点，渲染冲突时整次存图在写入前失败。直接叠加同源掩膜会核对根图偏移，错位掩膜仍可单独查看。编辑或重置主 ROI 会保留屏蔽区共用的文件绑定。动态屏蔽仍需为可能使用的文件预先绑定可读资源。专项回归覆盖正式 Blob、二值化、输出图像及测试注册表中的临时视觉节点。

P3.1 统一属性窗口、工作台、流程设置和综合配置的多输入预览规则。没有图像输出时，预览使用声明的参考输入。多路图像未指定参考输入时，由用户按端口选择。切换轮次后读取对应调用的实际输入。临时双输入节点覆盖绑定顺序变化、同名端口共用流程输入和历史回看。[预览规则](design/node-common-contract.md#image-geometry)

P3.2 新建节点时按初始模式校验全图 ROI 的区域能力和参数约束。不符合约束时保留待配置状态，已有绑定和显式默认值保持不变。图像 ROI 在掩膜生效时检查区域参数能否接收屏蔽区，常开模式在注册时检查。临时分割节点覆盖指定矩形、非法掩膜配置、几何模式恢复和保存重开后的掩膜像素。[测试入口](../tests/README.md)

P3.3 统一图像节点继承 ROI 的执行和预览校验，拒绝异源、已知帧冲突及无显式变换的网格错配。输出图像节点拒绝错位的局部几何标注和缺少参考图的检测结果，保留根坐标平移、静态标记及单独保存原图。跨帧跟踪仍需单独定义帧关系。[来源与坐标规则](design/node-common-contract.md#image-geometry)

P3.4 图像 ROI 区分未绑定、显式 `None` 和来源数量错误。草稿预览与执行按当前模式使用默认屏蔽区、放置变换和声明的掩膜资源槽。单项及批量恢复检查当前模式与恢复后的参数要求，保留必填绑定。临时视觉节点覆盖自定义槽、重开、逐像素对照和动态参数撤销。[公共节点契约](design/node-common-contract.md)

P3.5 模块配置、工作台和综合配置已将 `Optional<Image>` 纳入预览选择。普通图与可选图混用时，未指定参考图的多路输入保留手选。可选输出有值时可查看，空值不会复用历史图像。ROI 辅助掩膜不参与隐式选图，几何参考仍须声明直接图像端口。[选图规则](design/node-common-contract.md#image-geometry)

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
| RUN-005 | 通信切换只执行本次启动意图。接续连续运行后手动停止，再发同方案命令只执行一轮。交接失败时禁止启动，重试连接不重放旧命令。 | [桌面回环与故障恢复](../tests/ui/switch_settings_tests.cpp) · [CLI 切换失败](../tests/app/communication_switch_cli.py) |
| UI-001 | 已修复独立调试命名发送节点时输入不匹配的问题。调试按发送定义收集字段，复用常量，取消时不发送。 | [调试约定](design/send-data-node.md#独立调试) · [TCP 和 PLC 回环](../tests/ui/editor_run_tests.cpp) |
| UI-002 | 图像独立调试的状态、图像及 ROI 按同一调用更新，手动锁定的历史保持不变。 | [图像源工作台](../tests/ui/workspace_tests.cpp) · [工作台约定](design/workbench.md) |
| UI-003 | 历史容量为 0 或小于流程数时仍可查看当前结果。整件判定只取同一方案轮次，历史导出只读取保留记录。 | [运行窗口与轮次](../tests/ui/runtime_view_tests.cpp) · [锁定、淘汰及 CSV](../tests/ui/workspace_tests.cpp) |
| UI-004 | RGB 主图、派生灰度图和二值图可同帧叠加，Blob 图形可显示在主图上。固定 ROI 可沿节点声明的对齐端口预览。不同来源、帧号冲突或像素位置不一致时拒绝直接叠加。 | [图像来源与对齐](design/node-common-contract.md#image-geometry) · [跨节点回归](../tests/ui/visual_tests.cpp) |
| VERIFY-001 | 默认 CTest 保留轻量检查，带 OpenCV 登记 3 项，基础构建登记 2 项。 | [分组回归](../tests/README.md#分组回归)按需构建兼容、运行、通信和离屏 UI 专项。 |
| HW-001 | A 临时覆盖曝光或增益后，B 第一帧使用什么参数。 | 用目标相机逐帧核对覆盖和恢复。 |
| HW-002 | 共用相机的流程全忙时，现场逐件确认帧归属和未检记录。 | 用真实触发及工件关联标识对照逐件记录。 |
| HW-003 | 断线、重连并重新布防后，首个真实触发只执行一次且没有旧帧。 | 用真实脉冲与帧号、连接代数及运行记录对照。 |
| COMPAT-* | 原厂 `.gtd`、TCP 上的 RTU 封装、原厂脚本和设备型号存在待取证边界。二值化的原厂数值对照、项目 `.dat` 与原厂格式互读也待验证。 | [设备与原厂取证](plans/device-management-follow-up.md)、[二值化](design/image-binarization-node.md)、[输出图像](design/image-output-node.md)。 |

桌面已接入流程设置与综合配置独立窗口、方案入口与映射、连续执行、运行界面设计器、运行模式和本机通信切换。布局随本机用户和方案 ID 保存，可交换 JSON。独立运行程序及 C# 工程导出、复杂参数多源同步、加密方案和 PLC 地址字符串切换仍待实现。验证范围与剩余差距见[第 10 章改造记录](plans/solution-debug-and-run.md)，操作见[工作台](design/workbench.md)。

## 验证记录

- 2026-12-17，P1-5 [工位综合验收](plans/inspection-station.md#13-p1-5-综合验收)通过。Windows x64 桌面 Release 的 CLI 工位专项通过，`ui` 分组通过 13 个程序，其中运行视图 59 项通过、零跳过。Qt 离屏 100%、125%、150% 各执行 20 批，每档得到 120 个结果、120 条 TCP 消息和 120 张标注图，未发现重复、遗漏或覆盖。历史容量 6、1、0 下，切换运行模式、回看和恢复跟随均未额外发送或存图。使用合成图与本机回环，实机和跨屏切换仍待验证。[复查命令](../tests/README.md#工位综合验收)
- 2026-12-17，P1-4 [模拟 PLC 与异常控制](plans/inspection-station.md#12-p1-4-实施记录)通过。Windows x64 无界面 OpenCV Release 的 `communication` 分组通过 14 个程序、27 次调用。桌面 Release 离屏运行视图通过 55 项，零跳过。六工况 FC16 共写入 6 次，20 次「本轮后停止」均仅完成当前轮。丢应答、错误回显、明确拒绝及在途取消均未补发。使用本机回环，未验证实机和跨进程去重。
- 2026-12-17，P1-3 [专用操作屏与 GUI、CLI 对照](plans/inspection-station.md#11-p1-3-实施记录)通过。Windows x64 桌面 Release 的 `ui` 分组通过 13 个程序，其中运行视图测试通过 31 项，零跳过。100%、125%、150% 三档均通过布局导入、保存重开、连续运行和六工况跨端比对。每件的五个公开输出、TCP 实收和 640 × 480 标注图像素相同。使用 Qt 离屏、本机回环及临时用户设置，未验证实体屏幕跨屏缩放。
- 2026-12-17，P1-2 [工位数据一致性与故障验证](plans/inspection-station.md#10-p1-2-实施记录)通过。Windows x64 无界面 OpenCV Release 的 `vision` 分组通过 18 个程序、28 次调用。桌面 Release 的 CLI 工位专项通过，离屏 `visionpro_runtime_view_tests` 通过 24 项，零跳过。P0001 成功后注入坏图、缺图、存图失败或 TCP 断链，均在第二轮停止，没有复用首轮判定。断链另行重复 20 次均通过。仅验证本机 TCP 回环，未涉及 PLC 协议确认。
- 2026-12-17，P1-1 [三件托盘检测工位](../samples/inspection-station/README.md)通过 Windows x64 桌面 Release 的六种工况验证。CLI 逐件执行整方案和同会话流程回放均得到 2 件 OK、4 件 NG。Qt 离屏运行控制器连续执行整方案，末张后自动停止，保留 6 份报告、6 张标注图，本机 TCP 对端收到 6 条消息。[`vision` 分组](../tests/README.md#分组回归)通过 18 个程序、28 次调用，Qt 无跳过。使用合成图和回环端口，未覆盖专用操作屏、真实相机和 PLC。
- 2026-12-17，运行与调试 P0 离线验证。Windows x64 桌面 Release 的 `all` 分组通过 94 个程序、194 次调用，Qt 无跳过。CLI Release 的 `runtime`、`communication` 和 20 轮 `stress` 分别通过 62、26、202 次调用。桌面切换、连续停止和历史专项重复 20 轮。Qt 离屏按 100%、125%、150% 检查运行窗口、综合配置、工作台结果及本机切换。TCP 回环覆盖预检撤销、监听冲突、断开重试和 30 秒超时。真实设备交接及原生多屏缩放仍需现场验证。
- [500 轮连续运行](../tests/README.md#分组回归)使用本地 Blob 样例，关闭存图，历史容量 16，单次测试耗时约 53 秒。第 5.1 秒到末次采样（52.7 秒），测试进程私有内存从 82.38 MiB 变为 82.59 MiB，Windows 句柄数从 334 变为 335。已核对轮序、当前展示、历史容量及清空结果。这组数据只描述该进程和输入。

- 2026-12-17，Windows x64 桌面 Release 通过 `continuous_blob_history_groups_each_call`。Qt 离屏工作台从「连续运行方案」执行五张本地图，历史表保留五行，各行按执行顺序列出 0、1、2、3、3 个 Blob。已核对面积、周长、质心、角度、无方向占位、输出截断及行末统计。第五次执行的三个目标面积分别为 30、20、12 px²，合计 62 px²。回看第三次执行时明细为两个目标，按 Esc 后恢复到第五次执行的三个目标，画布选中模块保持不变。

- 2026-12-16，对照 VM 第 10 章插图复核图像区、结果区及综合配置弹窗。Windows x64 桌面 Release 的 `ui` 分组 13 个程序全部通过，Qt 零跳过。离屏截图使用 Blob 分析样例，覆盖图像源、双画面、当前结果、历史结果、帮助、模块取值和独立弹窗。100%、125%、150% 离屏缩放下均通过分组切换、筛选菜单连续勾选、撤销重做后调节、关闭弹窗保留历史选择等检查。实体相机、原生窗口拖动与跨屏缩放仍需现场验证。

- 2026-12-16，第 10 章首批改造在 Windows x64 非 MVS 桌面 Release 通过 [`ui` 分组](../tests/README.md#分组回归)的 13 个程序，Qt 零跳过。流程设置和综合配置专项在 100%、125%、150% 离屏缩放下通过，包含锁定历史后切换弹窗图像、参数撤销和保存、显示订阅、未知版本拒绝及双十字线。另通过模型、复制、保存和通信自动化共 20 组无界面用例。通信切换使用本机 TCP 回环。安装后在去除开发 DLL 路径的环境下通过 `--help` 启动检查。未验证实机和高 DPI 跨屏操作。

- 2026-12-16，第四轮清理在 Windows x64 通过五套配置的[完整离线回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各 156 次，无界面 OpenCV Release 181 次，普通和 MVS 桌面 Release 分别 191、192 次，共 876 次调用。按目标去重 92 个离线测试程序，零失败、零 Qt 跳过。两套基础 CLI 和无界面 OpenCV 另各通过 20 轮压力测试，含准入回调异常与监听、触发多端点回环。两套桌面各通过 10 轮清单编辑、预览和历史图像等复测，另通过 125% 和 150% 离屏专项及安装启动检查。MVS 实机枚举只编译，未做现场设备或实体屏幕验证。
- 2026-12-16，第三轮清理在 Windows x64 通过五套配置的[完整离线回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各 151 次，无界面 OpenCV Release 175 次，普通桌面 Release 185 次，MVS 桌面 Release 186 次，共 848 次调用。按目标去重实际运行 92 个测试程序，MVS 实机枚举只编译。两个基础 CLI 配置各通过 20 轮压力专项。两套桌面版另通过 125% 和 150% 缩放的 Qt 离屏专项及安装启动检查。设备使用模拟相机和本机回环。
- 2026-12-16，第二轮清理在 Windows x64 通过五套配置的[分组回归](../tests/README.md#分组回归)。按每套配置合并补测并去掉重复调用，基础 CLI Debug、Release 各覆盖 39 项，无界面 OpenCV Release 覆盖 41 项，普通和 MVS 桌面 Release 各覆盖 48 项。基础 CLI Release 另验证旧 PLC 迁移回环连续 20 轮，基础 CLI Debug、Release 各验证模拟相机租约连续 10 轮。两套桌面安装的启动参数检查、MVS 版 150% 离屏界面专项和清理后默认 CTest 13 项均通过。通信使用本机回环，相机使用模拟设备。
- 2026-12-16，基于 `70169d2` 的工作区在 Windows x64 从独立目录重建并通过[分组回归](../tests/README.md#分组回归)。基础 CLI Debug、Release 各通过 35 次调用，无界面 OpenCV Release 通过 37 次，普通和 MVS 桌面 Release 各通过 44 次。无界面配置按开关跳过不具备的能力。两套桌面安装均通过独立启动参数检查，MVS 版另通过 150% 离屏缩放下的模块配置、ROI、图像视图及发送数据、二值化、Blob 编辑用例。设备验证使用模拟相机和本机回环。
- 2026-12-16，Windows x64 基础 CLI Release 在本机连续执行 20 轮旧 PLC 迁移回环。两种迁移目标的退役节点均返回 `admission/UnknownTool`，模拟端点未收到 TCP 连接或 Modbus 请求。有效流程独立执行、首次受理后加载通知和激活异常后的重试通过专项验证。
- 2026-12-10，代码基线 `70169d2` 的工作区在 Windows x64 Release 执行了桌面设备编辑 12 项、设备运行 8 项、默认 CTest 3 项、方案往返 148 项检查，以及 PLC 协议、通信事件、模拟相机分派和 TCP 结束符专项。上述检查通过；独立 PLC 迁移回环仍复现 RUN-001。[该次提交](https://github.com/nooblegendliu/VisionPro/commit/70169d28cf8931ed18681eee48496bca120f9d59)
- 2026-12-10，退役工作区后来提交为 `6e95ca9`。无 Qt、OpenCV、MVS 的 Windows x64 Release CLI 构建默认 CTest 2 项通过。历史软件测试、原生界面走查和实机的证据分别查阅[历史索引](history/README.md)。
- 2026-12-10，文档整理基于 `70169d2`。Windows x64 Release 重新配置并构建了桌面和基础 CLI，默认 CTest 分别通过 3/3 和 2/2。Qt offscreen 设备编辑 12 项、设备运行 8 项通过；Blob、发送数据与 TCP 结束符 CLI 专项通过。旧 PLC 迁移回环再次命中 RUN-001 的零连接断言。该次复测使用模拟设备和本机回环，未执行实机、原生桌面跨屏或全量按需专项。
