# 相机管理与通信管理桌面复核

> 历史记录。原记录和证据按当时的范围保留；未注明精确被测版本的记录使用冻结资料查阅。[历史索引](README.md) · [当前入口](../README.md)

本页记录修改前的桌面走查。对应改动、线上字节和实际控件的验证结果见[完善后的验收记录](../acceptance/device-management-desktop-completion.md)。

2026-12-10，Windows x64 Release。对照 VisionMaster 4.4.3 Lite《方案搭建－硬件设备配置》，在当前 VisionPro 桌面使用旧相机、通信示例的临时副本操作。相机使用 SIM-001，TCP 对端仅监听本机。下文“桌面实走”指在运行中的窗口操作，“解码实测”指把固定字节交给本次构建的产品库，“实现核对”指由界面及其调用代码确认。页码均为手册印刷页码。[海康手册](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=97) · [已确认方案](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-offline-compatibility.md)

## 已经走通的操作

| 现场操作 | 本次结果 |
| --- | --- |
| 连接两处共用的“检测相机”，试拍、断开、重连 | 设备详情同时列出“单帧采集 / 采集一帧”和“相机触发 / 流程触发”。试拍显示调试帧 1。断开后状态变为“已停用”，画面清空；重新连接后显示“等待试拍或预览”。 |
| 从流程启动、停止模拟相机硬触发 | 管理页显示“相机触发 · 已布防”。回到该流程点“停止触发”，再打开设备详情可见“未布防”，相机仍已连接。本次单流程运行记录受理 864 帧。这一操作核对了布防状态和占用提示。 |
| 用旧 TCP 端点试收发，核对含零字节的报文 | 回环发来 `00 00 00 03 41 00 42`。桌面“接收一条”显示正文 3 字节，监视分别列出 7 字节线路数据和 `41 00 42` 正文。手工发送选择“四字节大端长度帧”，本机对端实收同样的 7 字节。 |
| 从通信管理找事件、流程触发、状态通知和周期心跳 | 设备列表下有接收事件、全局触发、发送定义、状态通知和心跳的独立入口。“状态通知”页说明加载成功、流程忙闲和相机状态变化；“心跳管理”页说明设备连接后按间隔发送。[手册第 95、128–131 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=142) |

## 已确认方案中的离线遗漏

| 现场操作 | 当前结果和影响 | 证据 |
| --- | --- | --- |
| 把另一工位的通信配置包导入当前方案 | 两个设备同叫“Modbus 测试 PLC”，ID 不同，旧端口为 16112，包内端口为 16199。预览提示同名，却标为“新增”。直接点“应用到草稿”成功，列表出现两台同名 PLC。旧设备和节点引用仍在，新设备无引用。已确认的验收要求是在目标不同的情况下先列冲突，再显式决定映射。 | 桌面实走。[配置包验收约定](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-offline-compatibility.md#%E7%A6%BB%E7%BA%BF%E9%AA%8C%E6%94%B6%E5%8F%AA%E6%B5%8B%E4%BC%9A%E5%BD%B1%E5%93%8D%E7%8E%B0%E5%9C%BA%E7%BB%93%E6%9E%9C%E7%9A%84%E8%B7%AF%E5%BE%84) · [导入判定](../../source/infrastructure/communication_package.cpp) |
| 读 PLC 里的工件号 `ABCD`，发送的字符串另需交换相邻字节 | 地址设 String、两个寄存器、发送字序 BADC。原始应答 `41 42 43 44` 交给界面使用的解码器，结果为 `BADC`。手册明确字符串反转只作用于发送。操作员查看原始十六进制可取回实际内容，按类型查看会读错工件号。 | 解码实测，另核对桌面显示调用。[手册第 102–103 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=117) · [地址解码](../../source/infrastructure/plc_value.cpp) · [桌面显示](../../source/ui/communication_debug.cpp) |
| 给 IO4 选“检测 OK 时输出” | 在有现成流程节点的方案里，新建模拟控制器，IO4 选 OK，来源下拉只有“未绑定”，仍可保存。重新编辑同一设备，原有流程和节点才出现在下拉里。保存到草稿后，右侧详情只显示“模拟控制器 · 4 路”，看不到 IO4 的条件和来源。 | 桌面实走。[手册第 115–116 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=129) · [设备窗口](../../source/ui/solution_resources.cpp) · [控制器编辑器](../../source/ui/controller_editor.cpp) |
| 交班时查看控制器输入高低，或按型号配光源 | 再开控制台，输入复选框重新显示为低，模拟设备保留的高电平没有回显。设备定义只提供通用能力和统一通道数。手册按型号区分能力，例如 VC3000 本体不支持光源，而 VC3000H/X 支持。部分型号还可选 NPN/PNP，当前表单只有有效高低。通道、单位和可选项可以按手册离线呈现。 | 通用面板桌面实走，电平回显及型号限制按实现核对。[手册第 112–116 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=126) · [控制器实现](../../source/ui/controller_editor.cpp) |
| 生产流程占着相机，调机员想改尺寸 | “设备详情”确实能查到哪个流程已布防。切到“试拍与画面”，只提示先停采或撤防，点“停止采集”得到“相机忙或已断开”，此时相机仍连接，原流程继续工作。要关闭管理窗，回流程工具栏撤防。属性行也未说明哪项需停流才可写。 | 占用、提示、撤防桌面实走，逐项权限按实现核对。[已确认相机操作](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-offline-compatibility.md#%E7%9B%B8%E6%9C%BA%E7%AE%A1%E7%90%86%E7%9A%84%E4%BF%AE%E6%94%B9) · [试拍页](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/source/ui/camera_debug_panel.cpp) · [属性页](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/source/ui/camera_profile_editor.cpp) |
| 把相机设为“组播监听（只读）”，查看固定曝光 | 主表仍能选“固定值”，并显示可编辑的 1000 µs，点确定才提示监听者不能保存写入相机的参数。底层拦住了写入，表单没有及时反映访问权限。 | 桌面实走。[相机表单](../../source/ui/camera_editor.cpp) · [权限校验](../../source/infrastructure/camera.cpp) |
| 收藏 Gamma，关闭属性窗，下次继续调 | 把“启用 Gamma”收藏到默认组并确认组名，树上能看到。点属性窗右上角关闭并重新打开，默认组和该项一起消失。当前需按属性窗的 OK 才能交给外层草稿。手册要求关闭属性窗即同步到默认组，还支持点一个组整体迁移。当前移组仅处理选中的参数行。 | 关闭丢收藏桌面实走，整组迁移按实现核对。[手册第 84 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=98) · [收藏处理](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/source/ui/camera_profile_editor.cpp) |
| 加载方案时相机还没上线，想知道设的 5 秒等了多久 | 已有加载等待时限和超时诊断。等待期间只有连接阶段和重试等状态，界面没有已等时间或剩余时间。等待进度是 VisionPro 确认方案的要求；手册规定可设置等待时长。 | 实现核对。[手册第 90 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=104) · [连接状态与等待](../../source/infrastructure/camera.cpp) |
| 同一报文送两条规则，事后想查第一条为什么匹配 | 运行状态仅留一套最近规则名、字段值和整条匹配结果。若规则 A 命中、随后规则 B 未命中，窗口最后显示 B。选择 A 不能回看它这次各字段的值和比较结果。 | 实现核对。[手册第 122 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=136) · [规则处理](../../source/infrastructure/communication_automation.cpp) · [运行状态显示](../../source/ui/run_controller.cpp) |
| 两个发送事件共用一个端点，想查“发检测结果”上次发了什么 | “发送定义”有样本预览，其“清空显示”清除预览结果。运行中实际发送的字节需到设备报文监视查看，那里按设备显示，不能按发送定义单独核对或清屏。 | 发送页和设备监视桌面实走，运行数据来源按实现核对。[手册第 124 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=138) · [发送定义](../../source/ui/named_send_editor.cpp) · [预览](../../source/ui/send_composition.cpp) |
| 只读打开方案，确认某 PLC 地址跟谁轮询 | 跟随项没有自己的定时器，详情仅显示“轮询 关”，没有列出跟随的主地址。站号覆盖、类型、发送字序及地址上传开关也未完整列出。只读使用人无法进编辑器补查。 | 实现核对。[已确认只读详情要求](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-next.md#%E5%AE%9E%E6%96%BD%E9%A1%BA%E5%BA%8F%E5%8F%8A%E6%94%B9%E5%8A%A8%E8%BE%B9%E7%95%8C) · [设备详情](../../source/ui/solution_resources.cpp) |
| 新建 UDP 或串口，判断何时算收完一条 | 新建 UDP，默认“按本次读取”，下方却解释 TCP 一条指令可能分次到达。串口也使用相同提示。UDP 应说明数据报边界，串口应说明字符间超时和结束符的作用。 | UDP 桌面实走，串口共用提示按实现核对。[确认的接收边界](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-offline-compatibility.md#%E9%80%9A%E4%BF%A1%E8%AE%BE%E5%A4%87plc-%E5%9C%B0%E5%9D%80%E5%92%8C%E6%8E%A7%E5%88%B6%E5%99%A8%E7%9A%84%E4%BF%AE%E6%94%B9) · [接收方式表单](../../source/ui/endpoint_editor.cpp) |

## 手册已明确、与当前方案措辞或操作仍有差别

| 现场操作 | 差别和依据 |
| --- | --- |
| 收条码时将字段类型设为 byte | 解码实测，输入 `12 34`，选交换相邻字节，当前交给下游的是 `34 12`。手册明确 byte 类型的顺序选项无效。确认方案把四种字序和四种类型写在一起，遗漏了这个例外。修正时须核对已保存的显式换序规则，避免直接改变既有工件数据。[手册第 121 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=135) · [事件字段解码](../../source/infrastructure/communication_event_validation.cpp) |
| 先登记“收条码”观察来料，调好后再绑流程 | 桌面新建接收事件，不勾流程、不设回复，点确定，窗口提示“至少需要一个目标流程或一项回复”。海康把接收事件的解析观察和全局触发的目标配置分开，当前可以用样本预览，但无法用这个无动作事件监听实际来报。是否放开保存条件属于事件设计决定。[手册第 117–122 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=131) · [事件校验](../../source/workflow/model.cpp) |
| 把两个参数 `12`、`34` 用逗号发成 `12,34` | 海康直接输出就能选分隔符。当前直接输出按顺序拼成 `1234`，切换“组装输出”加逗号即可得到所需报文。现有实现符合已确认的 VisionPro 双模式约定，差在操作步骤。[手册第 125 页](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=139) · [直接与组装模式](../../source/ui/send_composition.cpp) |

本次另复跑设备引用、发送组装、相机采集、相机触发、PLC 轮询显示、PLC 事件界面、方案加载通知七项专项测试，7/7 通过。上面的两项字节差异另用当前产品库的固定输入输出核实。原厂 `.gtd`、TCP 上 RTU 的实际封装和原三项实机验收继续以[后续待办](../plans/device-management-follow-up.md)为准。
