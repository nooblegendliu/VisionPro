# VisionPro 架构

VisionPro 将算法、流程执行和设备访问装配为可由桌面和 CLI 共用的服务。桌面通过适配层编辑方案并观察活动会话。CLI 可以直接从磁盘打开方案并执行。配置和输出的稳定语义见[数据模型](data-model.md)，能力与验收状态见[项目状态](status.md)。

<a id="modules"></a>
## 模块职责与依赖

下表沿构建依赖自底向上。源目录按职责命名，内部辅助目标和第三方链接以各目录的 CMake 文件为准。

| 模块 | 负责 | 主要依赖 |
| --- | --- | --- |
| core | 稳定身份、类型、图像与几何值、诊断、工具描述符、调用、输出、状态、资源及共享数据接口。 | C++ 标准库和平台基础能力。 |
| workflow | 方案、流程和配置快照。关系校验、计划、准入和运行。状态域、结果仓库、会话与触发控制。 | core。通过接口由宿主提供资源和外部服务。 |
| infrastructure | 清单编码与文件事务、文件资源与图像归档、设备管理、适配器和通信。 | workflow。平台、JSON 和可选 MVS 依赖在该层集中。 |
| tools | 具体节点及其参数、算法和执行实例。公共图像、ROI 和通信辅助实现供多个节点复用。 | core 及所需的基础设施和辅助目标。OpenCV 视觉目标只在相应构建中编译。 |
| ui | Qt Widgets 桌面、QtNodes 画布适配、编辑、设备管理交互、运行控制和结果呈现。 | workflow、infrastructure、工具能力和 Qt。 |
| app | 无界面参数解析、应用装配、生命周期和运行报告。桌面二进制的启动入口位于 ui。 | 正式工具目录和基础设施。桌面另链接 ui。 |

核心和执行模块不依赖 Qt Widgets、QtNodes 或具体设备 SDK。QtNodes 的图层映射 VisionPro 稳定身份，画布位置和显示顺序保存在布局中。流程控制、端口绑定和 Group 包含由领域模型分别表达，QtNodes 不参与执行调度。[core 构建](../source/core/CMakeLists.txt) · [workflow 构建](../source/workflow/CMakeLists.txt) · [infrastructure 构建](../source/infrastructure/CMakeLists.txt) · [tools 构建](../source/tools/CMakeLists.txt) · [ui 构建](../source/ui/CMakeLists.txt) · [app 构建](../source/app/CMakeLists.txt)

<a id="composition"></a>
## 模块配置

工具通过 `ToolDescriptor` 定义类型、约束、默认值、可绑定来源及结构参数。`specialize_tool` 根据当前配置给出有效端口和字段。UI 的 [ModuleEditorRegistry](../source/ui/module_config.cpp) 按工具类型和配置版本选择页面、专用编辑器、初始化与调试策略。普通工具可以直接使用描述符生成表单。算法和无界面校验均可独立于该注册表运行。

[属性编辑器](../source/ui/editor_inspector.cpp)把变更提交到草稿与同一个撤销栈。[模块预览](../source/ui/module_preview.cpp)读取指定调用，使用与工作台相同的图像通道和叠加规则。[显示定义](../source/ui/module_display.cpp)提供各模块的可用图层及初始样式，用户修改写入 [布局显示配置](data-model.md#模块显示配置)。

## 正式产品装配

桌面和 CLI 调用同一个 `make_production_tool_registry()`。目录目标声明工具描述符、配置构建能力及实例工厂，节点目标实现执行。由 `VISIONPRO_WITH_OPENCV` 控制的工具通过独立目标接入。Group、循环与方案编排属于流程结构。设备服务及模拟适配器由会话和基础设施管理，测试可以装配自己的工具和宿主。正式产品目录见[能力总览](status.md)。[正式目录](../source/app/production_tool_catalog.cpp) · [注册表](../include/visionpro/core/tool_registry.hpp)

<a id="lifecycle"></a>
## 从编辑或磁盘加载到运行

1. 桌面以可编辑草稿保存节点、绑定、控制关系和资源引用。保存通过方案文档接口校验并提交到磁盘。运行通过会话入口发布已校验的配置。CLI 将磁盘方案解析为同一种领域模型和资源上下文。
2. `ConfigSnapshot` 固定方案和描述符。运行入口把显式输入与触发来源交给 `RunRequest` 或方案轮次。引擎从目标范围构建执行计划，以目标流程的策略争取准入名额。在途调用持有对应快照及资源提供方。
3. `WorkflowEngine` 运行该轮节点，`WorkflowSession` 管理已发布配置和会话寿命，方案协调器根据子流程完成推进后继。节点从解析后的参数和输入工作，经受控接口使用状态、资源或外部服务。
4. 结果仓库提交带运行及调用身份的结果。桌面从句柄读取实际运行状态、历史和绑定来源，CLI 通过报表投影同一语义。图像显示和观察节奏由各宿主负责。

实际准入、取消、方案切换和设备激活的前后关系见[执行契约](design/execution-model.md)。草稿与运行页面的操作见[工作台设计](design/workbench.md)。[方案加载](../source/infrastructure/solution_file.cpp) · [会话](../include/visionpro/workflow/workflow_session.hpp) · [CLI 装配](../source/app/main.cpp) · [桌面运行](../source/ui/run_controller.cpp)

<a id="ownership"></a>
## 所有权与平台边界

- 编辑侧拥有草稿和撤销历史。会话侧拥有活动配置、共享变量、队列和工具状态代次。发布可保留兼容状态，已受理调用仍使用原有代次、资源和数据。文件保存、运行和外部动作各自有独立的成功边界。
- 基础设施拥有方案目录和文件来源。资源提供方把声明解析成当前调用所需的文件视图或设备租约。方案设备管理器负责已安装配置的物理连接、监控和停用。临时操作与退出时机按[设备管理](design/device-management.md)记录。
- 图像在发布后以只读像素共享。适配层处理步长、缓冲区、通道顺序和外部格式。节点结果与桌面渲染、颜色样式及布局分别持有。回看已取得的图像需要明确所有权。
- Qt 控件仅在 GUI 线程访问。耗时执行、磁盘及设备访问通过工作线程和会话边界交付。显示通知允许合并，领域完成由运行句柄追踪。迟到事件按会话和运行身份隔离。
- 平台设备和外部 SDK 采用适配器。原始状态保留错误域及原码，管理操作的线程限制、能力查询和退出静默条件在适配层处置。设备 SDK 的能力独立于可选 VisionMaster 算法后端。

资源、清单及版本见[持久化](data-model.md#persistence)，历史分层设计、S2–S6 的落地过程和早期评审见[历史索引](history/README.md)。
