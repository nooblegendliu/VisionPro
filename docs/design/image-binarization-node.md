# 图像二值化

从「图像处理 → 图像二值化」添加 `visionpro.image.threshold`。需要 OpenCV，现行工具配置为 v3。节点收到本轮 Mono8 图像，在有效检测区域分类为前景 255 或背景 0，再按 ROI 外设置得到结果图。前景定义随方式改变。

## 输入、ROI 与参数

「基本参数」订阅 `image`。绘制、继承或绑定静态掩膜资源时使用图形 ROI；图像 ROI 接收当轮 `mask_source`，要求掩膜为 Mono8，尺寸、像素坐标系和裁剪原点与输入一致，非零像素有效。两种方式都扣除适用屏蔽区。上游 `shield_string` 可接入 `shield_source`，向下游同坐标系、同单位的屏蔽区追加位置。运行前校验几何与掩膜，结果叠层的颜色、透明度和文本独立于算法输出。[ROI 公共契约](node-common-contract.md) · [区域实现](../../source/tools/vision/segmentation_roi.cpp)

在「运行参数」选择方式及 ROI 外处理。新建节点默认为硬阈值、ROI 外置黑、输出掩膜打开。切换方式时只启用该方式的参数；均值与 Sauvola 的窗口宽高分别保存。

| 方式和初值 | VisionPro 判定 |
| --- | --- |
| 硬阈值，低 128、高 255 | `L <= H` 取闭区间 `[L,H]`；`L > H` 取 `[H,L]` 的补集。阈值相同只选该灰度。 |
| 均值，15×15、偏移 0、差值 ≥ | 核宽高均为 1–255，可用 15×16 等偶数窗口。有效邻域的背景均值先量化到 8 位，以有符号差值 `p − b` 和偏移量（−255 至 255）比较。支持 ≥、≤、=、≠。 |
| 高斯，核 5、标准差 1、偏移 0、差值 ≥ | 核尺寸 1–255 的奇数，标准差为正。按有效样本重新归一化高斯权重，背景和比较沿用均值方式的量化规则。 |
| Sauvola，15×15、`k = 0.2`、`r = 128`、亮于背景 | 从有效邻域计算均值 `m` 与总体标准差 `s`，`T = m × (1 + k × (s / r − 1))`，要求 `r > 0`。亮于背景取 `p > T`，暗于背景取 `p < T`；等于阈值时为背景。 |
| 自动（Otsu） | 只统计有效 ROI。相同最优方差取第一个阈值，单灰度时阈值为 0。取 `p > T` 为前景。 |

局部方式使用 `BORDER_REFLECT_101`，偶数窗口采用 OpenCV 的默认中心锚点。ROI 外置黑时，屏蔽区同样为 0；选「原图」时，包括屏蔽区在内的 ROI 外像素保留原灰度。全黑图可以是一次成功结果。[描述符](../../source/tools/vision/threshold_model.cpp) · [阈值和邻域实现](../../source/tools/vision/threshold.cpp)

## 输出与桌面配置

| 输出 | 含义 |
| --- | --- |
| `binary`、`image_data`、`image_width`、`image_height`、`pixel_format` | 结果图及逐行紧密排列的像素字节、尺寸和格式码；Mono8 为 17301505。 |
| `roi_mask`、`mask_image` | `roi_mask` 始终表示有效检测成员。打开「输出掩膜」时另外发布 `mask_image` 及其格式和尺寸，供另一节点的图像 ROI 订阅。 |
| `effective_roi`、`detection_box`、`roi_annulus` | 实际使用的图形区域及适用的几何结果。图像 ROI 无 `effective_roi`。圆弧内外径为直径，角度为图像方向下的度数。 |
| `shield_polygons`、`polygon_string`、`shield_string` | 有类型的屏蔽多边形列表、检测多边形坐标串及带版本的 VisionPro 屏蔽区 JSON。屏蔽区空串表示无可附加内容。X/Y 可分别订阅。 |
| `elapsed_ms`、`module_status` | 本轮耗时与执行状态，业务判定单独处理。 |

在「基本参数」绘制 ROI 和屏蔽区。切换到图像型 ROI 后，编辑屏蔽区仍保留原图形。确认整个区域后可一次撤销。「运行参数」按算法列出有效项，恢复默认值时包含隐藏的算法参数。「结果显示」使用[公共显示配置](../data-model.md#模块显示配置)调整检测轮廓、屏蔽区、掩膜及文本样式。文本位置可填写或订阅 X/Y；工作台按选中调用解析，订阅缺失时不显示该项。叠层不会修改 `binary`，后续输出图像可独立生成带标注的文件。[几何字段细则](node-common-contract.md) · [历史查看](workbench.md)

## 迁移和验证

v1 的 Binary 使用 `p > t`，BinaryInverse 使用 `p <= t`，ROI 外恒黑。迁移到 v3 的旧单阈值分支保留原阈值绑定、方向、节点 ID、ROI、资源及原有 `binary`、`roi_mask`、`effective_roi` 端口。v2 共享窗口的值和订阅复制到均值与 Sauvola 两组。旧分支只用于兼容数据，新建节点提供上表五种方式。[迁移与往返](../../tests/infrastructure/solution_roundtrip_tests.cpp)

三节点样例用 50/150 处理 19×9 图像。预期读取到 BMP 97 个白像素、74 个黑像素，逐像素与本轮 `image_data` 一致。默认 CTest 的 `app.image_binarization_save` 检查存图、掩膜及不同阈值方式。算法、ROI 与 Qt 项目见[现行测试入口](../../tests/README.md)。[样例](../../samples/image-binarization/solution.json) · [CLI 像素验证](../../tests/app/image_binarization_tests.py)

海康公开页提供五种方法的参考；同版原厂数值边界仍待核对。对照样本需覆盖正反阈值端点、等阈值、并列 Otsu、偶数窗口锚点和边界舍入，以及在屏蔽区植入亮块对局部统计的影响。彩色输入、ROI 几何编码与控件默认值同样需要原始图、参数和未叠加结果。既往项目回归及海康均值 15×16 样图输入证据可从历史索引查询。[原厂模块页](https://pinfo.hikrobotics.com/hkws/unzip/20260602153721_99404_doc/GUID-DBCA7DED-F21F-44EB-BA0A-1D61CB7CDE45.html) · [历史索引](../history/README.md)
