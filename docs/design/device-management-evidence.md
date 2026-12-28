# 相机与通信管理的六项原厂资料核查

2026-12-07。本文保留六项原厂资料核查的依据和边界。VisionPro 的已采纳策略见[方案设备管理](device-management.md#device-policies)，前三项的实机对照见[设备取证](../plans/device-management-follow-up.md#hw-001)。

**核查口径。** 以仓库内 [VisionMaster 4.4.3 Lite 用户手册](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf)核对产品行为，以下页码均为印刷页。用 [VisionMaster C++ SDK 开发指南 4.3.1](../Manual/VisionMaster算法平台SDK开发指南V4.3.1（C++）.chm)核对模块接口及编程示例，文中给出可在帮助中检索的符号或章节。另核对海康 MVS 5.0.0 随附的《工业相机 Windows SDK 开发指南 V4.7.0（C）》、C++ 示例说明和示例源码，安装包所列工业相机 SDK 为 4.7.1.4。MVS 资料只证明相机驱动层的行为。不同版本的 SDK 接口、示例中作者选择的操作，都不能单独证明 VM 4.4.3 Lite 客户端的默认行为。本次没有运行原厂客户端或连接实物设备。

## 1. A 临时改变曝光或增益，B 没勾选控制时会用什么值？

**能确定。** [手册第 87–88 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=101)把曝光／增益模式及数值归在全局相机，[第 301 页图 13-3](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=315)允许图像源为本次拍照绑定曝光或增益。VM SDK 的 `ImageSourceParams::SetExposureTimeInput`、`SetGainInput` 均注明“仅当次执行起效”；全局值另由 `GlobalCameraParams::ExposureTime`、`Gain` 表示。A 的 8 毫秒不能被当成 B 的节点输入或方案的新默认值。

**尚无结论。** “只对 A 有效”没有交代什么时候向物理相机写回原参数，也没有给出 B 首帧的实际曝光。MVS 的 `BasicDemo` 在手动设置时先关闭对应的自动模式，再写曝光／增益；它没有运行两个 VM 节点。MVS 的 `ChunkData` 示例可以读取设备随帧报告的曝光时间和帧号，比只读设置页更能说明这张照片用了什么值。

已采纳的 VisionPro 行为见[主动采图](device-management.md#主动采图与生产预览)，物理首帧按 [HW-001](../plans/device-management-follow-up.md#hw-001) 取证。

## 2. 两个流程都忙，新来的图怎么办？

**能确定两种不同配置。**

- **相机直接绑定 A、B。** [第 1214–1215 页、图 15-10](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=1228)明确图像优先交给顺序最靠前的可用流程。图中画了 A 空闲和 A 忙而 B 可用；没有画两者全忙。[第 89–90 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=103)说明相机图像缓存数量可配。MVS 的 `MV_CC_SetGrabStrategy` 说明驱动打开设备后默认逐帧从旧到新取图，`GrabStrategies.cpp` 也演示了仅取最新帧等其他选择。驱动中有帧、流程实际接到了该帧、工件已有检测结果，是三件不同的事。VM SDK 的 `ImageSourceResults::GetFrameNum`、`GetLostFrameCount` 也没有将设备的丢帧数定义为流程漏检数。
- **方案显式加入数据队列。** [第 199–201 页及表 8-8](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=213)明确，IMAGE 队列可配 1–10 行，满后最早入队的数据让位给新数据。未开启异步触发且所有触发均失败时，默认删除当前队列缓存的数据，可用手册指定的配置改为保留；异步触发会定期重新检查。[第 201–204 页示例](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=215)专门用一个流程采图、一个队列缓存、两个流程处理。VM SDK 的 `DataQueueParams::AsynchronousTrigger` 也位于数据队列模块。海康[早期公开手册的队列章节](https://pinfo.hikrobotics.com/hkws/unzip/20231101163730_26101_doc/pdf.pdf#page=129)同样把这套机制放在数据队列下。

**尚无结论。** 对第一种直接绑定，没找到两流程全忙时必定保留、覆盖或丢弃指定帧的保证。第二种的队列规则不能直接套用。

VisionPro 分别定义直接采图路由和显式队列，现场按 [HW-002](../plans/device-management-follow-up.md#hw-002) 逐件核对。 [相机分派](device-management.md#camera-routing)

## 3. 相机恢复在线后，下一次硬触发会自动启动检测吗？

**能确定。** [第 85–86 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=99)分别说明连接、自动重连和开始采集；软触发可自动开启采集。[第 131 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=145)的相机状态通知只区分连接和掉线。VM SDK 分别提供 `GlobalCameraModuleTool::bIsCameraConnect` 与 `GetTriggerProcessEnable`／`SetTriggerProcessEnable`，后者控制相机出图是否触发流程。MVS C 指南的 `MV_CC_RegisterExceptionCallBack` 说明 GigE 设备异常掉线后需要关闭再打开设备。原厂 `ReconnectDemo` 重开设备后，仅在掉线前已取流时显式再次调用 `StartGrabbing()`；该示例关闭了触发模式，没有演示 VM 硬触发流程。

**尚无结论。** 没找到 VM 客户端保证掉线重连后自动恢复原流程等待触发状态的说明，也没找到保证它必定清除此状态的说明。

VisionPro 采用自动恢复仍有效接收的项目规则，实机通过条件见 [HW-003](../plans/device-management-follow-up.md#hw-003)。

## 4. 同一条 TCP 来信，两个节点和一个事件能否各拿到一份？

**能确定。** [第 99 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=113)明确，关闭设备的“数据上传”不影响接收事件获得数据。[第 132–134 页的通信示例](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=146)由一个接收事件解析一条消息，将其中的参数交给目标流程并触发一次。[第 1148–1151、1157 页的脚本示例](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=1162)则把全局字符串触发和流程内的一个接收节点一起使用。“字符串触发”和通信管理中配置的“接收事件”应分别对照。

VM SDK 的 `CommManagerModuleTool::GetReadData` 说明如何从指定设备取得数据；“全局模块相关操作”示例只读了一次。`ReadDatasResults::GetResult`／`GetOutputString` 读取模块结果。这些接口没有承诺两个接收节点各有独立副本，也没有规定哪个先取走消息。“只读”不能据此解释为“下一个节点一定还能读到同一条”。

核查原厂时，依次发送 `SN001`、`SN002`，分别记录一个节点加事件、两个节点加事件时各自取得的内容和次数。VisionPro 方案采用一处解析并显式映射本条字段。 [通信读入口](device-management.md#通信端点和读入口)

## 5. TCP／Modbus 掉线多久重试，何时放弃？

**能确定。** [第 99 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=113)和[第 102 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=116)为基本通信设备、PLC 说明了自动重连。PLC 的“轮询间隔”指读取寄存器的间隔。[第 114 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=128)的持续重试直至成功属于视觉控制器；第 89 页的重连总时限属于相机。[第 1150 页 TCP 示例](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=1164)同时启用设备和自动重连，[第 135 页 ModBus 示例](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=149)演示启用设备，都没有给断线计时结果。VM SDK 的 `CommManagerModuleTool::bIsDeviceConnect` 只查询实际连接状态。

**尚无结论。** 未查到普通 TCP 客户端和 Modbus TCP 保证的重试间隔、重试次数或统一停止条件。相机与视觉控制器的数值或规则不能代用。

原厂待验证时序可用本机 TCP 和 Modbus TCP 对端分别记录停机、延时重启时收到的连接请求时间。VisionPro 的退避节奏见[设备连接约定](device-management.md#device-policies)。

## 6. 手动断开后保存或不保存，下次打开方案会怎样？

**能确定。** [第 43 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=57)、[第 79–80 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=93)区分保存和退出。[第 276 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=290)特别说明，若开启“全量保存”，方案可按间隔自动写盘，所以“没有点保存”不等于“文件没有变”。第 85、90 页说明相机连接开关和方案加载后等待连接的时间，第 95 页说明通信配置可整体导入导出。VM SDK 的 `IVmSolution::SaveSolution` 可写方案，“方案相关操作”示例依次加载、保存、释放；它没有切换设备开关再重新加载检查。查询在线状态的接口也不能证明该状态会写进文件。

**尚无结论。** 未找到能分别证明相机连接开关、通信设备启用开关在“停用后放弃保存”和“停用后保存”两种路径下，原厂客户端各自如何恢复的字段说明或示例。

核查原厂时从同一份副本开始，关闭自动保存并核对文件变化，相机和通信设备分别做放弃、保存两组；重开后核对界面开关和实际连接。VisionPro 保存逻辑见[启用意图](device-management.md#device-policies)。

## 其他 PLC 的协议资料

下列文档供比对[现有 PLC 协议子集](device-management.md#plc-地址和协议)的帧编码，具体回环覆盖见[协议专项](../../tests/infrastructure/plc_protocol_tests.cpp)。

- 三菱 MC 3E 网口、MC 串口及 FX 串口。 [三菱 3E 与 SLMP](https://dl.mitsubishielectric.com/dl/fa/document/manual/plcf/jy997d56001/jy997d56001k.pdf#page=152) · [MC 串口格式](https://dl.mitsubishielectric.com/dl/fa/document/manual/plc/sh080008/sh080008ab.pdf#page=30) · [FX 串口示例](https://dl.mitsubishielectric.com/dl/fa/document/manual/plc_fx/jy997d16901/jy997d16901r.pdf#page=302)
- 欧姆龙 FINS 命令和网口封装。 [W342 命令](https://assets.omron.eu/downloads/latest/manual/en/w342_cs_cj_cp_nsj_communications_commands_reference_manual_en.pdf#page=26) · [W421 网口封装](https://assets.omron.eu/downloads/latest/manual/en/w421_cj1w-etn21_cs1w-etn21_ethernet_units_-_construction_of_applications_operation_manual_en.pdf#page=192)
- 松下 MEWTOCOL-COM 串口、横河 PC Link Ethernet、Rockwell Logix 标签。 [松下帧示例](https://mediap.industry.panasonic.eu/assets/download-files/import/mn_63489_0020_en_fp2_mcu.pdf#page=96) · [横河 Ethernet 命令](https://web-material3.yokogawa.com/IM_34M6P41-01E.us.pdf#page=41) · [Rockwell 标签](https://literature.rockwellautomation.com/idc/groups/literature/documents/pm/1756-pm020_-en-p.pdf#page=27)

### 随安装包复查示例

MVS 安装目录下进入 `Development/Samples/C++`。曝光／增益见 `AreaScanCamera/BasicDemo/BasicDemoDlg.cpp` 的 `SetExposureTime`、`SetGain`；随帧曝光见 `General/ChunkData/ChunkData.cpp`；驱动取帧策略见 `General/GrabStrategies/GrabStrategies.cpp`；断线恢复见 `General/ReconnectDemo/ReconnectDemoDlg.cpp` 中对 `m_bStartGrabbing` 的检查。同包《工业相机 Windows SDK C++ 示例程序说明》§2.1、§5.1、§5.20 分别介绍 BasicDemo、ChunkData、ReconnectDemo。
