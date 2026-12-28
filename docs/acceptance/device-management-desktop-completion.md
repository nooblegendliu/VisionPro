# 方案设备管理离线验收

2026-12-10。Windows x64 Release 的桌面和 CLI 使用同一份方案设备定义。验收设备为 SIM-001、模拟控制器和本机 TCP／Modbus 对端。桌面用例通过 Qt 的 offscreen 平台操作实际窗口。现行行为见[方案设备管理](../design/device-management.md)，改造前的差异见[历史走查](../history/device-management-desktop-review.md)。

| 现场操作 | 核对结果 |
| --- | --- |
| 两个流程共用一台硬触发相机 | 两个流程都空闲时按配置顺序接单，第一个忙时由第二个接单，都忙时记录忙并跳过该帧。画布选中 B 时，从相机管理页单独撤防 A，B 通过原连接接收下一帧。断线重连且重新布防后，未布防期间的第 800 帧没有进入流程，第 801 帧只交给 B。[桌面撤防](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/run_lifecycle_tests.cpp) · [逐帧分派](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/app/camera_route_tests.cpp) |
| 导入另一工位的同名 PLC | 本机和包内端口不同，源写地址为 208。本机目标及地址待确认期间，两个对端均为零连接、零请求。明确绑定本机地址 16，保存并重开后，写节点按导入定义发 FC06，读节点用同一连接发 FC03，读回 4660。另一端口仍为零连接。独立新建的方案使用不同设备及地址 ID，线上请求与应答逐字节一致。这是节点退役前的实测。当前迁移回环检查保存重开后的地址绑定、未知节点诊断和对端零连接。[导入依赖](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_package_tests.cpp) · [迁移回环](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/app/device_migration_loopback.py) |
| PLC 同一应答既读字符串又取原始字节 | 从带旧换序标志的文件迁移、保存并重开。FC03 返回 `41 42 43 44`，字符串显示 `ABCD`，事件截取前三字节得到 `41 42 43`。启用写侧相邻字节交换后，发送 `ABC` 的 FC16 数据区实收 `42 41 00 43`。[PLC 事件与写回](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_automation_tests.cpp) |
| 先观察条码，再绑定、解除流程 | 同一 TCP 接收事件在三个阶段各收新报文，流程分别执行 0、1、0 次。绑定期间对端实收 `31 32 2C 33 34`，即 `12,34`。发送定义的实际写出记录与对端一致。停用、重连后，监听只处理新报文。[TCP 事件与实发](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_automation_tests.cpp) |
| 判定模块驱动 IO4，交班时重开控制台 | 在通信管理首次添加模拟 VC3000，把 IO4 的 OK 输出绑定到草稿中的判定模块，保存后核对流程和节点 ID。其他节点的判定不会驱动 IO4，指定节点每次有效判定对应一次输出。IO4 置高后关闭并重开模拟控制台，仍显示高电平。重开和刷新没有增加输入变化或输出次数。[输出来源](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_automation_tests.cpp) · [桌面控制台](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/ui/device_runtime_tests.cpp) |

含设备的方案清单写入 `device_format_version: 2`，通信包写入版本 2。普通 TCP 发送节点直接写正文。旧线路的收包边界或发送长度头存在歧义时，通信管理列出原约定，操作者确认对端支持的设置后才可上线。项目自有通信包的设备改绑和旧文件迁移属于 VisionPro 的策略。

三个随产品分发的设备样本已迁移。相机样本曾为同一台 SIM-001 配置两种采集模式。新版将两个流程统一设为硬触发，分别演示等待一帧和连续布防。通信样本使用 CRLF 接收完整报文，发送端交付纯正文。[相机样本](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/samples/s6-camera/solution.json) · [通信样本](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/samples/s6-communication/solution.json) · [发送样本](../../samples/send-data/README.md)

## 原走查与后续核对

| 原走查项目 | 可核对的后续证据 |
| --- | --- |
| 同名设备和地址绑定、字符串读取与原始 Byte 顺序 | 上表保留退役前的设备改绑回环及读写实测。当前实现的导入冲突、字符串切片和报文边界可分别追到配置包、PLC 字段和 TCP 测试。 [配置包](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_package_tests.cpp) · [PLC 字段与回复](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/communication_automation_tests.cpp) · [报文边界](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/infrastructure/tcp_delimiter_tests.cpp) |
| 布防占用与撤防、组播权限、收藏及首次连接进度 | 上表记录撤防与重连模拟结果。权限、收藏和进度可在现行表单与适配层核对，实机连接、访问权限与采集效果分别取证。 [相机配置](../../source/ui/camera_management_dialog.cpp) · [收藏编辑](../../source/ui/camera_management_forms.cpp) · [连接进度](../../source/infrastructure/camera.cpp) |
| 控制器首次绑定与电平、PLC 地址跟随详情 | 上表记录模拟 IO4 的保存与重开。地址表可查看独立、跟随或关闭轮询，以及站号、类型和其他地址定义；真实 IO 与串口待取证。 [控制器配置](../../source/ui/controller_editor.cpp) · [设备详情](../../source/ui/solution_resources.cpp) |
| 仅观察、逐规则结果、逗号直发和按发送定义看线上结果 | 上表记录条码从观察到绑定再解除的回环。实际发送页、逐事件显示分别复用运行记录，清屏限于当前显示。 [事件界面](../../source/ui/communication_automation_editor.cpp) · [发送定义](../../source/ui/named_send_editor.cpp) |

后续 [70169d2 回归整理](https://github.com/nooblegendliu/VisionPro/commit/70169d28cf8931ed18681eee48496bca120f9d59)记下了节点退役后的边界。迁移前因配置待确认而拒绝运行，回环为零连接、零请求。以两个已保存新版的副本分别运行退役流程，CLI 均报告 `UnknownTool`，选定 PLC 共收到两次连接、零条 Modbus 请求。零连接断言仍失败，见 [RUN-001](../status.md#run-001) 和[迁移回环](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/tests/app/device_migration_loopback.py)。这些观测与表中的退役前读写实测各自代表对应版本。

三项相机实机验收、原厂 `.gtd` 与目标 VM 的 TCP 上 RTU 封装仍待验证。 [后续取证条件](../plans/device-management-follow-up.md)
