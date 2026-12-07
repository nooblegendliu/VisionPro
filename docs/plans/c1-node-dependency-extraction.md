# VisionPro C1：新旧节点依赖解耦执行方案

> **交给 Codex 的任务**：在保留现有功能、旧节点、旧方案与现有测试的前提下，提取正式节点正在复用的公共能力和兼容数据契约，拆开混合编译与注册依赖，使正式节点集合能够独立构建、链接并执行。本轮不删除旧节点，不进行大范围样例或文档清理。
>
> **分析日期**：2026-12-07（UTC+8）\
> **仓库**：`nooblegendliu/VisionPro`\
> **开发分支**：`codex/solution-orchestration`\
> **检查基线**：`bef3651213a929d1f8284f5da20f9fe99f41f50d`\
> **文档性质**：基于上述提交的源码、CMake、注册和测试审查制定的实施计划；不是已完成的重构或测试报告。

---

> **评审修订（2026-12-07）**　本轮保留旧节点、旧方案和现有测试。执行时只跑下述关键验证。构建与运行结果另记入仓库验收文档。

## 0. 执行指令与范围边界

### 0.1 必须先读

读取仓库根 `AGENTS.md`、目标路径下实际存在的局部规则，以及本文引用的相关实现。执行前检查当前分支、HEAD、工作区和子模块状态。不得覆盖其他人的未提交修改。

如果 HEAD 与本文基线不同，先重新搜索本文列出的符号、调用点、源文件归属与注册集合，记录差异后适配实施。**不要为了匹配本文回退分支，不要执行 `reset --hard`、`clean -fdx` 或覆盖用户修改。** 已经完成的提取步骤只验证，不重复实现。

本轮采取“先补边界证据，再移动现有实现”的方式。每个阶段完成相应检查后再继续。环境缺失时可完成可验证的静态修改，但必须逐项标明未验证内容；不得把未执行的 Windows、网络或 GUI 测试写成通过。

### 0.2 本轮必须达成

1. 正式发送节点不再依赖旧通信节点实现文件或旧注册入口。
2. 正式图像源和视觉预览直接使用公共解码。旧读图与预览使用提取后的原点校验。正式图像源沿用自己的原点校验，保证原有诊断不变。
3. 公共 ROI 能力、校验和结果数据契约不再定义在混合视觉注册文件中。
4. 正式二值化的描述符不再隐藏在混合注册文件的匿名命名空间中。
5. 正式输出图像仍能识别旧 Blob 记录，但只依赖提取后的数据契约，不依赖旧 Blob 工具实现或注册。
6. 正式节点集合有独立装配入口、独立链接测试和可审计的 CMake 依赖闭包。
7. 现有完整注册表、CLI、GUI、开发目录、旧节点与旧测试保持功能兼容。

### 0.3 本轮明确不做

- 不删除 Experimental、Demo 节点、旧工厂、旧注册项及其现有测试。
- 不将 `make_tool_registry()` 改成仅返回正式节点。
- 不删除标准／开发目录切换，不调整工具成熟度。
- 不修改 `source/ui/main.cpp` 的默认 Demo 文档，也不删除 `canvas_example.*`。它们属于后续旧节点退役前必须处理的产品入口，不是本轮正式节点能力提取的必要改动。
- 不改写或删除 `samples/s4`、`samples/s6-*`、现有正式样例。
- 不删除迁移器、旧 Schema、旧字段、旧枚举值或旧结果显示兼容路径。
- 不新增通信协议、接收节点、算法或业务功能；不升级 Qt、OpenCV、MVS、CMake 要求。
- 不重写线程模型、取消模型、错误处理策略、ROI 数学算法或图像像素转换逻辑。
- 不把整个旧工具库搬到一个名叫 `common` 的目录后宣称解耦。
- 不以关闭测试、降低断言、注册空壳工厂或自动替换旧类型来消除失败。

### 0.4 术语

本文的“旧节点”包括本轮计划后续退役的实验／演示节点，以及已经被新图像源替代但仍有实现用于测试的旧采集工具。

本文的“兼容数据契约”是需要继续读取的类型、Schema 与字段定义。它可以保留历史名称，但不能包含旧节点工厂、注册、执行、副作用或对旧工具库的链接依赖。

“独立”不是指不依赖 `core`、`workflow`、`infrastructure` 或 OpenCV，而是指正式节点依赖闭包中不存在旧节点的实现和混合注册目标。

---

## 1. 已核实的依赖问题

| 编号 | 当前依赖 | 已核实的源码位置 | 本轮处理 |
|---|---|---|---|
| D1 | 正式发送调用旧通信文件中的公共异步执行器 | `send_data.cpp` → `communication_tools.hpp/.cpp` → `start_communication_worker()` | 提取执行器，正式与旧通信节点共同依赖它 |
| D2 | 正式图像源复用旧读图节点中的解码 | `image_source.cpp` → `vision/read_file.hpp/.cpp` → `FileImageDecodeMode`、`decode_file_image()` | 提取文件图像解码，保留旧 ReadFile 包装 |
| D3 | 视觉预览同样经过旧读图头和混合视觉头 | `source/app/visual_preview.cpp` → `vision/read_file.hpp`、`vision/vision_tools.hpp` | 改为直接依赖中立的解码、原点校验与 ROI 接口 |
| D4 | ROI 公共声明／实现位于混合注册文件 | `vision_tools.hpp/.cpp` 定义 `vision_region_capabilities()`、`validate_region_support()`；`roi.cpp` 包含该混合头 | 提取区域支持契约，反向供新旧工具复用 |
| D5 | 图像原点校验位于混合注册文件 | `vision_tools.cpp::validate_file_frame_origin()` | 提取轻量图像原点契约，不引入节点注册 |
| D6 | 正式二值化描述符与旧视觉描述符混合 | `vision_tools.cpp` 内的 `threshold_descriptor()` | 提取正式描述符到自身模型文件 |
| D7 | 正式输出图像依赖旧 Blob 的数据类型工厂 | `image_output_model.cpp` 调用 `blob_component_type()`；定义位于 `vision_tools.cpp` | 提取旧 Blob 数据契约，保留类型身份，不保留执行依赖 |
| D8 | 正式 Blob 的结果类型声明仍通过混合头暴露 | `vision_tools.hpp` 声明 `blob_analysis_item_type()`；定义已在 `blob_analysis_model.cpp` | 将声明移入正式结果契约头，不重复实现 |
| D9 | 新旧逻辑节点由同一旧聚合函数装配 | `logic_tools.cpp::logic_registrations()` 同时调用三个正式逻辑注册函数 | 新增正式装配路径，保留旧聚合入口兼容 |
| D10 | 静态库同时包含新旧源文件 | `source/tools/CMakeLists.txt` 的 camera、communication、logic、vision 目标 | 按源文件所有权拆开目标，建立独立生产依赖闭包 |

补充事实：

- 当前 `visionpro_camera_tools` 在开启 OpenCV 时链接完整 `visionpro_vision_tools`，并非只链接图像解码。
- 当前 `visionpro_vision_tools` 又链接 `visionpro_logic_tools`。仅换一个头文件不会解除这种目标级依赖。
- `source/app/CMakeLists.txt` 中的 `visionpro_visual_preview` 直接链接整个视觉工具库，也应同步调整。
- `image_output_render.cpp` 经 `vision_tools.hpp` 获得正式 Blob 结果类型。输出图像的旧 `bounds`／`centroids` 端口与新 `blob_*` 端口都要保留。
- 公共像素库 `visionpro_image_pixels` 已独立存在，应复用，不要重复创建一套通道转换库。

上述结论不等于全仓所有间接引用已经穷尽。C1.0 必须补全实际调用闭包，尤其是预览、UI、测试、序列化／迁移与源文件所在的静态库。

---

## 2. 不得改变的契约

### 2.1 注册与版本

本基线的 `tests/app/tool_catalog_tests.cpp` 明确检查：

| 构建 | 完整注册数 | 正式工具数 |
|---|---:|---:|
| OpenCV ON | 46 | 8 |
| OpenCV OFF | 35 | 5 |

GUI 开关不应决定这些核心工具的注册集合。`Group`／`Loop` 是结构入口，不计入上述工具数。

如果执行时分支已有新提交，以执行前捕获的真实集合为基线；不要机械把新节点删到 46／35。对于本文固定提交，不能通过更改这两个数量断言来容纳遗漏的旧注册。

正式工具集合：

```text
所有构建：
visionpro.image.source
visionpro.logic.condition_detection
visionpro.logic.branch
visionpro.logic.format
visionpro.communication.send_data

OpenCV ON 追加：
visionpro.image.output
visionpro.image.threshold
visionpro.locate.blob_analysis
```

完整注册表中当前不注册的 `visionpro.image.read_file`、`visionpro.camera.acquire`、`visionpro.camera.frame` 不得在此轮意外重新加入。它们的旧实现／测试与加载迁移是否存在，是另一件事。

不得修改 ToolTypeId、配置版本、Schema ID／版本、端口 ID、枚举成员、参数默认值、约束、缺值政策、状态政策、资源槽、显示项和执行副作用／重试声明。尤其注意：本基线测试已经要求二值化配置版本为 **3**、输出图像配置版本为 **2**。不要根据旧文档中的 v1 表述把它们改回去。

### 2.2 行为与生命周期

- 发送数据的原始 TCP 正文与旧工具的长度帧协议维持各自行为。
- 不增加自动重试，不改变 `ExternalEffectUnknown`、取消、超时和 operation key 的归属。
- 保留异步控制注册、线程启动失败、完成被拒后的处理以及 `mark_exited()` 的既有顺序。
- 不借“公共线程执行器”提取之机改成另一个线程池或不同的退出模型。
- 图像解码保持 Gray8／Native8 的原有格式、通道、错误边界、坐标与图像所有权。
- ROI 校验保持当前相似／仿射变换、掩膜采样、屏蔽区、空区域与错误定位语义。
- 结果订阅和预览仍按选定运行身份读取，不能引入跨轮缓存兜底。
- 历史回看、草稿预览不得触发发送、变量写入、队列消费或相机采集。

### 2.3 旧数据契约例外

`blob_component_type()` 的旧记录身份必须原样保留：

```text
visionpro.image.blob.bounds v1
  origin: Point2D
  width: Int64
  height: Int64

visionpro.image.blob.component v1
  area_pixels: Int64
  centroid: Point2D
  bounds: 上述 bounds 记录
```

上表按构造实参列示。DataType::record 按 FieldId 排序后对外暴露字段，序列化采用同一顺序。bounds 实际为 height、origin、width，component 实际为 area_pixels、bounds、centroid。按 ID、类型与实际持久化顺序验证，保持返回签名和 core 排序不变。提取代码位置不意味着更改上述字符串。仅为“去旧名字”而重命名会破坏类型化绑定和持久化兼容。

同理，现有公共几何记录中的历史 Schema 名称、二值化 Legacy 模式、旧图像输出迁移和旧采集类型迁移不属于本轮删除对象。

---

## 3. 目标依赖结构

### 3.1 必须满足的方向

```text
正式装配入口 ───────────────→ 正式节点实现
                                   │
完整装配入口 → 旧聚合/旧节点 ────────┼──→ 公共运行/视觉能力
                    │              │       │
                    └──────────────┘       └→ core / workflow / infrastructure / 可选 OpenCV

允许：旧聚合入口引用正式注册函数，维持原有完整目录。
禁止：正式节点或公共能力反向引用旧节点、旧工厂、旧注册入口。
```

图中的旧聚合对正式注册的引用，仅用于保留本轮完整装配行为，不代表公共层可以依赖正式或旧聚合。

### 3.2 建议新增的边界文件

以下是**拟新增路径**，不是声称仓库已存在这些文件。实施时若已有等价中立文件，优先复用并在验收说明中记录最终路径。

| 新文件 | 拥有的能力 | 主要调用方 |
|---|---|---|
| `source/tools/communication_worker.hpp/.cpp` | `CommunicationOperation`、`start_communication_worker()` 及其私有控制／运行辅助 | `send_data.cpp`、旧 `communication_tools.cpp` |
| `source/tools/vision/image_file_decode.hpp/.cpp` | `FileImageDecodeMode`、`decode_file_image()` | 图像源、旧 ReadFile、视觉预览、解码测试 |
| `source/tools/vision/image_origin_contract.hpp/.cpp` | `validate_file_frame_origin()` | 旧 ReadFile、视觉预览和检出的实际调用方 |
| `source/tools/vision/region_support.hpp/.cpp` | `vision_region_capabilities()`、`validate_region_support()` | ROI 求值、正式／旧视觉描述符及预览 |
| `source/tools/vision/blob_component_contract.hpp/.cpp` | 旧 `blob_component_type()` 的纯类型构造 | 输出图像、旧 Blob、旧取项／相关测试 |
| `source/tools/vision/threshold_model.cpp` | 正式 `threshold_descriptor()` 及其专用构造辅助 | 正式装配、旧视觉聚合 |
| `source/tools/vision/blob_analysis_result_contract.hpp` | `blob_analysis_item_type()` 的轻量声明 | 输出图像和其他新结果消费者 |
| `source/app/production_tool_catalog.hpp/.cpp` | 仅正式工具的直接注册装配 | 独立依赖测试，后续产品切换 |

优先保留原函数名称、签名和命名空间，降低调用点变化。不要把工具层代码不加判断地搬入 `core`；不要为了这一轮引入公共 SDK、插件 ABI 或泛用依赖注入框架。

`blob_analysis_item_type()` 的定义目前已经在正式 `blob_analysis_model.cpp`，本轮可只移声明；新旧消费者都直接包含正式契约头。没有必要复制定义或重新创建另一种 BlobItem。

### 3.3 建议的 CMake 目标

为了让目标具有独立链接证据，建议使用以下拆分。目标名称可根据仓库约定微调，但以下依赖隔离结果必须成立。

| 目标 | 源文件职责 | 允许依赖 |
|---|---|---|
| `visionpro_communication_runtime` | `communication_worker.cpp` | core、构建选项、Threads；不含旧通信工厂 |
| `visionpro_image_pixels`（已有） | 现有通道转换／拼接代码 | 保持现状 |
| `visionpro_vision_support`（OpenCV ON） | 文件解码、原点校验、ROI 支持／求值／掩膜、OpenCV 桥接、几何结果辅助、分割 ROI 辅助、旧 Blob 数据契约 | core、workflow／infrastructure 的实际公共需要、OpenCV；不能链接产品或旧工具聚合 |
| `visionpro_product_tools` | 八个正式节点的实现；视觉文件按 OpenCV 条件添加 | 上述公共目标、core、workflow／infrastructure；不能链接旧工具库 |
| `visionpro_product_catalog` | `production_tool_catalog.cpp` | core、`visionpro_product_tools` |
| 现有旧工具／聚合目标 | 仅保留旧实现、旧描述符、聚合入口 | 公共目标；聚合确有需要时单向链接 `visionpro_product_tools` |
| `visionpro_app_tools`（已有） | 完整注册表和原有分类 | 保持完整装配语义，允许继续聚合新旧目标 |

说明：

1. `visionpro_vision_support` 是已有视觉辅助的编译边界，不是新算法框架。`roi.*`、`roi_mask.*`、`opencv_image.*`、`region_geometry.*`、`segmentation_roi.*` 可继续保留当前物理路径，只调整源文件归属和必要头文件。
2. 每个非 inline 函数必须只有一个定义；本轮移动的每个正式或公共实现 `.cpp` 只能归属一个实际编译的库目标。旧聚合通过链接复用，不要把同一 `.cpp` 同时添加到新旧两个库。
3. 现有 `visionpro_camera_tools`、`visionpro_communication_tools`、`visionpro_logic_tools`、`visionpro_vision_tools` 可以保留名称与聚合角色。其余调用方暂时仍可链接它们。
4. 正式源文件必须从原混合目标的源列表移出。只增加新目标、却在原目标中仍编译同一实现，不合格。
5. `source/app/visual_preview.cpp` 不得再链接旧视觉聚合来取得公共辅助。直接链接公共视觉支持；确实调用正式结果能力时再直接链接正式节点目标。
6. 正式工具目标在 OpenCV OFF 时不包含视觉支持目标、OpenCV 头或视觉源文件；五个非视觉正式注册继续可用。
7. 完整 GUI／CLI 本轮仍链接完整目录，不要求它们的依赖闭包已经消除旧节点。独立性由新增的正式装配与独立可执行测试证明。
8. 保留 Windows、OpenCV、GDI、Threads、JSON 等实际依赖的正确归属和编译宏。不要依赖另一个聚合库偶然传递头文件路径或系统库。

> 静态库的 `PRIVATE` 链接不等于消费者完全不会涉及该依赖。检查实际链接闭包，不能把 `PUBLIC` 改为 `PRIVATE` 就声称解耦。也不能仅验证静态归档生成成功：必须链接独立可执行程序。[R18]

---

## 4. 分阶段执行

## C1.0：捕获基线与依赖审计

### 操作

1. 读取规则，检查工作区，不做自动回退或清理。
2. 记录当前 HEAD、工具链、配置开关、已存在构建目录和测试发现结果。
3. 搜索下列符号的声明、定义、调用、包含、链接目标和测试。
4. 建立“符号 → 定义文件 → 使用者 → 编译目标 → 验证项”的依赖表。
5. 在可用环境执行相关基线测试；如果已有失败，记录失败名称与原因，不归因于尚未执行的重构。

建议命令（仓库根目录，PowerShell）：

```powershell
git status --short
git branch --show-current
git rev-parse HEAD
git diff --stat

git grep -n -E 'start_communication_worker|CommunicationOperation' -- source include tests
git grep -n -E 'decode_file_image|FileImageDecodeMode|validate_file_frame_origin' -- source include tests
git grep -n -E 'vision_region_capabilities|validate_region_support' -- source include tests
git grep -n -E 'blob_component_type|blob_analysis_item_type|threshold_descriptor' -- source include tests
git grep -n -E 'communication_tools.hpp|read_file.hpp|vision_tools.hpp|logic_tools.hpp' -- source include tests
git grep -n -E 'visionpro_(camera|communication|logic|vision|app)_tools' -- '*CMakeLists.txt' '*.cmake'
```

`git grep` 无匹配返回 1 是正常搜索结果，其他命令失败不要混为无匹配。

### 特别检查

- `send_data.cpp`、`image_source.cpp`、`image_source_model.cpp`。
- `blob_analysis_model.cpp`、`image_output_model.cpp`、`image_output_render.cpp`。
- `roi.cpp`、`roi_mask.cpp`、`threshold.cpp`、`segmentation_roi.cpp`、`region_geometry.cpp`。
- `visual_preview.cpp` 及 UI 中所有相关辅助调用。
- 旧 `read_file.cpp`、`blob.cpp`、`camera_tools.cpp`、`inspection.cpp` 等的反向依赖。
- 工具目录测试、视觉契约测试、图像读取／ROI 测试及 GUI 相关测试。

### 退出条件

形成可审阅的依赖表、基线测试清单及 OpenCV ON/OFF 的完整 (ToolTypeId, maturity) 清单。改后逐项比对，不能只看数量。不得把所有引用旧 Schema 字符串的代码直接判为旧实现。

---

## C1.1：提取公共通信执行器

### 代码动作

1. 从 `communication_tools.hpp` 提取 `CommunicationOperation` 和 `start_communication_worker()` 的声明。
2. 从 `communication_tools.cpp` 移动以下实现到 `communication_worker.cpp`：
   - 私有 `CommunicationControl`；
   - 私有 `run_operation()`；
   - `start_communication_worker()`。
3. 正式 `send_data.cpp` 直接包含 `communication_worker.hpp`。
4. 旧 `communication_tools.cpp` 同样直接包含新头；保留旧 Command、通信节点工厂及 `communication_registrations()`。
5. `communication_tools.hpp` 最终只保留旧注册公开入口及必要依赖；调用方全部迁移后不再作为公共 worker 的转发头。
6. 建立公共通信目标。正式工具目标与旧通信目标都指向它，不允许它回指旧工具库。

### 禁止变化

不改动 `prepare_send()`、TCP 字节准备、Modbus 访问、队列发送、变量原子写入、回执结构、重试声明、worker detach 策略与完成通知顺序。

保留现有“外部副作用未知”的错误映射。不要把所有取消统一改成普通失败，也不要把 `complete()` 被拒后的既有补报逻辑简化成“只调用一次”的新行为。

### 关键验证

运行已有正式发送回环与旧 TCP 通信测试。提取移动原 worker 的控制、异常与退出处理，不另建一套线程异常注入测试。

### 退出条件

正式发送实现的头文件依赖和链接依赖均不需要 `communication_tools.*`；旧 TCP／PLC 工具仍执行原行为。

---

## C1.2：提取文件图像解码与原点校验

### 代码动作

1. 将 `FileImageDecodeMode`、`decode_file_image()` 移入 `image_file_decode.*`。
2. 将 `validate_file_frame_origin()` 从 `vision_tools.cpp` 移入 `image_origin_contract.*`。
3. 保留函数签名与命名空间；图像解码继续复用现有 `opencv_image.*`。
4. `image_source.cpp`、`visual_preview.cpp`、旧 `read_file.cpp` 和相关测试直接包含新头。
5. `read_file.hpp` 只承担旧读图工具注册接口；公共调用方不得再从该头获取解码能力。
6. 保留旧 ReadFile 工厂、资源租约获取和旧读图注册行为。原点诊断中的 `frame_origin` 定位信息保持不变。

### 关键验证

复用既有固定图像读取和原点错误用例。保留正式图像源对非零原点的 CoordinateMismatch，以及旧读图／预览的 ConstraintViolation 与 frame_origin 定位。独立工作流核对像素，桌面配置以只链接视觉预览及允许库的小程序调用 read_preview_image。

### 退出条件

正式图像源及视觉预览无需编译或链接 `read_file.cpp` 就能完成文件图像解码。旧 ReadFile 使用同一解码实现，不存在第二份拷贝。

---

## C1.3：提取 ROI、兼容记录及正式视觉描述符

### A. ROI 支持

1. 将 `vision_region_capabilities()` 和 `validate_region_support()` 移入 `region_support.*`。
2. 调整 `roi.cpp`、正式 Blob／二值化模型、旧视觉工具与其他实际调用方的包含。
3. 公共支持头使用必要核心类型，不能包含工具总注册头。
4. 现有 `roi.*`、`roi_mask.*`、`opencv_image.*`、`region_geometry.*`、`segmentation_roi.*` 只在一个公共目标中编译，不重写其算法。

### B. 旧 Blob 数据契约

1. 将 `blob_component_type()` 的唯一实现从 `vision_tools.cpp` 移入 `blob_component_contract.cpp`。
2. 新头只暴露数据类型构造所需接口，不包含 `blob.hpp` 或旧 ToolFactory。
3. 输出图像、旧 Blob、旧列表取项和测试改用该契约头。
4. 保留旧 Schema 字符串与 v1 字段；保持输出图像旧端口与旧记录渲染能力。
5. 使用手工构造的旧记录值验证输出图像，不能为此在正式独立测试中注册旧 Blob 节点。

### C. 正式 Blob 结果声明

1. 将 `blob_analysis_item_type()` 的声明从混合头移至正式轻量结果契约头。
2. 定义可继续留在 `blob_analysis_model.cpp`；消费者直接包含新契约头。
3. 不改变 `BlobItem` 的结果类型，不复制正式 Blob 模型到公共层。

### D. 二值化描述符

1. 将 `threshold_descriptor()` 移出 `vision_tools.cpp`，放入拟新增 `threshold_model.cpp`。
2. 在正式二值化头或轻量模型头中声明它。
3. 其专用描述符构造辅助随之迁移；少量简单私有辅助允许局部保留，不要为避免几行重复构建“万能描述符框架”。
4. 保留参数特化、所有阈值方式、Legacy 模式、资源槽、掩膜输出开关和几何输出声明。
5. 旧 `tool_descriptors()`／`registrations()` 聚合调用迁移后的同一函数，不复制描述符内容。

### 验证候选（按本轮实际改动选择关键项）

- `tools.roi`、`tools.mask`、`tools.roi_runtime`。
- `tools.threshold`、`tools.threshold_geometry`。
- `tools.blob_analysis_algorithm`、`tools.blob_analysis_runtime`。
- `tools.image_output`、`tools.image_output_v2_migration`、`tools.image_output_blob_analysis`。
- 旧 Blob、旧视觉契约和旧读图测试依然通过。
- 新增／增强数据契约断言：Schema ID、版本、字段顺序与类型固定；正式输出图像接收手工构造的旧 Blob 记录及新 BlobItem 时保持原行为。

### 退出条件

正式视觉源文件和公共视觉辅助不再包含 `vision_tools.hpp`。混合头最终只负责旧聚合接口、确需保留的旧入口；不得反过来成为新公共头的依赖。

---

## C1.4：拆开编译归属，新增正式装配路径

### A. 正式工具源文件归属

从现有混合目标中移出下列正式实现，放入 `visionpro_product_tools`，每个实现只编译一次：

```text
所有构建：
image_source.cpp
image_source_model.cpp
send_data.cpp
send_data_prepare.cpp
send_data_model.cpp
condition_detection.cpp
condition_detection_model.cpp
integer_branch.cpp
formatting.cpp
formatting_model.cpp

OpenCV ON：
vision/threshold.cpp
vision/threshold_model.cpp                 # 本轮提取
vision/image_output.cpp
vision/image_output_model.cpp
vision/image_output_render.cpp
vision/blob_analysis.cpp
vision/blob_analysis_model.cpp
vision/blob_analysis_results.cpp
vision/blob_analysis_algorithm.cpp
vision/blob_analysis_contours.cpp
```

配套头文件按项目风格加入源清单。若执行时实现已拆成更多文件，以实际调用闭包为准。

公共层实现只在对应公共目标中编译：

```text
communication_worker.cpp

OpenCV ON 的视觉支持：
vision/image_file_decode.cpp
vision/image_origin_contract.cpp
vision/region_support.cpp
vision/blob_component_contract.cpp
vision/opencv_image.cpp
vision/roi.cpp
vision/roi_mask.cpp
vision/region_geometry.cpp
vision/segmentation_roi.cpp

已有独立像素库继续拥有：
image_source_pixels.cpp
```

旧工具目标保留旧源文件，例如 `camera_tools.cpp`、`communication_tools.cpp`、`logic_tools.cpp`、`vision/integer_range.cpp`、`vision/vision_tools.cpp`、`vision/read_file.cpp`、`vision/blob.cpp`、标定／定位／颜色／类别图旧实现等。**这些旧文件不能加入正式目标。**

### B. 正式装配入口

建议新增：

```cpp
// source/app/production_tool_catalog.hpp
namespace visionpro::app {
    [[nodiscard]] core::Result<core::ToolRegistry> make_production_tool_registry();
}
```

以现有类型头补齐声明依赖，禁止在头里包含旧聚合实现。

正式装配直接调用现有正式注册函数：

```text
image_source_registration()
send_data::registration()
condition_detection::registration()
integer_branch::registration()
formatting::registration()

OpenCV ON：
threshold_registration(threshold_descriptor())
blob_analysis_registration(blob_analysis_descriptor())
image_output_registration(image_output_descriptor())
```

实际函数命名以当前代码为准。新入口应显式将这组描述符标为 Production，返回 `ToolRegistry::create(...)` 的诊断或注册表；不要重新实现类型校验、配置特化或实例工厂。

**禁止做法：**先调用 `make_tool_registry()`、`logic_registrations()`、`vision::registrations()` 或 `communication_registrations()`，再过滤掉旧节点。那仍会依赖旧实现，不能作为独立正式装配。

### C. 完整装配保持兼容

- `make_tool_registry()` 保留原有完整集合、分类、必要顺序与已排除的历史 ID。
- 可以保留原聚合调用，或在有证据的前提下改为“正式注册＋旧注册”。无论采取哪种方式，不重复添加注册项。
- 新旧装配必须引用相同的正式描述符函数和工厂，不允许复制一套“测试专用正式节点”。
- 不为本轮新增大量全局开关。独立目标即可证明隔离，无须先改变最终产品的运行模式。

### D. 构建约束

- 正式目标和公共目标不能链接 `visionpro_app_tools`、`visionpro_simulation_tools`、旧 camera／communication／logic／vision 聚合、旧 shared／list 工具。
- `visionpro_product_tools` 不能通过 `visionpro_vision_support` 间接回到自身或旧工具库。
- `source/app/visual_preview.cpp` 改用公共头与公共／正式目标；保留其旧节点识别兼容分支，不要求此轮删除旧类型字符串。
- 既有旧目标可单向链接新公共／正式目标，保证全部旧测试继续可用。
- 核对 `Threads::Threads`、OpenCV、Windows `gdi32`／`user32`、include 目录、宏和运行库属性的归属，不改变工具链要求。

### 退出条件

形成无反向依赖的新目标图；两个装配入口都能构造有效注册表；完整目录仍通过原有测试。

---

## C1.5：建立解耦的可执行证据

仅替换 `#include` 或运行旧完整 CLI 不足以验收。必须同时有源码边界、目标闭包与运行行为三层证据。

### A. 独立可执行测试

建议新增可执行目标：

```text
visionpro_production_dependency_tests
```

建议新增 CTest 名称：

```text
app.production_catalog
app.production_dependency_smoke
```

目标只能链接正式装配、正式节点、公共能力，以及必要的 core／workflow／infrastructure。不能链接完整 `visionpro_app_tools`、旧聚合或模拟工具库。测试夹具如确有需要，只能提供最小数据／控制辅助，不能偷偷恢复旧节点注册。

测试必须：

1. 精确核对 8／5 个正式 ID 与 Production 分类。
2. 检查各正式描述符的有效性与关键参数特化，构造真实实例。
3. OpenCV OFF：使用公开输入和常量完成条件检测 → 分支 → 格式化 → 发送到全局变量或队列的流程，验证实际共享值／消息，不只看回执。
4. OpenCV ON：使用固定本地图像完成图像源 → 二值化／Blob → 条件检测 → 格式化 → 图像输出／发送的正式节点组合，核对像素、数量、消息与落盘产物。
5. 在同一会话先成功再缺值，核对本轮无旧消息重发、历史仍可按原身份查看。
6. 不以“缺少旧类型时忽略该流程”的方式通过加载。

特别注意：现有 `samples/integer-branch`、`samples/formatting`、`samples/send-data` 的某些流程仍有旧计数器、UTF-8 编码或队列接收节点。**不要把整份混合样例直接当作正式独立测试输入，然后削弱校验来通过。**

本轮新增最小测试内存方案或 `tests/fixtures/production-dependency/`，只使用正式节点和结构节点；原用户样例保持不变。队列验证在同进程内直接从共享数据服务读取，不需要保留旧接收节点，也不能跨进程假定共享队列仍存在。

### B. 完整目录与正式目录的契约对照

该项可由单独的测试目标同时链接两个装配入口，**但它不算独立性证明**。

对于正式 ID，比较完整目录与正式目录的：

- ToolTypeId、配置版本、Schema 身份和版本。
- 输入／参数／输出与控制出口、默认值、约束及缺值声明。
- 资源槽、图像格式、显示项、状态／副作用／取消／重试契约。
- 图像源来源切换、二值化方式／掩膜模式、Blob 可选输出、发送目标类别等代表性特化结果。
- 相同固定配置下比较确定字段（像素、计数、正文、判定）。涉及副作用时用隔离资源；消息 ID 只核对归属，耗时只核对契约。优先复用现有行为断言。

不要使用新旧两条入口都调用了同一错误实现这一事实作为唯一正确性证据。保留执行前固定断言与现有功能回归。

### C. 依赖闭包证据

在全新构建目录只构建 `visionpro_production_dependency_tests`：

- 应实际完成一个可执行程序的最终链接，不是只创建 `.lib`。
- 记录构建日志、链接命令／响应文件以及目标依赖图。
- 确认该目标的可达依赖中无旧节点库和旧实现源文件。
- 允许旧目标仍在 CMake 工程中定义，但它们不能因本次独立目标构建而成为其构建／链接依赖。

可使用 CMake File API、`cmake --graphviz`、Ninja 查询及实际链接响应文件交叉核对。不得仅依据全局 `compile_commands.json` 判定：该文件可能列出整个工程已定义的源文件，并不意味着独立目标实际构建了它们。也不得只用 `dumpbin /dependents` 证明静态旧代码不存在。

保存独立目标的实际链接输入和 Ninja 可达图，按目标及源归属核查。GUI+OpenCV 另核查预览目标自身的闭包，不能依赖链接了完整目录的 GUI 测试提供这一证据。

### D. 静态包含边界

正式实现、正式装配和公共能力不应包含以下混合／旧节点头：

```text
communication_tools.hpp
vision/read_file.hpp
vision/vision_tools.hpp
logic_tools.hpp
simulation.hpp
shared_tools.hpp
list_item.hpp
```

按实际目录与 include 写法检索。不是要求全仓无匹配：旧节点、旧聚合和原有测试仍可使用它们。

允许中立兼容契约中包含旧 Schema 字符串。禁止仅通过转发头或名称别名掩盖指向旧注册目标的链接。

### 退出条件

独立链接测试实际成功、运行行为通过、完整注册回归通过；三类证据均有日志或机器可复核输出。

---

## C1.6：关键回归、文档和交付

### 回归矩阵

| 配置 | GUI | OpenCV | MVS | 必须证明 |
|---|---|---|---|---|
| A | ON | ON | 采用现有有效配置；SDK 可用时保留 ON 验证 | 完整 GUI／CLI、8 正式节点、旧目录、预览、独立目标 |
| B | OFF | ON | OFF | 无 GUI 视觉、8 正式节点、独立目标 |
| C | OFF | OFF | OFF | 5 正式节点、无 OpenCV 依赖、独立目标、原核心回归 |
| D | OFF | OFF／ON 按可用环境 | OFF | `BUILD_TESTING=OFF` 的正式／完整应用目标不依赖测试夹具 |

沿用仓库确认的 Windows x64／MSVC／Release 配置；GUI 与 OpenCV 的版本限制保持现状。没有 MVS SDK 时不能伪称 MVS ON 已验证；没有设备时只说明软件构建／模拟或回环范围。

### 本轮关键回归

复用原工具目录和代表性旧方案的加载／运行；检查旧读图、旧 Blob 契约、原始 TCP 与旧长度帧通信。视觉端执行独立预览和正式工作流。根据触及的路径选已有用例，不遍历全部功能。每个配置逐项核对必选 CTest 名称，尤其是依赖 Python 的 CLI 用例。缺失项单列，不计通过。

### 文档

新增或更新 `docs/acceptance/node-dependency-extraction.md`，至少包含：

1. 基线 SHA、完成后的提交／工作区信息。
2. 提取前后符号归属、调用方和目标依赖表。
3. 正式集合与完整集合的对照结果。
4. 独立构建与最终链接的日志位置。
5. 分配置测试发现数、执行数、通过／失败／跳过和命令。
6. 尚未验证的环境项及原因。
7. 后续删除旧节点仍需处理的事项：默认 Demo、混合样例、开发目录、旧专用测试。

按需修正文档中的实现路径：特别是原先描述 `read_file.*`、`communication_tools.*`、`vision_tools.*` 职责的地方。公共节点契约中已有过时的 `threshold_geometry.cpp` 路径，而当前基线使用 `region_geometry.cpp`；核对并修正相关路径，不借机改写数值契约。

README 只能写“完成公共能力提取／具备独立正式装配”，不能写“旧节点已经删除”或“现场设备已验收”。

---

## 5. Windows 验证命令模板

以下命令是实施模板，不是已经运行的记录。先在已初始化的 x64 MSVC Developer PowerShell 中执行；使用现有 Qt／OpenCV 配置和 DLL 环境，不向共享文件写入本机绝对路径。

### 5.1 关键验证顺序

1. 在已有桌面与基础目录发现并运行基线目录用例；在 C1.0 保存注册清单和计数。
2. 在全新 Windows x64 Release、GUI OFF、MVS OFF、BUILD_TESTING ON 目录分别设置 OpenCV ON／OFF。先仅构建 `visionpro_production_dependency_tests`，保存实际链接及可达源。用 `ctest --show-only=json-v1` 核对名称后运行正式目录与工作流用例；以正式结果内容和本轮副作用作为运行证据。
3. 在桌面目录显式构建原 GUI、CLI、完整目录对照和独立预览验证。按 C1.6 执行已发现的关键既有用例，核对经过迁移的旧方案仍能按原行为运行。
4. D 配置单独使用全新无 GUI、无 OpenCV、`-DBUILD_TESTING=OFF` 目录，显式构建 `visionpro_product_catalog` 和 `visionpro_cli`，核对缓存与实际链接；不在 D 上运行 CTest。
5. 执行 `git diff --check` 并在验收文档记录实跑命令、结果与未覆盖范围。保留原有测试，不把未运行的全套回归计为通过。

---

## 6. 文件改动清单

### 必改／重点改

```text
source/tools/CMakeLists.txt
source/app/CMakeLists.txt
source/tools/communication_tools.hpp
source/tools/communication_tools.cpp
source/tools/send_data.cpp
source/tools/image_source.cpp
source/tools/vision/read_file.hpp
source/tools/vision/read_file.cpp
source/tools/vision/vision_tools.hpp
source/tools/vision/vision_tools.cpp
source/tools/vision/roi.cpp
source/tools/vision/blob_analysis_model.cpp
source/tools/vision/image_output_model.cpp
source/tools/vision/image_output_render.cpp
source/app/visual_preview.cpp
相关测试的 includes 与 CMake 链接
```

### 按直接引用决定

```text
source/tools/vision/threshold.hpp
source/tools/vision/threshold.cpp
source/tools/vision/blob.cpp
source/tools/vision/inspection.cpp
source/tools/vision/roi_mask.cpp
source/tools/vision/region_geometry.cpp
source/tools/vision/segmentation_roi.cpp
source/app/tool_catalog.cpp
source/tools/logic_tools.cpp
source/ui/CMakeLists.txt
实际使用这些辅助的 UI 源文件
```

### 新增

见第 3.2 节的边界文件、正式装配入口、独立测试与验收文档。不要机械为每个纯函数建立一个静态库；文件边界与编译目标可以不同。

### 默认保持不动

```text
source/ui/main.cpp
source/ui/canvas_example.*
samples/ 下已有方案、图像和回放输入
现有迁移器与持久化字段
tests/ 下与本轮无关的业务断言
依赖版本、工具链约束与第三方库
```

必要的包含和链接调整可以涉及现有测试，但不能删除其行为覆盖。

---

## 7. 最终验收清单

只有全部满足或明确列为未验证，才可结束本轮；存在未验证项时不能写“已全部完成验收”。

- [ ] 已记录真实 HEAD、工作区边界和执行环境。
- [ ] 公共通信执行器已提取，正式发送与旧通信共用唯一实现。
- [ ] 图像解码与旧读图／预览的原点校验已提取，正式图像源保持自己的校验，两条诊断语义不变。
- [ ] ROI 支持与校验已离开混合视觉注册文件。
- [ ] 二值化描述符已由正式模型文件提供，参数特化和版本未变化。
- [ ] 旧 Blob 数据类型已提取为纯契约；旧 ID／字段保持不变。
- [ ] 正式 Blob 结果类型不再通过混合注册头暴露。
- [ ] 正式／公共源文件不再包含旧聚合头；兼容代码没有变成隐蔽反向依赖。
- [ ] 本轮移动的正式／公共库实现没有在新旧库重复编译，同一符号没有重复定义。
- [ ] 正式与公共目标依赖闭包中无旧节点实现、旧聚合与模拟工具库。
- [ ] 独立正式装配直接使用正式工厂，不从完整注册表过滤而来。
- [ ] 新目录与原完整目录中正式工具的契约、特化和结果一致。
- [ ] 固定基线完整集合保持 46／35，正式集合保持 8／5；若基线推进，已有明确差异记录。
- [ ] 全新目录只构建正式独立可执行目标并完成最终链接，依赖图与日志可复核。
- [ ] 无视觉、无 GUI 视觉、桌面配置完成相应回归，BUILD_TESTING=OFF 不依赖测试夹具。
- [ ] 原有旧节点、旧样例、原 CLI／GUI 默认行为和开发目录仍兼容。
- [ ] 图像像素、ROI、消息字节、副作用、取消与历史身份没有功能性改变。
- [ ] 未通过／未执行／受环境限制的项目如实记录，没有删测试或放宽断言。
- [ ] 已更新真实实现路径与本轮验收文档。

---

## 8. 建议提交边界与交付格式

没有得到提交授权时，只提供工作区改动和建议提交拆分，不擅自提交或推送。已有明确提交授权时，可按以下逻辑分组：

1. 公共通信执行器提取与回归。
2. 文件图像解码／原点／ROI 支持提取与回归。
3. Blob 结果契约和二值化描述符拆分。
4. 正式目标、正式装配与独立链接测试。
5. 关键回归及文档更新。

目标归属调整需要与相应符号移动一起落地，避免提交中间态无法构建。

最终向用户报告：

```text
1. 实际完成的提取项及最终文件路径。
2. 依赖方向变化：哪些旧反向依赖已经解除。
3. 本轮保留的兼容数据契约和旧节点入口。
4. 正式独立构建／运行的证据，完整目录兼容证据。
5. 分配置测试结果及未验证项。
6. 下一步退役旧节点之前仍需迁移的 UI 默认文档、样例和测试。
```

最终结论应区分：

- “正式节点已经不依赖旧实现”——本轮目标。
- “完整程序已经不包含旧节点”——不是本轮目标。
- “旧 Schema 名称已全部删除”——既不是目标，也不应默认执行。

---

## 9. 固定版本源码依据

以下链接固定到审查 SHA，方便 Codex 对照；执行仍以实际工作区为准。链接内容支持依赖分析，不代表本文建议的新增目标和测试已经存在。

- [R01 工具分类与完整注册](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/app/tool_catalog.cpp)
- [R02 正式发送实现](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/send_data.cpp)
- [R03 旧通信与共用 worker 实现](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/communication_tools.cpp)
- [R04 正式图像源](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/image_source.cpp)
- [R05 旧读图与共用解码](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/read_file.cpp)
- [R06 混合视觉描述符、公共能力与聚合](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/vision_tools.cpp)
- [R07 混合视觉头](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/vision_tools.hpp)
- [R08 输出图像对新旧 Blob 类型的使用](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/image_output_model.cpp)
- [R09 输出渲染](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/image_output_render.cpp)
- [R10 正式 Blob 模型及结果类型定义](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/vision/blob_analysis_model.cpp)
- [R11 视觉预览](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/app/visual_preview.cpp)
- [R12 工具构建归属](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/tools/CMakeLists.txt)
- [R13 应用装配与预览构建](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/source/app/CMakeLists.txt)
- [R14 完整目录与正式特化断言](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/tests/app/tool_catalog_tests.cpp)
- [R15 工具测试目标](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/tests/tools/CMakeLists.txt)
- [R16 GUI 测试与样例依赖](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/tests/ui/CMakeLists.txt)
- [R17 仓库执行规则](https://github.com/nooblegendliu/VisionPro/blob/bef3651213a929d1f8284f5da20f9fe99f41f50d/AGENTS.md)
- [R18 CMake 构建系统：静态库依赖与使用要求](https://cmake.org/cmake/help/latest/manual/cmake-buildsystem.7.html)

**完成判据：新旧节点共同使用中立能力，正式节点可以脱离旧实现独立链接和运行，而现有完整产品暂时保持原样。**
