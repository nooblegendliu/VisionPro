# 节点目录与公共契约验收

> 历史记录。原记录和证据按当时的范围保留；未注明精确被测版本的记录使用冻结资料查阅。[历史索引](README.md) · [当前入口](../README.md)

核对基线为 `codex/solution-orchestration` 的 `decba5d131bd99acb9ff6947454bb6126e1b8fc3`。改动前工作区仅有未跟踪的本机 `CMakeUserPresets.json`。本轮覆盖工具发现、样式编辑及几何结果契约，使用 2026-11-30 的 Windows x64 Release 构建。

## 注册与迁移清单

下表取自应用装配及工具箱的中文名称映射。每个已注册类型在两种视图中均按原 ID 从方案加载，并通过完整注册表校验和运行。“新建目录”列描述从工具箱新增节点的资格。正式类型对应当前三个产品节点，Demo 对应模拟注册项，其余可运行能力按实验节点管理。MVS 开关影响图像源的设备后端。[装配与分类](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/source/app/tool_catalog.cpp) · [显示名称](../../source/ui/toolbox_catalog.cpp) · [真实注册表检查](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/tool_catalog_tests.cpp)

| 工具 ID | 展示名 | 注册条件 | 成熟度 | 新建目录 |
| --- | --- | --- | --- | --- |
| `visionpro.image.output` | 输出图像 | OpenCV | Production | 标准、开发 |
| `visionpro.image.source` | 图像源 | 所有构建 | Production | 标准、开发 |
| `visionpro.image.threshold` | 图像二值化 | OpenCV | Production | 标准、开发 |
| `visionpro.calc.int64` | 整数计算 | 所有构建 | Experimental | 开发 |
| `visionpro.calc.int64_accumulate` | 整数累加 | 所有构建 | Experimental | 开发 |
| `visionpro.calibration.fit` | 平面标定 | OpenCV | Experimental | 开发 |
| `visionpro.format.float64_list` | 浮点数格式化 | 所有构建 | Experimental | 开发 |
| `visionpro.format.int64_list` | 整数格式化 | 所有构建 | Experimental | 开发 |
| `visionpro.geometry.map_point` | 点坐标转换 | OpenCV | Experimental | 开发 |
| `visionpro.image.blob` | 连通域分析 | OpenCV | Experimental | 开发 |
| `visionpro.image.class_map` | 灰度分类 | OpenCV | Experimental | 开发 |
| `visionpro.judge.float_range` | 浮点范围判断 | 所有构建 | Experimental | 开发 |
| `visionpro.judge.integer_range` | 整数范围判断 | 所有构建 | Experimental | 开发 |
| `visionpro.list.blob_at` | 连通域取项 | OpenCV | Experimental | 开发 |
| `visionpro.list.int64_at` | 整数列表取项 | 所有构建 | Experimental | 开发 |
| `visionpro.locate.template_translation` | 模板定位 | OpenCV | Experimental | 开发 |
| `visionpro.logic.and` | 逻辑与 | 所有构建 | Experimental | 开发 |
| `visionpro.logic.condition` | 条件分支 | 所有构建 | Experimental | 开发 |
| `visionpro.measure.color_mean` | 颜色测量 | OpenCV | Experimental | 开发 |
| `visionpro.measure.distance` | 两点测距 | OpenCV | Experimental | 开发 |
| `visionpro.plc.read` | PLC 读取 | 所有构建 | Experimental | 开发 |
| `visionpro.plc.write` | PLC 写入 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.global_read_int64` | 读取全局整数 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.global_read_many_int64` | 批量读取整数 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.global_write_int64` | 写入全局整数 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.join_dimensions` | 工件尺寸汇合 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_receive_dimensions` | 接收尺寸 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_receive_fragment` | 接收测量片段 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_receive_text` | 接收文本 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_send_dimensions` | 发送尺寸 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_send_fragment` | 发送测量片段 | 所有构建 | Experimental | 开发 |
| `visionpro.shared.queue_send_text` | 发送文本 | 所有构建 | Experimental | 开发 |
| `visionpro.tcp.receive` | TCP 接收 | 所有构建 | Experimental | 开发 |
| `visionpro.tcp.send` | TCP 发送 | 所有构建 | Experimental | 开发 |
| `visionpro.text.encode_utf8` | UTF-8 编码 | 所有构建 | Experimental | 开发 |
| `visionpro.sim.add` | 模拟加法 | 所有构建 | Demo | 开发 |
| `visionpro.sim.call_count` | 模拟调用计数 | 所有构建 | Demo | 开发 |
| `visionpro.sim.collect` | 模拟集合 | 所有构建 | Demo | 开发 |
| `visionpro.sim.deliver` | 模拟传递 | 所有构建 | Demo | 开发 |
| `visionpro.sim.file_byte` | 模拟读取字节 | 所有构建 | Demo | 开发 |
| `visionpro.sim.select` | 模拟分支 | 所有构建 | Demo | 开发 |

| 其他身份 | 入口与旧方案处理 |
| --- | --- |
| `@group`、`@loop` | 标准和开发目录都提供工具组和循环，也可从流程菜单创建。编辑器直接创建结构节点。 |
| `visionpro.image.read_file` | 历史本地文件采集由迁移器转换为图像源。 |
| `visionpro.camera.acquire` | 历史相机采集由迁移器转换为相机来源。 |
| `visionpro.camera.frame` | 历史触发帧由迁移器转换为使用本轮输入帧的来源。 |

上述三个采集旧 ID 均由加载和导入处理，最终应用注册表中没有这三个 ID。现有注册项中没有 Legacy 类型。[采集迁移](../../source/infrastructure/solution_image_source.cpp)

## 基线与回归场景

修改前在已有 `out/build/s67-gui` 执行 `ctest -C Release -N` 发现 188 项。基线专项 14/14 通过，覆盖 `core.geometry`、`core.tool_registry`、`infrastructure.solution_transfer`、`infrastructure.subgraph_package`、`infrastructure.image_archive_local`、`app.image_binarization_save`、`app.image_source_entries`、`app.vision_roundtrip`、`tools.roi_runtime`、`tools.threshold`、`tools.image_output` 和工作台、属性、视觉三组 Qt 测试。

| 阶段与场景 | 可复核的行为 |
| --- | --- |
| N0 · 三节点样例 | 图像源 v1 → 二值化 v3 → 输出图像 v1。19 × 9 Mono8 样例按低／高阈值 50／150 处理，解码落盘 BMP 并逐像素核对。固定检查还覆盖反选、图形／图像 ROI、屏蔽、各阈值方式与 v2 迁移。旧单阈值行为由 `tools.threshold` 覆盖。[CLI 样例测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/image_binarization_tests.py) |
| N1 · 分类与特化 | `app.tool_catalog` 核对真实注册集合和二值化的方式／掩膜特化。在启用 OpenCV 的构建中，它将三个正式节点的描述符副本改为 Demo，再用同一三节点样例创建快照，逐项核对特化后的 Schema 版本、主图输出、资源槽和副作用，最后用原 Production 注册表验证完整契约并创建实例。`core.tool_registry` 覆盖四种成熟度与两种目录视图。 |
| N2 · 工具抽屉与旧方案 | `visionpro_workspace_tests`、`visionpro_editor_tests`、`visionpro_visual_tests` 覆盖标准／开发视图、搜索、快捷插入、拖放、视图记忆、旧方案与历史。复制、撤销、导入仍使用原模型；输出前项列表和绑定选择器读取实际前驱。[工具箱回归](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/workspace_tests.cpp) · [编辑操作](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/editor_tests.cpp) |
| N3 · 样式与像素 | `visionpro_inspector_tests` 从两个实际节点确认、取消和撤销样式。`tools.image_output` 与 `visionpro_visual_tests` 分别核对输出渲染及二值化显示设置往返与历史。[属性编辑](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/inspector_tests.cpp) · [公共能力复用矩阵](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/design/node-common-contract.md#%E5%85%AC%E5%85%B1%E8%83%BD%E5%8A%9B%E5%8F%8A%E8%B0%83%E7%94%A8%E6%96%B9) |
| N4 · 几何与缺值 | `tools.threshold_geometry` 在同一配置快照的两轮执行中追踪订阅，验证坐标、变换、直径、不可表达的形状及历史结果。已有 `core.geometry`、`tools.roi`、`tools.threshold` 和 CLI 样例分别覆盖单位不匹配、区域继承、配置兼容与掩膜端口移除。[专项测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/tools/threshold_tests.cpp) |

### N5 · 实测结果

三组均为 Windows x64、MSVC 19.51.36248、Ninja、Release，启用 CTest。桌面使用 Qt Widgets 6.11.1、QtNodes 3.0.16。启用视觉的两组均使用 OpenCV 4.14.0-pre。

| 构建目录 | GUI / OpenCV / MVS | 首轮全量 | 在正常 Windows 用户环境复测 | 已验证 |
| --- | --- | --- | --- | --- |
| `out/build/s67-gui` | 开 / 开 / 开 | 182/190 | 8/8 | **190/190** |
| `out/build/node-design-cv` | 关 / 开 / 关 | 160/165 | 5/5 | **165/165** |
| `out/build/s67-headless` | 关 / 关 / 关 | 134/138 | 4/4 | **138/138** |

首轮受限环境中失败的项目涉及本机 TCP、Modbus 和 FTP 回环服务或 Windows 测试凭据。同一构建执行 `ctest --test-dir <目录> -C Release --rerun-failed --output-on-failure --no-tests=error` 后，上表所有失败项均通过。MVS 开启配置覆盖了适配层编译、设备枚举路径和测试帧拷贝；采集与通信集成使用模拟设备或回环对端。真实相机、现场 PLC／FTP 以及同版本厂商软件对照仍待相应环境验收。[构建与复现命令](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/development.md#1-%E5%BD%93%E5%89%8D%E9%98%B6%E6%AE%B5)

桌面专项 `core.tool_registry`、`app.tool_catalog`、`tools.threshold_geometry`、`visionpro_editor_tests`、`visionpro_inspector_tests`、`visionpro_visual_tests`、`visionpro_workspace_tests` 共 7/7 通过。用原生 Windows 后端另行运行 `visionpro_workspace_tests -platform windows workspace_visual_states`，核对 1440 × 800 窗口中的中文目录切换、三个正式工具、两个结构入口和旧 S6 检测方案。[原生工作台截图](../acceptance/node-design-standard.png)

将原样的三节点示例复制到临时目录，执行 `visionpro_cli run` 后，三个节点执行成功。读回的 19 × 9 Mono8 BMP 有 97 个白像素、74 个黑像素，去掉行填充的 171 字节与二值化节点发布的 `image_data` 完全一致。[示例方案](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/samples/image-binarization/solution.json)

提交前按 A01–A20 复核差异，为三个正式节点补充成熟度变动前后的资源与执行契约检查。三个构建分别重新编译 `visionpro_tool_catalog_tests` 并运行 `ctest -C Release -R '^app\.tool_catalog$'`，均为 1/1 通过。
