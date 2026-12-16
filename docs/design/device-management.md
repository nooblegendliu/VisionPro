# 方案设备管理

设备、连接和已发布规则归活动方案。桌面通过「相机管理」「通信管理」编辑设备，通过流程工具栏控制触发。CLI 和桌面共用方案设备与执行快照。当前支持范围见[项目状态](../status.md)，原厂资料与现场验证见[证据边界](device-management-evidence.md)和[取证清单](../plans/device-management-follow-up.md)。

<a id="device-policies"></a>
## 设备定义、连接和启用意图

相机、通信端点和 PLC 地址使用稳定 ID。流程和节点引用设备、地址或发送定义，运行时通过方案设备管理器借用同一连接。相机 ID 与序列号、网络位置或 GenTL 生产者分开。换机或换地址时校验引用与协议，发布成功后才切换实际目标。重命名保留 ID，删除前列出节点、硬触发路由、地址、发送定义及各类规则的引用，按提示改绑、撤销或放弃。 [设备引用编辑](../../source/ui/device_reference_editor.cpp) · [设备所有权](../../source/infrastructure/solution_devices.cpp)

启用意图写入方案，连接状态、初始化进度、采集状态和布防状态属于运行会话。显式停用立即断开且禁止借用端自行重连。可编辑的设备管理页在连接或断开获受理后更新草稿启用值，保存后下次使用该值，放弃后使用上次保存的值。只读操作仅改变本次会话。设备故障或拔线只改变实际状态。 [管理窗口](../../source/ui/solution_resources.cpp)

通信端点须显式设置启用与重连。启用自动重连的 TCP／Modbus TCP 客户端等待 1、2、5 秒，之后每次等待 5 秒。停用、关闭重连或退出方案会取消恢复。自动重连只恢复线路；写已发出但回执丢失时保留操作身份，报告效果未知，连接恢复后不会自动重发。 [通信会话](../../source/infrastructure/communication.cpp)

独立引擎关闭时按会话释放连接，外部持有设备管理器不会延长该会话的连接寿命。新引擎可以复用同一管理器。设备租约检查保留对直接借用、较新快照和相机基础参数失败后重试的支持。已安装且没有待重试项的同一快照直接复用，旧快照只能借用未变更的设备。发布通知规则不安排连接，设备激活或显式连接时才按启用策略启动连接。[设备实现](../../source/infrastructure/solution_devices.cpp) · [生命周期回环](../../tests/infrastructure/workflow_signal_lifecycle_tests.cpp)

同一 `WorkflowSession` 可以先后发布多个文件视图。会话按实际设备管理器记录弱引用，共用同一管理器的视图只登记一次。发布另一份配置或空提供者时，旧运行仍可完成。切换方案或关闭会话会先排空运行，再依次释放仍存活的设备所有者。某个所有者释放失败时，继续清理其他所有者并报告失败数量。保留外部管理器引用不会让已结束会话的连接继续工作。[会话释放记录](../../source/workflow/session_device_releases.hpp) · [连接与快照回环](../../tests/infrastructure/workflow_signal_lifecycle_tests.cpp)

## 相机

MVS 表单提供按序列号、跨网段 IP 和 GenTL 生产者入口，GenTL 的 CTI 依资源路径规则解析。组播控制和监听受设备能力约束；监听可查看参数和管理收藏，草稿须清除写参数、用户集、软触发等冲突选项。按设备能力显示宽高、像素格式、目标帧率、曝光与增益、Gamma、线阵行频、Bayer 插值、IO 与光源。实际访问权限同时取决于角色和采集状态，需停流的写操作由操作者先处理占用。当前模拟设备可核对能力分支，生产者、采集卡和实机能力仍按型号验收。 [相机定义](../../source/ui/camera_editor.cpp) · [MVS 适配](../../source/infrastructure/mvs_camera.cpp)

保存方案记录基础模式、显式基础值与设置来源。选用机内用户集时，建连初始化先载入用户集，随后应用方案明确指定的值，其他项沿用设备当前设置。保存到相机是独立命令。首次方案加载的相机连接等待显示进度，超时可查看诊断；加载成功通知以方案成功安装为准。SDK 属性收藏按逻辑相机与属性键保存，换机缺项显示不可用。关闭内层属性窗可将收藏同步到外层草稿，移组可处理整组；参数编辑按确认生效，外层取消可撤销。 [相机连接与基础设置](../../source/infrastructure/camera.cpp) · [属性与收藏](../../source/ui/camera_profile_editor.cpp)

### 主动采图与生产预览

单次主动采图在当前设备上依次应用节点明确指定的曝光／增益、取帧并恢复基准，另一采集命令不得插入这一段。未覆盖项沿用方案基础模式；连续自动恢复自动调节，一次自动不因每次切换节点重新启动。当前调用的覆盖值不写回方案。已交付帧直接进入本轮图像输入。下一节点的首张物理帧是否已反映基准值按 [HW-001](../plans/device-management-follow-up.md#hw-001) 验证。 [采集服务](../../source/infrastructure/camera.cpp) · [图像源](image-origin-node.md)

「试拍与画面」在相机空闲时借用连接进行单帧或预览。生产占用时可显示已有生产帧、帧号和采集时间，并列出布防流程。适合窗口与原始大小使用同一帧，图像数、帧率、丢包按采集区间和设备能提供的统计显示。关闭调试预览释放调试取流；停止调试采集与撤防生产流程、断开相机是独立动作。 [相机调试页](../../source/ui/camera_debug_panel.cpp) · [运行专项](../../tests/ui/device_runtime_tests.cpp)

<a id="camera-routing"></a>
### 硬触发、分派与重连

同一相机配置显式的候选顺序。布防后每帧在受理时交给最靠前且仍布防、空闲的流程，图像、帧号和关联标识对应同一次采集。已有执行、排队或尚未完成清理的流程会跳过。全部忙时登记「未检」，不为此使用普通流程队列或事后补交。逐件必检工位应另设采图和有界显式队列，保留工件号、帧号与期限，分别记录满载、超期和迟到结果。 [候选校验](../../source/infrastructure/camera_trigger_route.cpp) · [分派回归](../../tests/app/camera_route_tests.cpp) · [HW-002](../plans/device-management-follow-up.md#hw-002)

硬触发的设备侧延迟以 µs 配置。取帧超时、条件触发批等待和软件缓存容量分别设置。批大小大于 1 时，从本批首帧开始计时，收齐或到期后按实收顺序交付。单流程批模式逐帧等待前一次运行退出；共享路由的每帧仍按当前候选受理。缓存上限、撤防或断线造成未交付时记录跳过帧，停止后清理旧批。批大小为 1 时沿用直接交付。 [条件触发](../../source/infrastructure/camera_trigger.cpp) · [触发流专项](../../tests/app/camera_stream_tests.cpp)

可从相机详情单独撤防一个流程，其他候选继续用现有连接；撤防作用于后续受理，在途轮次按停止策略处理。相机重连与流程布防分别显示。当前掉线后要显式重新布防，新连接只受理新帧。原先讨论的无人值守自动布防仍是候选；若以后启用，也应限定同一活动方案、掉线前已布防且未被人工停止的流程。 [桌面触发控制](../../source/ui/run_camera_routes.cpp) · [HW-003](../plans/device-management-follow-up.md#hw-003)

## 通信端点和读入口

| 线路 | 接收与发送边界 |
| --- | --- |
| 普通 TCP 客户端／服务端 | 按配置的结束符拆完整报文，或将一次非空读取交给上层。按读取可能合并或拆分业务消息。服务端隔离各来访连接的缓存，自动回复沿原来访连接返回。 |
| UDP | 保留数据报和对端身份，可在单报内按结束符拆分，跨报不拼接。 |
| 普通串口 | 可选字符间超时或指定结束符。软件接收边界与串口驱动及物理时序的验证分别记录。 |
| 标准 Modbus | TCP 使用 MBAP；串行按所选 RTU 或 ASCII 作校验和分帧。目标 VM 的 TCP 上 RTU 待取得线上帧。 |

普通 TCP 发送直接交付正文，旧隐式四字节长度头须在迁移时核对。试收发、轮询、节点和接收事件共用设备管理器，使用同一个接收入口，监视和预览不会多读报文。报文记录显示实际收发和边界；清屏仅清显示。两个流程需要同一扫码结果时，单入口接收、拆帧、解析后，明确将本条字段和关联身份映射给两个流程。后一流程稍晚执行也应收到同一件数据。默认不广播给任意节点。上传开关控制设备消息或字符串触发可见性，关闭上传后已启用的普通接收事件仍可解析、触发和回复。 [通信接口](../../include/visionpro/infrastructure/communication.hpp) · [报文监视](../../source/ui/communication_debug.cpp)

## PLC 地址和协议

地址项定义读写用途、区域、起始地址、数量、站号覆盖、数据类型、位宽、字序、超时和上传。可选独立轮询、跟随另一个读地址、关闭轮询。跟随项须落在同设备主项的读取范围内；自动合读以配置、协议、站号及数据范围为限。跟随项从同一应答切出自己的数据，每项单独判定更新和去重。相同 PLC 的主动操作与后台轮询共用串行事务。只读详情显示实际站号来源、跟随关系与最近读值，刷新不会额外读取。 [PLC 地址](../../include/visionpro/infrastructure/plc_address.hpp) · [共享轮询回归](../../tests/infrastructure/plc_poll_tests.cpp) · [设备详情](../../source/ui/solution_resources.cpp)

标准 Modbus 从指定地址执行 FC03 块读、FC06 单寄存器写，或按显式的多寄存器地址执行 FC16。数值按配置位宽与字序处理；字符串读取保留线路顺序，写侧可按支持情况处理相邻交换、NUL 和补零。事件的原始 Byte 字段按原片段交付，保持顺序。普通接收、自动回复、状态输出和发送数据分别按各自的入口与地址类型校验。发送节点的支持矩阵见[发送数据](send-data-node.md)。 [值编解码](../../source/infrastructure/plc_value.cpp) · [事件解析](../../source/infrastructure/communication_event_validation.cpp)

其他协议仅覆盖适配器已实现的命令子集。固定字节专项覆盖三菱 MC 3E 的 ASCII／二进制 TCP 和 UDP、MC 串口 3C 格式 3／4C 格式 5、FX 串口格式 1／4，欧姆龙 FINS TCP／UDP 和 Host Link 串口，松下 MEWTOCOL-COM 串口，横河 PC Link ASCII／二进制 TCP，以及 Rockwell Logix CIP 直连标签。三菱按设备区域路由，FINS/TCP 协商节点号，FINS/UDP 取本机地址末段为源节点，CIP 处理特定原子标签和数组元素。协议样本、模拟串口和回环不能代替型号、驱动或现场确认。 [适配器清单](../../include/visionpro/core/communication_adapter.hpp) · [协议专项](../../tests/infrastructure/plc_protocol_tests.cpp) · [COMPAT-PLC](../plans/device-management-follow-up.md#compat-plc)

## 接收事件、输出和控制器

- 接收事件按来源解析文本字段、字节切片或 PLC 更新，支持数值范围、字符串比较、组合匹配和变化沿。在同一设备内按方案顺序处理规则。可仅观察，或者配置本条回复、流程输入、全局触发或其他已支持动作。样本预览不启动监听；明确开始监听后才能观察来报。每个事件显示自己的最近字段、比较结果和解析错误；重连后仅处理新会话，清除显示不会重设比较基准。 [事件编辑](../../source/ui/communication_automation_editor.cpp) · [运行与回环](../../tests/infrastructure/communication_automation_tests.cpp)
- 全局触发可绑定同一事件 ID，选择受支持的来源、目标流程或单节点，对所有启用流程执行，或按显式路径切换方案。单节点需要完整映射，缺值按执行准入报告。方案切换保留原加载和校验边界，失败保留现有方案。仅暴露工具明确提供的状态动作。自动回复对应本条匹配，接收回执本身不证明业务流程成功。 [全局触发](../../source/ui/global_trigger_editor.cpp) · [事件执行](../../source/infrastructure/communication_automation.cpp)
- 命名发送定义由设备、可选 PLC 地址、模板和超时构成。模板文本必须为 UTF-8，非法文本在校验或节点投影时携带定义和参数信息返回。二进制字段的载荷不受文本编码限制。直接模式按参数顺序拼接，分隔符只出现在相邻项之间；组装模式可重复字段、指定常量和位置。发送节点交本轮参数。样本预览与实际发送记录分别显示，后者按定义 ID 和调用保留最近正文、分段、来源与写出结果，仅清所选定义不会删除设备总监视记录。 [发送定义编辑](../../source/ui/named_send_editor.cpp) · [发送节点](send-data-node.md)
- 状态通知可选方案加载成功、流程忙闲、相机连接或掉线。心跳按设置周期输出单值或交替值。普通端点可显式组装正文、对端编号、分隔符和结束符；PLC 的对象由写地址和值表达。每目标最多 256 条待发通知，超出记为跳过；断线或停用期间不会积攒回补。首次加载通知可等待本次安装发起的首次连接，失败时放弃。恢复后下一次心跳重新计时。 [通知实现](../../source/infrastructure/communication_output.cpp) · [通知回环](../../tests/infrastructure/communication_output_tests.cpp)
- 模拟控制器按型号给出输入、输出和光源通道能力，NPN／PNP 与有效高低分开。输入轮询间隔用 µs，输出延迟、持续和间隔用 ms。启用的 OK／NG 输出须绑定判定节点的稳定 ID；管理页可显示当前电平，刷新和重开控制台不会产生输入沿。光源亮度、状态、触发沿和时间按型号开放。例如 VC3000 本体无光源，VC3000H/X 提供 4 路。当前覆盖模拟行为，实际 IO 与灯光需按 [COMPAT-IO](../plans/device-management-follow-up.md#compat-io) 验收。 [控制器编辑](../../source/ui/controller_editor.cpp) · [模拟后端](../../source/infrastructure/simulated_controller.cpp)

<a id="device-migration"></a>
CLI 的 `listen` 在激活前校验通信事件，要求至少一条启用规则。已监听时仍可切换到没有事件的有效方案。`trigger` 在连接前核对触发参数、目标启用状态和可离线判定的相机路由。共享路由中，指定流程可用于定位路由，其他已启用候选仍可接收帧。拒绝请求不发送加载通知。[监听和触发回环](../../tests/app/command_preflight_loopback.py)

## 单向迁移与通信配置包

含设备的方案写入 `device_format_version: 2`。旧设备配置先进入离线迁移草稿，列出等价转换、行为变化和待确认项。连接策略、地址、基础采集参数、发送定义可确定时归到设备或定义 ID；节点保留本轮输入和允许的临时覆盖。缺少共享触发顺序、启用策略、普通 TCP 边界或型号，可在管理页明确处理。旧字符串读取换序与 Byte 字段换序按照原样收取的规则迁移，字符串有效的发送交换继续保留。只读监听角色带写参数、无来源的判定输出或型号能力冲突需要处置。旧有长度头依赖未获得对端认可时保持待迁移。 [方案设备迁移](../../source/infrastructure/device_migration.cpp) · [方案保存与加载](../../source/infrastructure/solution_file.cpp) · [持久化契约](../data-model.md)

旧方案按解析后的设备 ID 归并配置完全相同的设备，大小写不同的 UUID 引用一并更新。版本 2 保留各自设备 ID，通信配置完全相同时提示重复连接风险，业务发送仍按绑定的 ID 执行。[设备迁移回环](../../tests/app/device_migration_loopback.py)

VisionPro 自有 `.vpcomm` 写入版本 2，包含通信设备、地址、接收和触发规则、发送定义、回复、状态和心跳，外部流程、输入与相机以引用描述。导入预览对照协议、完整目标地址和 ID。同一 ID 且定义一致时复用；同名不同目标、同 ID 不同定义、依赖缺失或不等价时，操作者显式绑定兼容目标、新建可区分的设备，或跳过该项及依赖。核对流程输入类型、PLC 地址用途/宽度与相机引用后一次写入草稿；取消、失败保持原草稿。预览和应用草稿无设备 I/O，运行状态和报文不随包转移。原厂 `.gtd` 见 [COMPAT-GTD](../plans/device-management-follow-up.md#compat-gtd)。 [配置包](../../source/infrastructure/communication_package.cpp) · [改绑回归](../../tests/infrastructure/communication_package_tests.cpp)

旧版未确认的设备配置不能运行或建连。已迁移并保存的方案仍可保留退役节点。独立执行实例首次运行时，若目标因 `UnknownTool` 被拒绝，不会发起设备连接。同一方案中校验通过的其他流程可以独立运行。只有整个文档无错误诊断时，首次受理后的设备激活才触发方案加载通知。详见[执行契约](execution-model.md#admission)和[迁移回环](../../tests/app/device_migration_loopback.py)。

PLC 状态通知使用 `CommunicationLease::output_plc` 传递有类型的值。保留 `output_register` 供已有单寄存器接口调用方使用。

## 验证边界

[离线验收记录](../acceptance/device-management-desktop-completion.md)区分历史桌面操作、模拟器和实际回环字节；当前可用专项在[测试入口](../../tests/README.md)。这些验证覆盖受理顺序、持久化和线上编码，目标 SDK 的相机时序、实际 PLC 指令兼容和控制器现场电平继续按[取证条件](../plans/device-management-follow-up.md)核对。
