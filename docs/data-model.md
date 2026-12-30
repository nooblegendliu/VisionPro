# 数据模型与持久化契约

本文约束配置、身份、值、绑定与资源记录。[执行契约](design/execution-model.md)规定运行准入、调度、作用域和终态提交。[需求与验收原则](requirements.md)保留 C01–C10 及 A01–A33 的依据。C++ 字段和签名以链接的头文件为准。

<a id="identity"></a>
## 配置、运行和身份

| 对象 | 契约 |
| --- | --- |
| 方案、流程和节点 | `Solution` 包含流程、方案资源与服务定义。流程与 Group 声明公开接口、内部控制及数据映射。节点保存工具/结构配置、启用、绑定、资源及声明的结果写入目标。显示名称、布局和容器顺序不作引用键。 |
| 工具与实例 | 描述符声明类型、能力、资源、状态和输出规则。节点的生效配置与调用实例分离，运行按快照准备固定配置。实例更换不自动重置共享状态，运行实例不能写回编辑草稿。 |
| 配置身份 | 方案、流程、节点、资源、变量、队列和控制线使用分类型的稳定 ID。端口、字段、工具类型、坐标系等用 Schema ID。改名与普通保存保留身份。独立复制按关系重映射本方案拥有的身份，未能解析的外部引用需要诊断或显式重绑定。 |
| 运行身份 | 五类运行序号分别表示快照、流程运行、执行作用域、逻辑调用和尝试。一次重试继承逻辑调用键并推进尝试号。一次循环迭代取得自己的作用域。跨会话寻址必须连同会话身份。耗时和显示时间只用于观测。 |
| 帧和工件 | `FrameId` 由来源资源和发布序号组成。同一业务工件或批次用业务域及键组成的 `CorrelationId` 关联。采集统计、原始设备序号及主机时间分别记录。 |

**流程启用状态。** `Workflow.enabled` 是可保存配置。安装时以它初始化每个流程的运行期开关。会话在当前快照之外单独记录准入代次，每次开关变化使旧代次的待处理请求失效。新请求和相机帧都记录准备时的代次。开关变化不改变已安装的配置内容，也不带入草稿中其他未发布的编辑。准入代次随该次安装失效，不写入方案。[快照](../include/visionpro/workflow/snapshot.hpp) · [会话](../include/visionpro/workflow/workflow_session.hpp)

配置快照与当次显式输入在运行期固定。运行结果应带会话、运行、节点、作用域、调用及实际尝试。运行的配置身份与磁盘文件的修订号有不同生命周期。[方案模型](../include/visionpro/workflow/model.hpp) · [稳定 ID](../include/visionpro/core/id.hpp) · [运行期 ID](../include/visionpro/core/runtime_id.hpp) · [复制与重映射](../source/workflow/copy.cpp)

**流程运行策略。** `Workflow.run_policy` 归流程所有，随快照固定。两个时间都是 0 到 2,147,483,647 的整数毫秒。`interval_ms=0` 沿用来源节拍，`stop_on_ng=false` 允许检测 NG 后继续执行，`timeout_ms=0` 不限制整次流程。三项与触发入口周期、准入、节点尝试时限、采集超时和循环间隔独立。

旧方案缺少 `run_policy` 时采用上述默认值。全默认时省略此对象，否则三项必须齐全，布尔值和数字不能互换。未知扩展沿用只读保护。整方案复制、流程包及流程副本保留策略，副本仍禁用并解除原触发入口。Group 包导出时清除承载流程的策略，导入时拒绝非默认策略，不改宿主。[方案编解码](../source/infrastructure/solution_codec.cpp) · [原生包](../source/infrastructure/subgraph_package.cpp)

<a id="values"></a>
## 类型、端口和输出

`DataType` 表达 Bool、Int64、Float64、UTF-8 字符串、二进制、版本化 Enum/Record、同元素类型的 List、Optional，以及 Image、几何、掩膜和资源引用。配置值与运行值独立，记录字段、枚举成员及容器元素须符合 Schema。图像缓冲、设备句柄等运行对象由专门服务持有。方案配置保存可以复原的参数和资源引用。

公开输入、输出和参数用各自的稳定 ID。工具声明类型、约束、默认值、必需性以及允许的来源与转换。是否必须配置输入与值类型能否为 Optional 独立声明。固定默认值只在未配置且允许默认时生效。一次性输入按工具许可只覆盖本轮解析，不能变更持久绑定。

输出状态分为 `DataValue`、`NotProduced(reason)` 和 `InvalidOutput(diagnostic)`。有效值包括 0、false、受类型约束的空集合和显式 Optional None。成功提交须提供每个已声明输出槽，必需输出必须有值，非必需输出只能按声明的原因缺失。无效输出使成功提交校验失败。执行状态、检测结果、连接状态和诊断独立。技术成功可以发布业务 NG 和有效测量。[类型定义](../include/visionpro/core/value.hpp) · [工具描述符](../include/visionpro/core/tool_descriptor.hpp) · [输出内容](../include/visionpro/core/tool_output.hpp)

<a id="bindings"></a>
## 绑定与引用

- `Binding` 同时服务于输入端口和可订阅参数。配置从常量、本轮节点输出或系统字段、当前作用域的公开输入、资源引用、版本化全局或局部值中选择。目标元数据约束是否可订阅、可接受来源、基数、转换和缺失原因。多源绑定保留声明顺序。
- 编辑时只检查当前目标是否重复绑定以及该绑定的来源数量、类型和可用性，允许其他草稿字段暂未完成。每个目标最多一条绑定，单来源及集合来源恰好一项，多来源至少一项。删除整条绑定后才可恢复目标默认值。完整方案仍需在激活前通过校验。
- 选择器使用稳定字段 ID 或从零起算的下标。开启 `allow_dynamic_index` 的绑定可使用本轮合法输出、公开输入或全局值提供 Int64 下标。索引来源自身只能走固定路径。已配置映射的列表或下标越界，普通规则报告 `IndexOutOfRange`。工具声明的局部范围容错由对应节点文档规定。追溯记录实际采用的索引、来源、作用域和调用。
- 绑定要求同类型，或使用目标明确接受的转换，例如 T 包装为 Optional<T>。Int64 全域转 Float64 可能丢失精度。数值截断、单位换算和坐标变换使用明确策略并追溯。
- 已配置的来源为 Pending 时仍待定，失败、取消、超时和无效输出保留各自诊断。只有已确定且被目标声明接受的 `NotSelected`、`Disabled` 或允许的不产出原因，才能按声明视为 None 或合并缺项。`allow_bound_none=false` 会拒绝已配置绑定解析出的 None。缺少必需输入时报告 `InputUnavailable`。解析不得回退到上一轮或未配置时的默认值。
- [分支模块](design/integer-branch-node.md)每对起点和目标最多一条控制线。每个直连业务目标对应一个稳定出口。`Route` v2 的 `configured` 区分待补录和合法整数 0。公开映射可单独保留出口。选路结果按参数顺序输出快照内的直连模块编号。
- [条件分支](design/condition-branch-node.md)的规则引用节点内的命名出口。`ControlLink` 保存目标关系。工作流从快照向需要直连目标的工具提供只读的出口、目标节点标识和当轮显示编号。编号只用于结果文本，控制调度仍按出口标识执行。
- 控制连线、数据依赖与包含关系独立表达。绑定验证检查类型、字段、作用域、依赖环及与控制先后的冲突。普通取值和参数预览只读，消费队列或写共享值走显式动作。运行时等待与闭合见[执行契约](design/execution-model.md#control)。

[结构化绑定](../include/visionpro/workflow/binding.hpp) · [校验](../source/workflow/validation.cpp) · [运行解析](../source/workflow/resolver.cpp)

<a id="images"></a>
## 图像、几何与 ROI

`ImageHandle` 发布只读像素，并记录尺寸、步长、深度和通道顺序。拥有者可共享像素。裁剪视图保留根坐标、偏移和存储，逐行借用须确保相应句柄有效。要修改像素，应先取得独立副本。外部缓冲区复用前须完成复制或交接所有权，位深、通道顺序及字节序由适配层解释。图像、显示叠加、采集统计及封包容器分别表达。

`ImageHandle::copy` 和显式 `clone()` 各自建立独立来源。复制句柄、`crop()` 和 `copy_with_pixels()` 保留来源。来源标识只在运行期共享，不持有原图像素，也不写入方案。`operator==` 仍比较存储与视图身份。`shares_origin_with()` 比较来源，`same_geometry_as()` 比较尺寸、当前坐标系、根坐标系及裁剪偏移。相同来源的两块裁剪区域仍可能无法直接叠加。

`ImageFrame::frame` 可选，由资源标识和序列号组成。来源、帧标识和运行调用身份分别校验。来自不同运行或作用域的图像不能因复用缓存而直接叠加。声明直接对齐的派生图必须保留参考图已有的帧标识，规则见[节点图像关系](design/node-common-contract.md#image-geometry)。

涉及图像的工具成功执行时，非图像输出的 `DataValue` 携带本次调用的 `ImageProvenance`，记录根来源、可选帧标识、局部与根坐标系、根图偏移和尺寸。图像工具缺失参考图时保留无法匹配的来源标记。无图像依赖的静态结果无需附加该标记。绑定选择列表元素、记录字段和冻结继承区域时保留来源，供空间结果渲染及 ROI 继承核对。来源不持有像素缓冲区，不参与业务值相等判断，不进入 `ConfigValue` 或方案文件。

图像坐标原点是左上像素中心，x 向右，y 向下。几何内部用浮点坐标与弧度，当前坐标系 +x 朝 +y 为正。物理坐标系另声明原点、轴、单位与手性。整数像素窗口使用左闭右开索引。`Transform2D` 声明方向、单位及有效域，组合和求逆需要可验证的坐标连接。变换使几何不再满足其原模型时，保留原形状与变换，或用明确的近似与栅格化处理。

`Region2D` 可携带区域几何、局部方向、继承、位置修正、排除区域和边界策略。工具声明接受的形状及越界处理。边界可按声明拒绝、求交或在支持时填充，空有效域由节点给出诊断或声明的有效空输出。评估应保留实际采用的区域和变换来源。栅格掩膜另记录像素所有权、有效值规则、尺寸及坐标。合并、互斥、重采样和阈值按工具声明处理，不静默使用包围框或推测对齐。沿用的领域类型及历史标定/类别图的证据可查[历史索引](history/README.md)。

[图像接口](../include/visionpro/core/image.hpp) · [坐标](../include/visionpro/core/coordinate.hpp) · [几何](../include/visionpro/core/geometry.hpp) · [二值化的图形与掩膜](design/image-binarization-node.md)

<a id="shared"></a>
## 模块显示配置

节点布局可包含 `NodePlacement.debug`。其独立版本为 1，两组内容都空时省略，旧方案缺省为空。参数项 `parameters[{id, group, label}]` 引用所属节点的参数 ID，保存组名与可选别名。一个流程最多 32 个非空命名组。显示项 `outputs[{id, include_node_name}]` 引用所属节点的输出 ID，记录展示名称是否带模块名。两种 ID 分别在节点内唯一。未知版本拒绝加载。配置跟随节点布局复制，名称变化不改引用。显示订阅没有业务输出或触发语义。运行值、图像、窗口状态和本机切换规则不写入该字段。[布局读写](../source/infrastructure/solution_codec.cpp) · [形状校验](../source/workflow/model.cpp)

节点的 `NodePlacement.display` 使用 `ModuleDisplayConfig`。布局记录省略 `display` 时使用默认样式。非空记录使用 `version = 2`，包含三个数组。

| 字段 | 记录内容 |
| --- | --- |
| `graphics` | `item` 和 `layer` 表示图层 ID、开关、颜色、透明度和线宽。 |
| `texts` | 图层、模板、字号、坐标、是否追加判定，以及可选的文字和 X/Y 来源。模板内的 `fields` 分别保存插入的占位符与结构化输出引用。 |
| `upstream` | 同一流程和作用域内其他节点的完整输出引用、显示项 ID、开关和可选样式。 |

图形与文字共用唯一 ID 空间，合法但当前界面未识别的 ID 可原样往返。复制、导入和删除节点时处理前项、文字模板字段和文字及坐标来源。业务判定保留在参数绑定中，输出图像的渲染样式保留在 `Node.display_styles`，分类调色板仍为 `class_palette`。

布局含 `threshold_display`、`blob_display`、`condition_display` 或 `upstream_display` 时报告 `UnsupportedSolutionContent`，不迁移、不覆盖原文件。显示版本独立于方案与工具配置版本。已有的二值化、输出图像工具版本迁移继续适用。[模型校验](../source/workflow/model.cpp) · [读写](../source/infrastructure/solution_codec.cpp)

## 变量、队列和工具状态

| 数据 | 归属与寿命 | 可见性与变更 |
| --- | --- | --- |
| 全局变量 | 方案会话。初始化为定义中的初值。 | 成功更新推进版本并记录写入来源。普通绑定按捕获视图读取。显式读写可查当前值，批量读取保持顺序，批量写入先校验整组。线程安全无法保证多个值属于同一工件。 |
| 流程和 Group 局部变量 | 流程轮次或 Group 调用各自初始化。 | 只在直接所属作用域可见，按已声明的结果写入规则更新。 |
| 节点输出到变量 | `result_variables` 保存输出 ID、范围和目标变量 ID。 | 输出与目标类型相同或可包装为 Optional。只有本轮最终提交的有效输出更新目标，过滤、取消和失败保持原值。已由节点显式写入的同一目标不能同时作为其结果映射。 |
| 队列 | 会话有界 FIFO。每条消息含类型化完整载荷、会话内序号、消息 ID、工件关联与来源。 | 显式收发消耗消息，满载、缺项、批量、消费者及取消规则由队列定义。组合接收在各队列均满足条件时整组交付。观察队列不会消费消息。 |
| 业务汇合 | 同一命名服务按批次与 `CorrelationId` 暂存字段。 | 齐备后发布一次完整 Record，重复字段保留首次值。迟到、缺项、过期和容量各自可观测，批次切换结束旧批次配对。 |
| 工具内部状态 | `Invocation`、`WorkflowRun` 或 `SolutionSession`。按兼容性确定代次。 | 工具声明初值、并发策略、修改时机和显式重置许可。初始化在状态域执行，已退出域不再授予新访问。活动租约保持至物理退出。 |

配置发布保留兼容的单元及状态代次。状态域、版本、类型和初值变化时遵循相应兼容规则。旧轮保持旧视图。正常保存仅记录定义、策略和初始值。持久化当前值若将来需要，应设计显式操作。运行时消息、累积状态和句柄不可作为保存方案的隐式副产物。

[共享数据](../include/visionpro/core/shared_data.hpp) · [状态与队列定义](../include/visionpro/core/state.hpp) · [业务汇合](../include/visionpro/core/correlation_join.hpp)

<a id="resources"></a>
## 资源和文件

**本地图像。** `embed_images` 关闭时，清单只保留 `import_paths` 字符串列表作路径提示，重开不恢复源资源或勾选。开启时，按导入顺序保存原件、文件名和摘要，单节点最多 120 张。手工清单与订阅目录分别存储。共享资源有其他消费者时，对存图节点单独分配副本。保存成功后，磁盘投影与当前仍可编辑的清单分开管理。指定项请求携带节点、资源或目录、配置位置及文件版本，随调用传递，不写入方案。[实现](../source/infrastructure/solution_images.cpp)

**相机编号。** 全局相机用 `ResourceId` 表达内部引用，在资源定义上另存唯一的 `camera_id`（无符号 32 位）。[编号分配](../source/workflow/model.cpp)保留已有编号，新建从 1 起找未用正整数。列表、图像源和字节型连接或掉线响应都解析同一编号。换机、重排、改名及另存保持编号。独立复制重映射内部引用并保留编号。运行中的连接、句柄、帧和调试草稿均不落盘。

**采集卡相机表单。** [方案清单](../source/infrastructure/solution_codec.cpp)的可选根字段 `frame_grabber_cameras` 使用独立版本 `version = 1`，有序数组 `items` 对应 [Solution.frame_grabber_cameras](../include/visionpro/workflow/model.hpp)。空列表省略，旧清单缺少此字段时按空列表读取。每项的 `id` 是独立的 `FrameGrabberCameraId`，`camera_id` 与全局相机共享唯一编号。旧全局相机补号时避开表单已用编号。`name` 保存名称，`order` 保存从零开始的混排位置，各项按位置严格递增。`file` 为可选的 `ResourcePath`，沿用方案目录、命名根和绝对路径三种基准。

| `type` | 配置文件 | `config` 中的可编辑项 |
| --- | --- | --- |
| `hkr` | `.hcf` | 宽高、触发开关、触发源和触发选择器 |
| `dalsa` | `.ccf` | 缓存张数 |
| `matrox` | `.dcf` | 帧率、曝光时间（微秒）、增益和增益模式 |

[本地编辑范围](../include/visionpro/workflow/frame_grabber_limits.hpp)沿用原型。HKR 宽高各 1～131072，Dalsa 缓存 1～10000 张，Matrox 帧率 0.1～100000、曝光时间 1～10000000 微秒、增益 0～100。这些边界仅用于表单和文件校验，不代表设备能力。

可选项未填写时写入 `null`，保留显式零值。配置文件只保存引用，文件缺失时仍可重开表单。[另存](../source/infrastructure/solution_transfer.cpp)保留标识和文件指向，[独立复制](../source/workflow/copy.cpp)生成新的内部配置 ID，保留列表编号、顺序和参数。未知版本、未知卡类型或非法配置拒绝加载，未知成员触发原文件只读保护。表单不生成设备资源，不触发设备迁移。[执行快照](../source/workflow/snapshot.cpp)排除表单，图像源、通信和触发均无法引用这些条目。

**相机触发关联。** 直接关联保留图像源的 `Camera / Acquire` 设置和相机资源引用。有效采集模式由设备统一设置提供，旧配置可保留可识别的本地模式和超时。硬触发的 `External` 入口、`CameraTriggerBinding`、帧号和图像输入、组内转发、`Delivered` 绑定与同机候选只在[执行副本](../source/infrastructure/camera_trigger_route.cpp)中派生。已有合法 `Delivered` 入口按原配置保留。运行中的订阅、待交付图像、超时计时和连接代次均不落盘。

新建关联无需保存 `camera_trigger_routes`。历史清单保留原始字段，按资源和流程 ID 校验引用，重复、悬空或采集设置冲突会产生诊断。执行优先级由 `Solution.workflows` 中的相对顺序决定。旧列表与当前顺序或候选集合不同时，加载诊断标明相机。独立复制仍重映射旧引用。缺少旧列表本身不构成设备迁移冲突。[迁移](../source/infrastructure/camera_migration.cpp) · [复制](../source/workflow/copy.cpp)

**实时相机参数。** 沿用既有 `CameraBaseSettings` 和 `CameraProfile`，不增加文件版本。宽高、像素格式、帧率、曝光、增益和插值使用专有字段，扩展设置以属性键和类型化值保存。单次自动调节成功后存实测固定值。收藏仅存有序分组和键，加载用户集记录布尔策略。属性目录、访问权限、动态读数及保存用户集的命令均不落盘。

**相机类别和设备控制。** [CameraProfile](../include/visionpro/infrastructure/camera_profile.hpp) 使用 `category` 区分面阵、智能和线阵，缺省为面阵。非默认类别或已有设备控制设置时，[相机编码器](../source/infrastructure/camera_profile_codec.cpp)写入 `visionpro.camera.device` v8，内嵌 `visionpro.camera.profile` v2。其余设置仍使用原有版本。方案文件与 `device_format_version` 保持原版本。旧版 `settings` 中缺少线路归属的值原样保留，不能推定为当前选择的线路。

`controls.lines` 按唯一的设备线路标识存储模式、输出源和反相设置。全局有效电平 `active_high` 与归属线路 `active_line` 同时设置或同时留空。单个全局光源保存使能、模式、延迟、持续时间和提前点亮时间，时间单位为微秒。切换类别保留已有设置，实际写入依赖设备能力和访问权限，无法确定单个光源时不下发。未设置、显式关闭和零值各自保留。临时线路选择、手动输出命令和瞬态状态均不随新设置保存。

**兼容规则。** 无版本和 v2 读取时先保留全部旧字节型相机通知的编号，包括停用规则、0 和 4294967295。PLC 的占位值不占号，未声明的按资源顺序补齐。一机多号、多机同号、v3 缺号或未知版本均拒绝加载。v3 相机通知只存内部引用，不再保存可独立编辑的 `wire_id`。流程响应仍用原编号，PLC 仍按地址写类型化值。`.vpcomm` 维持 v2，导出保留旧读取器需要的派生值，导入按目标相机解析。另存有来源目录的方案时，将相对 CTI 路径转成指向原生产者的绝对路径。

| 资源 | 读取及身份 |
| --- | --- |
| 托管资源 | 方案目录中的版本化文件，记录修订和 SHA-256。显式嵌入产生托管副本。 |
| 外部文件 | 明确以方案目录、命名根或绝对路径定位，路径使用 UTF-8。可记录期望摘要。`SnapshotLocked` 固定读取内容，`PerInvocation` 在声明的调用时机重新读取。 |
| 目录和文件序列 | 声明选择、排序、推进、循环和缺项策略。当前位置属于运行期。显式随包文件按记录的摘要校验。 |
| 设备 | 方案资源 ID 引用适配器和配置，独占槽持有到实际退出。设备启用、访问权限和会话路径见[设备管理](design/device-management.md)。 |
| 输出路径 | 保存目录基准、命名、覆盖与容量策略。外部写出属于独立动作。 |

显式图像清单的起点、勾选和原始文件名均按原条目编号，重复路径可有不同名称。外部文件采用 `Skip` 时，从起点起向后找可用的勾选项，到末尾回到首个可用项。勾选项都缺失时报告 `InputUnavailable`，超出原清单范围才报告 `IndexOutOfRange`。内嵌文件逐项校验摘要，不按缺图跳过。目录订阅按实时文件名匹配。[序列回归](../tests/app/image_sequence_skip.py)

配置引用可带要求的资源种类与修订。路径不能隐式按进程工作目录解析。方案资源管理和绑定侧的能力报错应能定位到资源和调用位置。[资源定义](../include/visionpro/core/resource.hpp) · [文件提供方](../source/infrastructure/file_resources.cpp)

图像归档以单个包为解包单位。所有成员通过校验并完成暂存后才发布，已有同名文件保持不变。发布失败时撤回该包本次新增的文件并清理暂存项。批量解包在首个失败包处停止，保留已完成的包，诊断列出成功与失败包名。[归档实现](../source/infrastructure/image_package.cpp)

<a id="persistence"></a>
## 加载、迁移、传输和保存

| 版本边界 | 现行记录 |
| --- | --- |
| 方案清单 | `format_version` 支持 1 与 2。方案图使用 2，旧单流程格式保有其原有语义。 |
| 方案设备 | 有全局相机的清单写入 `device_format_version: 3`，仅有非相机设备的清单仍写入 v2。缺少标记的旧设备内容进入离线迁移草稿。 |
| 通信配置包 | 独立 `.vpcomm` 格式，写入版本 2。导入时核对设备、协议、地址与依赖，冲突需确认。 |
| 流程和 Group 子图包 | `subgraph.json` 使用版本 1，包含公开 Schema、内部关系、随包资源摘要和宿主依赖。指定 `SubgraphKind` 的导入在解码后、复制资产前核对种类。 |
| 工具和领域类型 | 工具配置版本、端口 Enum/Record 的 Schema 版本分别由对应工具与类型维护。 |

加载时分别判断能否读取编辑、是否可无损保存、实际请求能否执行。可以识别的旧图像配置由迁移规则转换。退役工具保留可解码的配置和引用，相关执行范围可能报告 `UnknownTool`。未知结构影响无损保存时保护原文件。无效清单、格式版本不支持或资源不可读按实际加载诊断处理。新版保存不替用户确认旧设备冲突。迁移后仍须按选定目标范围判断可执行性。[加载和保存接口](../include/visionpro/infrastructure/solution_file.hpp) · [格式编解码](../source/infrastructure/solution_codec.cpp) · [设备迁移](../source/infrastructure/device_migration.cpp)

同方案内的 `clone_workflow` 仅复制目标流程和对应布局，按新的自有身份重映射内部引用，校验宿主共享依赖。返回的副本默认禁用，清除流程触发入口，不改变宿主编排。编辑器在接受草稿前检查公开接口和硬触发接收者。

桌面导入使用 `SubgraphImportOptions::defer_publication`，在草稿接纳完整结果后调用 `confirm_publication()`。未接纳的结果释放时仅回滚本次新增的文件和目录。已接纳的资源供撤销和重做使用。默认同步调用仍在成功返回前确认发布。

`OutputPathResource` 的 `naming`、`stem`、`extension`、`overwrite` 继续参与校验和方案读写。输出图像节点从资源租约获取目录及容量，前缀、后缀和格式按节点参数确定，项目归档策略仍可接管输出位置。旧 Blob 记录类型继续用于输出图像的 `bounds` 和 `centroids` 端口，旧布局的 `class_palette` 在保存、复制和子图导入时保留。

另存可以保留配置身份，迁移方案内的已引用资产并保持外部指向。独立复制生成新身份，同时映射通信事件的来源设备、目标流程和可选节点，以及模拟控制器的判定来源。流程级动作保持节点为空，节点与流程不匹配时拒绝写入并定位事件和目标。子图导入按稳定身份、类型及宿主依赖匹配，无法满足的依赖显式重绑或报错。同名对象不能据此自动成为绑定目标。[方案传输](../source/infrastructure/solution_transfer.cpp) · [子图包](../source/infrastructure/subgraph_package.cpp) · [通信配置包](../source/infrastructure/communication_package.cpp)

保存先校验可编码性及来源基线，再发布目标文件系统中的资源和清单。提交前失败保留有效清单与旧资源。清单提交后的过时资源清理失败单独报告。协作保存者依据同一协议保护基线检查至发布的窗口。外部不协作写入只按实现能检测的条件报告，不能承诺防止所有竞争。配置能无损保存与运行范围满足所有输入，是独立的检查。[保存事务](../source/infrastructure/solution_save.cpp)

<a id="diagnostics"></a>
## 诊断与来源

**软触发取帧超时。** 设备确认软件发令成功后，等待本轮新帧达到采集时限，首条 `SourceTimedOut` 诊断携带 `software_trigger_timeout`、相机身份与有效超时。图像源本次调用的 `NodeResult` 记录 `TimedOut` 和 `NG`，所有输出均无本轮有效值。校验同时要求图像源工具、流程、节点和调用身份匹配。普通超时、发令失败、断线和取消不能据此构造 NG。技术成功的检测 NG 仍能保留有效输出。[结果校验](../source/workflow/run.cpp) · [结果存储](../source/workflow/result_store.cpp)

诊断记录稳定错误码、类别、严重度和结构化位置，必要时定位到方案、流程、工具、字段或索引、资源、控制边和调用。外部错误保留提供方、操作、原始状态域、错误码及映射状态。未映射错误不能猜测为成功。技术失败、业务 NG 和资源连接状态分开报告。效果未知时记录逻辑操作键，调度及其副作用见[执行契约](design/execution-model.md#effects)。[诊断类型](../include/visionpro/core/diagnostic.hpp)
