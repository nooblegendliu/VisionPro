# 节点共性契约

GUI 和 CLI 使用 `make_production_tool_registry()` 装配正式节点。Group 和 Loop 由流程结构表达。新增节点时声明稳定工具 ID、配置版本、输入输出类型和错误语义，运行实例读取冻结配置。固定参数在构建快照时解析；允许运行时订阅的参数由描述符逐项声明。影响端口、资源或执行能力的结构设置决定特化后的有效描述符。

绑定以稳定 ID 和结构化选择步骤表示。列表固定下标从 0 开始；动态下标、类型转换与缺值策略由目标端口显式允许。绑定验证应能在还没有运行结果时按描述符完成。数据的持久化、版本和所有权见[数据模型](../data-model.md)，执行、取消和当轮来源见[执行契约](execution-model.md)。[正式装配](../../source/app/production_tool_catalog.cpp) · [描述符接口](../../include/visionpro/core/tool_descriptor.hpp)

## 坐标与变换

点使用 `Point2D`，线段的两个端点使用 `Line2D`，圆的圆心与半径使用 `Circle2D`，带方向的位置使用 `Pose2D`。点携带坐标系 ID 和单位。两点构成线段时必须处于同一坐标系并使用同一单位。采集图、裁剪图和物理坐标之间的映射需要明确声明。可用 `validate_line`、`validate_transform_chain` 和 `map_point` 检查坐标系或单位不匹配的输入。[几何类型与校验接口](../../include/visionpro/core/geometry.hpp)

核心角度使用弧度，正角从当前坐标系的 +x 轴转向 +y 轴。图像坐标以像素中心为基准，x 向右、y 向下，正角在图上为顺时针。物理坐标按声明的坐标轴解释方向。节点导出标量角度时，要在该字段的契约中注明单位、方向和取值区间。[坐标系定义](../../include/visionpro/core/coordinate.hpp)

`Transform2D` 将 `from/from_unit` 的点映射到 `to/to_unit`，齐次矩阵按行存储，左乘列向量。先旋转再平移对应 `T × R × p`。例如矩阵 `[0,-1,10; 1,0,20; 0,0,1]` 将源点 (2,3) 映射到目标点 (7,22)。变换链要逐段核对坐标系、单位和有效域。需要反向映射时使用显式求逆接口；有标定资源或受限有效域的逆变换需要专门的后端策略。[变换实现](../../source/core/geometry.cpp)

<a id="image-geometry"></a>
## 图像来源与对齐

对保持像素位置的单输入处理节点，在 `ToolDescriptor::image_geometry` 声明参考输入和对齐输出。端口名由节点定义。下面用 [`descriptor_fields::key`](../../source/tools/vision/descriptor_fields.hpp) 声明输入为 `pixels`、输出为 `negative` 的节点。

```cpp
tool.image_geometry = ImageGeometry{key<InputId>("pixels"), {key<OutputId>("negative")}};
```

- 输入作为参考时，节点的空间检测结果也以该输入为基准。图像源以主图的 `OutputId` 为参考，附加灰度图与主图对齐。分时频闪各通道独立处理。
- `aligned_outputs` 只列出可直接叠加的 Image 和 RasterMask。配置特化时同步移除停用端口。若可用固定 ROI 重建有效区域，用 `RegionProjection` 声明区域参数及对应输出。参考[分割节点](../../source/tools/vision/segmentation_fields.hpp)。
- 用 `copy_with_pixels()` 或 [`copy_from_cv_mat(matrix, format, prototype)`](../../source/tools/vision/opencv_image.cpp) 发布同位置派生图。后者保留基础图像的坐标、来源、帧标识、采集时间和设备信息。裁剪、旋转、缩放或多图合成不得按原图直接对齐，即使输出尺寸凑巧相同。
- 注册时检查端口和类型。成功发布时逐个检查实际产出的对齐图像、掩膜与参考图的来源和像素网格，保留参考图已有的帧标识。需要重采样的掩膜不能声明直接对齐。条件缺失的派生端口无需提供像素。

工作台使用本次调用的参考图检查空间图层，草稿预览沿有效描述符和单一绑定追溯到同一本地图像源。图像拼接、来源不明、依赖实测特征或动态参数的情况需使用匹配的运行结果。[跨节点回归](../../tests/ui/visual_tests.cpp)使用仅在测试中注册的反色节点验证独立端口名称和多级派生。

带有 `Image` 输入、参数或输出的工具若要发布可归档或可继承的空间结果，须声明 `image_geometry`。可选值、列表和记录中的图像也计入。成功发布时，从本次调用的参考输入或主输出提取根来源、可选的 `FrameId` 和像素网格。该信息随运行值、列表元素、记录字段及继承区域传递，不保留参考图的像素，也不写入方案。漏声明或声明的参考图未产出时，结果保留来源无法核实的状态。单输入的预览回退和用户手选均不能代替参考图声明。

输出图像渲染时逐项检查来源。来源无法核实、根来源不同、双方帧标识已知且不同时，渲染返回 `ResultIdentityMismatch`。引用局部坐标的标注须与底图的尺寸、局部坐标系、根坐标系和根图偏移一致。同名裁剪窗口错位时返回 `CoordinateMismatch`。两类错误均在本次原图和渲染图提交写入前报告。仅保存原图且不发布渲染图时无需图形检查。无图像端口的静态标记和独立辅助线仍按坐标和单位校验。

同帧根坐标的几何结果可按底图裁剪偏移平移。直接叠加同源 `RasterMask` 时，实际掩膜与底图还须具有相同尺寸、局部坐标系、根坐标系和根图偏移。错位返回 `CoordinateMismatch`，掩膜仍可单独查看。独立静态掩膜按声明的映射校验。显式变换须指定采样规则，只适用于支持重采样的处理路径。

## ROI、掩膜与几何结果

ROI 可继承本轮的目标框或有效区域。前者随目标移动和转动，后者继承上游的搜索范围。无目标或索引越界时，消费方按必需区域的绑定规则处理。图像交互见[工作台](workbench.md)。

图像节点继承 ROI 时须以输入端口声明消费方的参考图。运行层在调用算法前按绑定位置检查继承来源，预览使用相同规则。无显式变换时，参考图须同源、已知帧号一致且像素网格相同。继承引用上的显式变换可映射不同网格，不能跨来源或跨已知帧。该规则也适用于支持继承排除项的工具。纯几何工具仍按运行身份和坐标契约解析区域。

`RegionDefinition` 保存主区域、屏蔽区、边界和空区域策略。运行时按本次调用解析继承来源，`evaluate_roi` 使用冻结的区域值、变换及资源租约，求出成员掩膜及可发布的有效区域。形状上已有的变换、继承引用上的修正和当前放置变换按由内到外的顺序各作用一次。下游直接继承已发布的有效区域时，保留其中的形状和变换；显示也只使用所选调用的有效区域。ROI 的当前算法后端接受无标定、无有效域限制的相似或仿射修正。[区域声明](../../include/visionpro/core/geometry.hpp) · [区域求值](../../source/tools/vision/roi.cpp)

有效成员掩膜表达哪些像素参与检测。二值化的 `roi_mask` 保存这一成员掩膜。`output_mask` 开启时，`mask_image` 及其尺寸、格式输出提供图像型掩膜。`binary` 表示阈值处理和 ROI 外策略共同生成的结果图。一个像素可以属于检测区，同时在结果图中取背景值 0。图像型 ROI 按本轮掩膜像素及有效屏蔽区求成员，`effective_roi` 仅在图形 ROI 模式下声明。[二值化节点](image-binarization-node.md) · [二值化执行与发布](../../source/tools/vision/threshold.cpp)

| 既有二值化结果 | 持久绑定依赖的含义 |
| --- | --- |
| `detection_box` | `visionpro.image.threshold.box` v1。中心点带目标坐标系和单位，`width/height` 为目标图像像素长度；`angle` 为宽度正方向经 `atan2` 导出的有符号度数，范围 −180° 至 180°。变换后两轴须保持正交。 |
| `roi_annulus` | `visionpro.image.threshold.annulus` v1。`inner_diameter/outer_diameter` 为目标系中的直径。半径 2、5 在单位缩放下导出直径 4、10。`start_angle` 取目标系有符号度数，`sweep_angle` 保留有向扫角，反射会翻转符号。仅在变换保角且轴向缩放相等时发布。 |
| `shield_polygons` | `List<visionpro.image.threshold.polygon v1>`。成员含 `count` 和依照绘制次序排列的 `points`。可按索引、字段继续订阅带坐标系的点及其 x/y 分量。 |
| `polygon_string`、`shield_string` | 检测多边形坐标依次编码为逗号分隔的 x、y；屏蔽区使用带版本的区域 JSON 编码，可由下一节点读取。 |

剪切后的矩形仍可求出有效像素，几何输出 `detection_box` 标为 `ConditionNotMet`。非等比缩放后的圆环同理，`roi_annulus` 标为条件缺失。解析形状、角度、直径和记录字段的对应关系由二值化与 Blob 共用的几何输出代码维护。ROI 栅格化需要精确的像素边界和归一化方向，界面绘制需要可变换的轮廓路径，三者的数值与结果契约不同。[几何输出及记录声明](../../source/tools/vision/region_geometry.cpp) · [屏蔽区编解码](../../include/visionpro/infrastructure/region_text.hpp)

## 运行结果与显示

适用模块的“结果显示 → 前项显示”可以选择上游输出声明的图层，例如 Blob 的旋转框和质心。图层开关和本地样式保存在使用它们的模块布局中。显示时读取所选运行与作用域内已执行的来源；修改工作台图层不触发算法，也不改变输出图像节点的归档设置。可以同时看到“执行成功”和“检测 NG”，二者分别表示模块执行完成和该次检测未通过。

执行状态、检测判定、诊断和端口内容分别表达。全黑的二值图可以是成功执行的结果。数量为 0、空列表或 Optional 的 None 都可以是有效业务值。已有端口的条件缺失以声明允许的 `NotProduced{ConditionNotMet}` 表达；失败、取消、超时及分支未选另有各自的状态和原因。绑定目标需要值而来源缺失时，执行器按其可用性策略处理。配置特化已移除的端口会在绑定校验时报错。[端口缺值类型](../../include/visionpro/core/tool_output.hpp) · [运行状态与输出槽](../../include/visionpro/workflow/run.hpp)

每条 `NodeResult` 携带 `ResultIdentity`，可追溯到会话与快照、流程运行、节点、作用域、调用和尝试。下游绑定按当前调用允许的来源读取。结果表、图像预览和输出图像的前项渲染按已选运行与调用解析。第二轮条件缺失时，第一轮保留的记录仍可通过其运行身份查看。回看历史仅读取记录，变量赋值和外部动作由实际执行触发。显示样式作用在叠层或单独渲染的输出图上，已发布的图像供下游只读使用。[结果读取与投影](../../source/workflow/resolver.cpp) · [工作台结果选择](../../source/ui/workspace_results.cpp)

## 接入公共配置

先在工具描述符声明字段、绑定策略和默认值。结构参数改变可用字段时，由 `specialize` 筛选本次使用的输入、参数、资源和输出。编辑与执行在副本上处理图像 ROI 和命名发送定义，保留草稿中的非活动配置。二值化和 Blob 复用 [分割字段声明](../../source/tools/vision/segmentation_fields.hpp)。

例如新增一个带整数阈值的普通工具，可在已有描述符中使用下列声明。注册该工具后，默认配置页会提供数值编辑、订阅与重置。

```cpp
auto cutoff = subscribable_parameter("cutoff", DataType::integer());
cutoff.display_name = "阈值";
cutoff.required = false;
cutoff.role = ParameterRole::Algorithm;
cutoff.default_value = ConfigValue::integer(128);
cutoff.constraints.integer_range = IntegerRange{0, 255};
tool.parameters.push_back(std::move(cutoff));
```

示例使用 [descriptor_fields](../../source/tools/vision/descriptor_fields.hpp) 的帮助函数。单项恢复按当前模式的必填规则和默认值移除绑定。批量恢复只处理有默认值的非必填 `Algorithm` 参数。当前有效的字段以特化后的声明为准，隐藏的算法选项按完整描述符处理。`Region`、`Judgement` 和未分类的 `Unspecified` 保留原绑定。

恢复模式参数时，编辑器重新计算恢复后的有效字段，保留届时必填或不再属于批量恢复范围的绑定。若新启用的必填参数没有来源，整次修改不生效。订阅解除前仍需确认，一次批量恢复可整体撤销。

在 [模块配置注册表](../../source/ui/module_config.cpp) 按工具类型和配置版本声明专用页面与字段编辑规则。属性窗口和综合配置共享同一查询入口。例如二值化的 `gaussian_kernel` 需要奇数，其他工具的同名字段仍按各自声明编辑。运行时由工具校验实际订阅值。

未配置专用页面时，公共编辑器从特化后的描述符建立表单。图像输入、普通输入、资源和区域放在基本参数页，`Judgement` 字段归入判定规则，其他字段归入运行参数。隐藏字段仍遵守完整描述符的重置规则。

有普通 `Image` 或 `Optional<Image>` 输入时，属性窗口自动启用预览。声明为 `region_inputs.mask_image` 的辅助图像仍在 ROI 设置中编辑，不参与单路图像推断。图像或栅格掩膜输出也可启用预览，包括一层 `Optional` 包装。输入格式提示使用 `image_formats`。工具箱按完整描述符识别此类工具，未指定分类时归入「图像处理」。专用分类、名称和图标由 [工具箱目录](../../source/ui/toolbox_catalog.cpp) 提供。

属性窗口、流程设置和综合配置的参数预览按所选调用读取图像。图像源优先显示声明的主输出，普通处理节点优先显示本节点已发布的图像，带检测图层的节点可直接显示参考输入及图层。没有图像输出时，按 `image_geometry.reference` 选择参考输入。未声明参考图时，唯一图像输入可直接查看，多路输入须手选。绑定顺序和上游节点的输出顺序均不决定参考图。

输入选择使用消费节点及 `InputId`，图像输出使用生产节点及 `OutputId`。即使两路输入来自同一上游端口，也可分别选择。切换轮次后，预览沿当次调用的绑定记录重新读图。按有效端口声明判断单路或多路，按本次调用的实际值过滤候选。`Some(image)` 与通过 `WrapOptional` 绑定的图像都可查看。`None` 没有可显示的像素，不会导致另一路自动成为参考图。

可选值只在[读取预览像素](../../source/ui/preview_image.hpp)时解包一层。绑定、选择器及几何契约保持原类型。`image_geometry.reference` 仍须声明直接 `Image` 端口。手选或推断出的输入只用于查看，叠加和区域继承仍须验证来源、帧和像素网格。详细实现见[运行图像](../../source/ui/run_image.cpp)。

声明 `image_geometry` 后，通用配置窗口提供「结果显示」页。用 `descriptor_fields::output("fit", DataType::circle2d(), pixels)` 声明像素圆，编辑器即可在参考图上绘制圆，在历史摘要中显示圆心和半径。仅发布几何值时不需要额外生成一幅带标记的图像。

| `OutputDescriptor::display_items` | 直接输出类型 | 自动声明条件 |
| --- | --- | --- |
| `points`、`lines`、`circles` | 分别为 `Point2D`、`Line2D`、`Circle2D` | 端口单位为 `Pixel` |
| `regions`、`masks` | 分别为 `Region2D`、`RasterMask` | 端口单位为 `Pixel` 或未指定 |
| `text` | `String` | 由工具显式声明 |

注册时检查已知显示项与输出类型。手动声明的空间显示项允许端口单位未指定，绘制时仍要求实际值使用可对齐的像素坐标。掩膜像素须保留参考图的来源，声明为对齐输出后还会在发布时校验。只有实际的字符串文字图层可以跳过底图对齐检查。Blob 逐体结果保留专用图层与选择交互。未知扩展 ID 可以保留，通用绘制器不会猜测它的含义。

复用分割区域时，在完整描述符声明 `ToolDescriptor::region_inputs`，并在 `specialize` 中同步更新有效的区域参数、掩膜图像、屏蔽区、变换和掩膜资源槽。

- 将主区域标为 `ParameterRole::Region`。新建节点时，框架按初始模式检查尚未绑定的必填像素区域。没有默认值或自定义校验器时，才尝试以 `Exact` 常量绑定全图。若限定了坐标系，方案须已有对应的像素图像坐标系。候选值须同时通过区域能力校验（包括全图形状与默认边界策略 `Reject`）和 `validate_parameter_value`。例如 `allowed_values` 只允许指定矩形时，保留待配置状态，用户可手动选择合法区域。已有绑定和声明的默认值保持不变。
- 特化后保留 `mask_image` 表示掩膜替代主区域。局部屏蔽以全图为底，区域参数须接受 `Optional<Region2D>` 类型的单个 `Constant` 来源和 `Exact` 转换，不能要求非空的缺失原因列表。若声明了区域能力，须支持 `FullImage`。无特化回调的工具在注册时检查，具有多种模式的工具按当前生效的描述符[校验投影条件](../../include/visionpro/core/region_inputs.hpp)。不兼容时报告 `InvalidDescriptor`，指出工具、区域参数和掩膜端口。
- 局部校验、方案校验与执行快照在[副本](../../source/workflow/image_roi.cpp)上保留屏蔽区及其资源，停用原主区域依赖。保存仍使用原始绑定，切回几何模式后重新校验。`RegionProjection` 单独描述可由配置重建的区域输出。
- 图像模式的区域参数未绑定时使用当前模式的默认值。显式 `None` 保留在执行快照中，覆盖默认局部屏蔽，仍受 `allow_bound_none` 约束。必填的 `Optional<Region2D>` 必须提供绑定。空来源列表不能表示 `None`。
- 草稿预览按当前模式读取屏蔽区和放置变换的默认值。显式空字符串或允许的 `None` 可分别清除默认屏蔽或变换。已订阅但没有本轮值时，预览返回 `InputUnavailable`。
- 主区域、本地屏蔽区与外部屏蔽共用 `mask_resource`。预览和执行按该字段声明的槽标识查找掩膜。内置分割工具使用 `mask`，其他工具可声明不同的槽名。用 `RegionInputs::shield_resources` 从常量屏蔽文本提取文件引用。各处必须指向同一资源且版本兼容。动态订阅或暂时无法解析的来源保留已有绑定，执行时按本轮屏蔽内容使用文件。确认没有使用者时解除绑定。

图层默认值和文字模板由 [显示定义](../../source/ui/module_display.cpp) 提供。新增配置应覆盖默认值、切换后恢复、订阅、撤销、重开以及无 GUI 执行。

## 参数复制与重置

[参数迁移](../../source/ui/parameter_transfer.cpp)按工具 ID、配置版本、有效模式和参数 ID 匹配。未绑定的参数按当前有效默认值读取。源端的动态订阅不取值。目标的结构设置、输入、区域、坐标系、资源、显示、判定、变量映射和执行策略保持不变。候选配置校验通过后以一次草稿事务提交，无差异时不新增撤销记录。

| 工具 | 可迁移内容 |
| --- | --- |
| 图像二值化 | 同方法下的有效算法常量，硬阈值包括低、高阈值。保留方法、区域类型、输出开关及休眠字段。 |
| Blob 分析 | 同阈值方式下的有效阈值、查找个数和双方已经启用的筛选范围。保留筛选开关和所有 `judge_*` 判定设置。 |
| 条件检测 | 优先匹配条件 ID，其次匹配两边唯一且非空的同名行。数值类型必须相同。上下限逐端检查，只有双方均手填时才迁移。 |
| 格式化 | 仅顶层字段分隔符和数组分隔符。行、片段、结束符和来源保持原值。 |
| 普通分支、条件分支、图像源、输出图像、发送数据 | 路由、出口、设备、文件、触发和发送配置均不迁移。这些工具当前没有列入复制范围的独立参数。 |

右键重置与属性页共用[参数恢复命令](../../source/ui/editor_inspector.cpp)。它按 `ParameterRole::Algorithm`、必填性、默认值和已保存绑定判断，包含符合条件的休眠参数。重特化后仍需满足必填项和绑定约束。解除订阅须确认。

## 节点开发检查

1. 为每个点、线、圆或位姿选择既有类型，说明输出坐标系、长度单位及角度约定。
2. 声明固定参数、可订阅参数和改变有效输入输出的结构参数，列明配置版本。
3. 为无目标、未执行和执行失败分别列出仍有效的数量、缺失输出及原因。
4. 指定 ROI 来源、修正顺序、屏蔽区与掩膜语义，将成员计算交给已有区域求值层。
5. 指定显示读取的输出、作用域和调用，验证预览及存图期间输入像素保持只读。
6. 写明复用的组件和本节点负责的计算、结果封装及显示内容。
7. 核对已有 Schema、输出和嵌套字段的身份，验证旧配置及其绑定能保存、重载并重新执行。

## 公共能力及调用方

| 能力 | 已有实现与调用方 | 复用边界 |
| --- | --- | --- |
| 输入图像格式校验 | 运行值解析、图像触发、Blob 和二值化调用 [validate_image_support](../../source/core/tool_descriptor.cpp)。 | 支持的像素类型和通道来自有效描述符。 |
| OpenCV 与发布图像的转换 | 图像解码、Blob、二值化和输出渲染使用 [opencv_image](../../source/tools/vision/opencv_image.hpp)。 | 桥接函数显式处理通道、步长与拥有的副本；以原帧为模板生成结果时保留来源信息。 |
| 通道转换与拼接 | 图像源与输出渲染复用 [image_source_pixels](../../source/tools/image_source_pixels.cpp) 的 `convert`。 | `stitch` 用于图像源的序列拼接，其前帧状态由图像源管理。 |
| ROI 继承与屏蔽 | Blob、二值化和预览使用[区域求值](../../source/tools/vision/roi.cpp)，静态掩膜解码及成员处理见 [roi_mask](../../source/tools/vision/roi_mask.cpp)。 | 求值传入显式区域、当次来源和资源。图像型 ROI 的像素规则由使用它的节点声明。 |
| 二值化几何记录 | 描述符声明和执行发布共用 [region_geometry](../../source/tools/vision/region_geometry.cpp)。 | 矩形轴长、圆环直径和有符号角度用于原有结果记录。ROI 栅格化使用像素成员规则，Qt 路径绘制使用显示坐标。 |
| 显示样式输入 | [公共显示设置](../../source/ui/module_display_settings.cpp)和[输出前项](../../source/ui/image_output_settings.cpp)直接调用[样式编辑器](../../source/ui/display_style_editor.cpp)。 | 两处使用同一 `DisplayItemStyle`；确认后由各自的回调写入节点前项或布局显示设置，取消时不产生编辑。 |
| 预览与归档渲染 | [工作台预览](../../source/ui/run_image.cpp)解析选中记录，[输出渲染](../../source/tools/vision/image_output_render.cpp)使用本次调用冻结的输入和样式。 | 工作台绘制可开关的显示层；输出图像节点按配置生成独立的渲染像素，供绑定、输出和归档使用。 |
