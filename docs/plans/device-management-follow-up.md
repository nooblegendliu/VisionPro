# 设备实机与原厂兼容取证

设备现行行为见[方案设备管理](../design/device-management.md)。本页列出尚需硬件、目标版本软件或原厂资料的验证。模拟、回环和已有文档证据见[设备离线验收](../acceptance/device-management-desktop-completion.md)和[六项原厂资料核查](../design/device-management-evidence.md)；物理结果以现场数据为准。

## 相机实机验收

使用同一现场相机、照明、触发与缓存设置对照 VisionPro 和目标 VisionMaster，记录软件及 SDK 版本、相机型号、固件和可追溯的工件／帧号。原厂行为和 VisionPro 通过条件分别记录。

<a id="hw-001"></a>
### HW-001 临时覆盖后的第一帧

待查参数生效时机。固定相机基础曝光 2 ms，A 设 8 ms，B 关闭曝光控制；选两个可区分的增益。分别交替执行仅覆盖曝光、仅覆盖增益和同时覆盖，另测连续自动和一次自动。记录 A 帧和紧接着的 B 首帧，优先取随帧值（如 MVS ChunkData）和帧号。仅有参数页回读或目测亮度的项目仍待取证。

通过条件为 A 使用其覆盖值，B **第一帧**已使用硬件可表示的基础值，未覆盖项仍正确。连续自动恢复调节，一次自动不会随节点切换重复启动，草稿和保存配置保持原值。

<a id="hw-002"></a>
### HW-002 全忙时的逐件归属

用编号工件和硬触发源设 A 优先于 B，分别测试 A 空闲、仅 B 空闲和全忙，再让流程腾出位置。另一组使用专门采图和已知容量的显式队列，测试容量内、满载与超期。记录工件号、帧号、接单流程、结果与完成时间，区分设备未出图、未检、延后处理与证据不足。

通过条件为直接路由每帧至多一个结果，有空闲者时按序分派，全忙时可查未检且无事后补检。队列组中按时处理的工件各有一条配对结果，满载或超期有可定位记录，迟到结果不归到下一件。

<a id="hw-003"></a>
### HW-003 设备重连与首个真实脉冲

记录正常、掉线、重连和新脉冲各时点的连接、采集、布防及执行记录。设备恢复后，在手动重新布防前和布防后分别送入一件编号工件；另测掉线期间停止或切换方案。用目标 VisionMaster 的实际运行记录确认其是否自动恢复。

VisionPro 当前的验收条件为布防前不执行，重新布防后首个新脉冲恰好执行一次，旧帧不重放。无人值守自动布防仅是候选；若后续实现，还须核对人工停止和切换方案优先于自动恢复。

## 原厂软件、协议与型号

<a id="rtu"></a>
<a id="compat-rtu"></a>
### COMPAT-RTU 目标 VM 的 TCP 上 RTU

已知手册示例选 TcpClient、RTU、16 位、两个寄存器，给出数据区 `00 5C 41 44` 并显示 `92`、`AD`。VM C++ SDK 4.3.1 的 `CommManagerModuleTool::GetReadData` 也未展示完整线路帧。标准 Modbus TCP 的 MBAP 封装和透明 RTU 均可携带这段数据。 [VM 手册第 107、135–137 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=121) · [SDK 指南](../Manual/VisionMaster算法平台SDK开发指南V4.3.1（C++）.chm)

需要同版本 VM 或已标注设置的双向完整记录。可令 VM 访问本机对端，固定站号 1、起点 0、数量 2。获取 FC03 请求、应答、实际显示值后，按事务号与长度字段、CRC 或其他结构判定封装；另取 FC06 写入、应答及读回。地址可选混用或 TCP 上 ASCII 均须独立取证。标准应答示例 `00 01 00 00 00 07 01 03 04 00 5C 41 44`、RTU 候选 `01 03 04 00 5C 41 44 0A 42` 可用于准备对端。确认透明封装后的产品回归应覆盖分段、坏 CRC、超时后迟到应答及写出后断线。 [Modbus TCP 指南](https://www.modbus.org/file/secure/messagingimplementationguide.pdf#page=5) · [串行规范](https://www.modbus.org/file/secure/modbusoverserial.pdf#page=14)

<a id="gtd"></a>
<a id="compat-gtd"></a>
### COMPAT-GTD 原厂配置包

已知 VM 的通信管理可导入和导出设备、接收、发送、全局触发、响应和心跳。核查时未取得原厂 `.gtd` 样本或专用 SDK 接口。需要目标 VM 版本、最小包、只改一个端口／地址的前后对照、包含六类定义的完整包及对应界面值，以及带外部引用或脚本的例子。可用版本化格式或读写接口替代部分对照。 [VM 手册第 95、165–166 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=109)

导入通过条件为只读识别字段、交叉引用及缺项，能显式改绑或跳过冲突，保留未知原始内容，并在保存重开后用回环核对触发、回复和心跳。导出单独验收，要求目标 VM 能重新导入、保存、打开且线上行为正确，并记录同名配置的追加、替换或合并行为。脚本和外部对象须确认嵌入或引用方式。产品当前使用自有扩展名 `.vpcomm`。

## 其他待取证项

| 编号与对象 | 缺少的证据与完成条件 |
| --- | --- |
| <a id="compat-script"></a> **COMPAT-SCRIPT 通信 Python 脚本** | 手册给出接收 `getOutputParam()`、`handleMessage(info)` 和发送 `getInputParam()`、`handleMessage(list)`。取目标 VM 的 `RecvEventTest.py`、`SendEventTest.py` 或同版契约，核对参数、返回值、字节、异常和回复，再用固定报文双向对比。全局脚本和流程脚本分别取证。 [手册第 123–128 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=137) |
| <a id="compat-vm-action"></a> **COMPAT-VM-ACTION 原厂匹配、触发和响应** | 对多字节长度、ASCII 转换、首次变化沿、PLC 对象编号各采集成对输入和输出。加密方案需要原厂加载契约；标定点清空等专用动作需要明确等价接口，按实际动作核验。 [手册第 120–122、130–131、166–167 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=134) |
| <a id="compat-plc"></a> **COMPAT-PLC 协议变体与型号** | 取得对应命令手册或 VM 对端记录。汇川 H2U 核对计算机链接、基恩士 KV 核对目标系列命令、西门子区分 S7 和 S7-200 Smart 的握手与数据区、通用 EtherNet/IP CIP 核对对象和服务。MC／FX、松下、Host Link 未核实的传输变体、横河原厂编码选项也需样本。按目标型号分别检查回环字节和现场读写。 [手册第 96–103 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=110) |
| <a id="compat-camera"></a> **COMPAT-CAMERA GenTL、采集卡和相机组播** | 取得目标 64 位 CTI 和接口说明、HKR 的 `.hcf`、Dalsa 的 `.ccf`、Matrox 的 `.dcf` 以及驱动及示例。分别记录加载成功、SDK 枚举、控制／监听权限、实际出图、损包及断线行为。Dalsa 与 Matrox 按手册限定硬触发。 [手册第 84–94 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=98) |
| <a id="compat-camera-param"></a> **COMPAT-CAMERA-PARAM 相机缓存与机型参数** | 取同版本 VM 的编号帧，核对满载保留对象与重连接续；按机型取得 GenICam 节点表、读写条件和帧样本。分别测曝光时刻、触发延迟、帧率与丢包、用户集断电保持、线阵行频、光源时序及 Bayer 效果。 [手册第 86–91 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=100) |
| <a id="compat-io"></a> **COMPAT-IO 控制器和系统串口** | 取得实际型号、固件、驱动、帧规范和端口表。用原厂模拟器或成对虚拟 COM 先核对数据交换，再以目标设备核对电平、灯光和线缆时序。枚举成功只证明可看到端口。 [手册第 112–117 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=126) |
