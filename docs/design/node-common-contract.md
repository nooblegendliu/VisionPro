# 节点共性契约

GUI 和 CLI 使用 `make_production_tool_registry()` 装配正式节点。Group 和 Loop 由流程结构表达。新增节点时声明稳定工具 ID、配置版本、输入输出类型和错误语义，运行实例读取冻结配置。固定参数在构建快照时解析；允许运行时订阅的参数由描述符逐项声明。影响端口、资源或执行能力的结构设置决定特化后的有效描述符。

绑定以稳定 ID 和结构化选择步骤表示。列表固定下标从 0 开始；动态下标、类型转换与缺值策略由目标端口显式允许。绑定验证应能在还没有运行结果时按描述符完成。数据的持久化、版本和所有权见[数据模型](../data-model.md)，执行、取消和当轮来源见[执行契约](execution-model.md)。[正式装配](../../source/app/production_tool_catalog.cpp) · [描述符接口](../../include/visionpro/core/tool_descriptor.hpp)

## 坐标与变换

点使用 `Point2D`，线段的两个端点使用 `Line2D`，圆的圆心与半径使用 `Circle2D`，带方向的位置使用 `Pose2D`。点携带坐标系 ID 和单位。两点构成线段时必须处于同一坐标系并使用同一单位。采集图、裁剪图和物理坐标之间的映射需要明确声明。可用 `validate_line`、`validate_transform_chain` 和 `map_point` 检查坐标系或单位不匹配的输入。[几何类型与校验接口](../../include/visionpro/core/geometry.hpp)

核心角度使用弧度，正角从当前坐标系的 +x 轴转向 +y 轴。图像坐标以像素中心为基准，x 向右、y 向下，正角在图上为顺时针。物理坐标按声明的坐标轴解释方向。节点导出标量角度时，要在该字段的契约中注明单位、方向和取值区间。[坐标系定义](../../include/visionpro/core/coordinate.hpp)

`Transform2D` 将 `from/from_unit` 的点映射到 `to/to_unit`，齐次矩阵按行存储，左乘列向量。先旋转再平移对应 `T × R × p`。例如矩阵 `[0,-1,10; 1,0,20; 0,0,1]` 将源点 (2,3) 映射到目标点 (7,22)。变换链要逐段核对坐标系、单位和有效域。需要反向映射时使用显式求逆接口；有标定资源或受限有效域的逆变换需要专门的后端策略。[变换实现](../../source/core/geometry.cpp)

## ROI、掩膜与几何结果

ROI 可继承本轮的目标框或有效区域。前者随目标移动和转动，后者继承上游的搜索范围。无目标或索引越界时，消费方按必需区域的绑定规则处理。图像交互见[工作台](workbench.md)。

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
cutoff.default_value = ConfigValue::integer(128);
cutoff.constraints.integer_range = IntegerRange{0, 255};
tool.parameters.push_back(std::move(cutoff));
```

示例使用 [descriptor_fields](../../source/tools/vision/descriptor_fields.hpp) 的帮助函数。需要专门的页面顺序、折叠分组或复合表格时，在 [模块配置注册表](../../source/ui/module_config.cpp) 添加工具类型与版本对应的声明。图层默认值和文字模板由 [显示定义](../../source/ui/module_display.cpp) 提供。新增配置应覆盖默认值、切换后恢复、订阅、撤销、重开以及无 GUI 执行。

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
