# Blob 分析基础版验收

基线提交为 `921fc03d5c1ef9ef406956b59984bbe0d5d83a0b`。在 Windows x64 上使用 MSVC 19.51、CMake/Ninja 和 Release 配置。桌面构建使用 Qt 6.11.1、QtNodes 3.0.16、OpenCV 4.14.0-pre。以下数据使用随仓库提供的本地图片、合成像素和框架测试设备。

## 固定输入与实际输出

40 × 30 Mono8 图像上的直接灰度和前序二值化流程均得到 4 个候选、3 个筛选后目标，按面积从大到小为 30、20、12 px²。两条路径的质心逐项相同，总面积 62 px²。输出上限为 2 时得到 30、20，总面积 50 px²，`truncated=true`，按截断前数量判断为 OK。独立 CLI 在另存重载后复现相同结果，并校验了归档文件存在、输入图像摘要不变。[输入、预期及复现命令](../../samples/blob-analysis/README.md) · [CLI 核对程序](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/blob_analysis_tests.py)

## 按场景追溯

| 计划编号 | 验证入口与观察点 |
| --- | --- |
| T01–T05 | `app.blob_analysis` 检查停用筛选保留的错误订阅仅在启用时触发。算法专项逐像素核对非零、单阈值、正反与等值双阈值、ROI 内 Otsu 及单灰度情形。 |
| T06–T08 | 真实节点验证几何继承、placement、图像掩膜和屏蔽区，检查坐标和尺寸错误、空域策略、彩色输入的字段定位。 |
| T09–T15 | 合成图验证互补连通性、孔洞与屏蔽区、单像素和细线的边界几何、矩形/近等边方向、外环/孔洞/多外环及父环索引。遍历非空 3 × 3 二值图在两种连通性下的 1022 个组合。 |
| T16–T20 | 算法与 CLI 分别核对特征区间、稳定次序、可区分的三个数量、截断、NG 单体保留、空列表和可选缺值。 |
| T21–T25 | 同一引擎连续执行有目标和空图，下游索引不能读取上轮记录。CLI 订阅 `items[0].centroid.x`，测试 Real 接受、Integer 拒绝。裁剪/步长用例检查图像身份、打包字节及输入不变，灰度统计读原始像素。 |
| T26–T27 | 构造 102400 个候选和超过 400 万点的轮廓，检查预算诊断。真实流程在成功一轮后，对 2048 × 2048 图像设置 1 ms 超时，等到执行退出再验证没有发布中间结果、前一轮仍可读。重试使用独立的尝试身份。 |
| T28–T30 | Inspector 检查三页参数、阈值显隐、高级折叠、ROI 与样式的确认、取消、撤销，以及执行判定与显示配置的独立性。 |
| T31–T33 | Visual 测试用同一调用的结果驱动图像、表格和结果树，检查排序后高亮、空结果、锁定历史、样式往返、复制和 Group 导入重映射。 |
| T34–T35 | Workspace 测试在 1280 × 720、1440 × 800 窗口下操作三个参数页、高级区和确认按钮。Qt offscreen 使用 100% 和 150% 缩放运行。目录测试核对实际完整集合及旧 Blob 的开发目录身份。 |
| T36–T39 | 图像输出专项核对四种新版叠层、逐体 OK/NG、透明度、通道和裁剪坐标。版本迁移测试覆盖旧输入、资源与样式、子图包、未来版本拒绝；CLI 图像输出回归保留本地、FTP 和打包存图路径。 |
| T40–T42 | 200 × 200 图像产生 10000 个目标，Qt 测试验证倒序首末行、选中高亮及空表和满表间常驻 QWidget/QGraphicsItem 数量相同。固定样例走两条输入路径和截断变体。旧 Blob、旧取项及 Group 测试继续核对整数面积、扫描顺序和旧方案输出。 |

算法参考值、运行期输入和 Qt 验证分别放在[算法专项](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/tools/blob_analysis_algorithm_tests.cpp)、[执行专项](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/tools/blob_analysis_runtime_tests.cpp)、[编辑器用例](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/inspector_tests.cpp)和[结果显示用例](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/visual_tests.cpp)。

## 运行检查

| Release 配置 | 实测结果 |
| --- | --- |
| 桌面、OpenCV、MVS 开启（`s67-gui`） | 最终全量 195/195 通过，133.22 s。之前一次整合运行中，新增运行期测试尚未链接，属性和工作台各有一个未通过的用例。补齐构建并修复 ROI 编辑初始坐标和属性确认按钮后，全套重新运行。 |
| 无 GUI、OpenCV 开启、MVS 关闭（`node-design-cv`） | 修正本机构建目录的 MSVC 头依赖追踪、完整重编。最终构建在沙箱中全量通过 165/170，耗时 40.67 s；5 个本机通信和 FTP 用例在正常用户环境单独复测通过，耗时 24.84 s。早期混合新旧对象的构建不计作验收。 |
| 无 GUI、OpenCV 和 MVS 关闭（`s67-headless`） | 初轮受限环境有 4 个本机通信/FTP 用例失败，单独复测通过。最终源码在正常用户环境全量 138/138 通过，48.23 s。 |

三种构建的日志分别位于各自构建目录的 `blob-ctest-final.log`，无 GUI 的 OpenCV 配置另有 `blob-ctest-loopback.log`。UI 在第二个桌面构建目录 `s66-gui` 独立通过 inspector、visual、workspace 三套测试，并在 150% 缩放下单独运行样例窗体检查。10,000 个目标的 Qt 压力用例整体测得 1069 ms，含算法、表格排序、绘制和 QtTest 初始化。独立算法专项整体测得 261 ms，进程峰值工作集采样为 47140 KiB。这些数值仅描述本机测试进程。

```powershell
ctest --test-dir out/build/s67-gui -C Release -R 'blob_analysis|image_output_v2_migration' --output-on-failure --no-tests=error
ctest --test-dir out/build/s67-gui -C Release -R 'visionpro_(inspector|visual|workspace)_tests' --output-on-failure --no-tests=error
```

本次测量不涉及真实相机或原厂数值对照。软阈值、最大内接矩形、原厂评分和像素超界仍待验证。[v1 行为与资源上限](../design/blob-analysis-node.md)
