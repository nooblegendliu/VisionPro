# 旧实验节点退役方案

桌面和 CLI 已统一使用正式注册表。下文记录本次实施结果及退役前的分析和执行方案。

## 实施结果（2026-12-10）

- 已删除 32 个实验节点的实现和完整目录装配，6 个 Demo 移至画布测试夹具。核对 Ninja 最终链接命令，GUI 和 CLI 均链接 `visionpro_product_catalog`，使用正式工具和共用支持库。[产品注册表](../../source/app/production_tool_catalog.cpp) · [Demo 夹具](../../tests/fixtures/simulation)
- Windows x64 Release 桌面无参数启动显示「未命名方案」，打开 Blob 样例显示「Blob 分析验证」。8 个在用方案的 16 个流程合计 55 个工具节点，全部使用正式类型。仓库保留 `s4` 的旧图像配置、`s6-concurrency` 的未知节点诊断、`s6-calculation` 的绑定保存样例和原 `s6-communication` 设备快照。其余退役样例及阶段脚本可从原提交取回。[当前样例](../../samples) · [兼容夹具](../../tests/fixtures/historical-samples) · [退役前的样例](https://github.com/nooblegendliu/VisionPro/tree/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/samples)
- 原累加节点的 CLI 运行返回 `UnknownTool`，诊断包含节点和工具 ID，原文件哈希相同。对另一份旧计算方案的临时副本显式保存后，节点 ID、配置、绑定及控制边逐项一致。
- 分支、格式化和发送样例已通过正式 CLI 核对。通信样例使用本机对端核对 TCP 原始正文、寄存器 16 的 FC06 写入值 4660，以及同一连接的 CRLF 心跳应答。相机、PLC 和设备管理的维护用例保留为可选的编译目标。[通信样例](../../samples/s6-communication/README.md) · [设备专项入口](../development.md)
- 清理后的 Windows x64 Release 构建中，启用 OpenCV 的 GUI、CLI 均编译通过，`app.production_catalog`、`app.production_dependency_smoke` 和 `app.image_binarization_save` 全部通过，共 4.42 秒。关闭 Qt、OpenCV 和 MVS 的 CLI 构建中，前两项全部通过，共 1.24 秒。[关键节点断言](../../tests/app/production_dependency_tests.cpp) · [CLI 像素核对](../../tests/app/image_binarization_tests.py)

复查全部 32 个退役 ID 后，产品源码仅在设备迁移里按旧 PLC 读写及 TCP 发送 ID 识别旧配置。已删除成熟度分类、类别图专用 Record 校验、CLI 标签栅格摘要和桌面调色板，以及依赖已删除节点的阶段用例和构建依赖。正式输出图像的 `bounds`、`centroids` 端口仍使用原 Blob 组件类型，布局中的 `class_palette` 仍可随旧方案保存。通用流程和设备维护目标按需构建。[设备迁移](../../source/infrastructure/plc_migration.cpp) · [Blob 组件契约](../../source/tools/vision/blob_component_contract.cpp) · [测试入口](../../tests/README.md)

## 实施前的项目状态

截至 2026-12-10，当前分支为 `codex/solution-orchestration`，HEAD 为 `d3d1ab2`。以下统计取自包含未提交设备管理改动的工作树。C1 已完成正式节点的独立链接，产品入口仍使用完整注册表。桌面默认只展示正式工具，切换开发目录后仍可新建、加载并运行实验节点。[正式注册表](../../source/app/production_tool_catalog.cpp) · [完整注册表](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/source/app/tool_catalog.cpp) · [GUI 入口](../../source/ui/main.cpp) · [CLI 入口](../../source/app/main.cpp)

| 构建 | 正式 | 实验 | Demo | 已注册合计 |
| --- | ---: | ---: | ---: | ---: |
| 启用 OpenCV | 8 | 32 | 6 | 46 |
| 关闭 OpenCV | 5 | 24 | 6 | 35 |

保留图像源、条件检测、分支、格式化、发送数据。启用 OpenCV 时另有图像二值化、Blob 分析和输出图像。工具组、循环属于流程结构，由工具箱独立添加。设备管理、事件触发和共享数据服务也是独立能力，图像源和发送数据仍使用这些服务。[工具箱](../../source/ui/workspace_toolbox.cpp) · [工具目标](../../source/tools/CMakeLists.txt)

## 删除范围和功能影响

| 范围 | 建议处理 |
| --- | --- |
| 24 个基础实验节点 | 删除旧 TCP/PLC 收发、UTF-8 编码、整数计算和累加、布尔逻辑、两种列表格式化、10 个共享读写与队列工具、整数列表取项及两种范围判断的工厂和专属实现。 |
| 8 个依赖 OpenCV 的实验节点 | 删除旧 Blob、Blob 列表取项、平面标定、点坐标变换、距离测量、模板平移定位、颜色均值和类别图。旧 Blob 的 ID 是 `visionpro.image.blob`，正式 Blob 分析的 ID 是 `visionpro.locate.blob_analysis`，两者的输出结构不同。 |
| 6 个 Demo | 建议一并退出产品目录。桌面启动复用“新建方案”的空工作流及像素坐标系。确有既有测试仍需模拟执行时，仅在测试目标中编译实际使用的夹具。模拟相机和模拟控制器仍服务于设备管理。 |
| 已迁移的旧采集入口 | `image.read_file`、`camera.acquire`、`camera.frame` 已由加载器迁移至正式图像源，未计入上述 32 项。保留已有配置转换、图像解码和相机适配，在最后一个调用方移除后清理旧节点工厂。 |

退役后，原来在流程里同步读 PLC、接收 TCP 或消费队列的位置将失去对应节点。设备事件和 PLC 轮询可用来设计新方案，但它们的触发时机与流程内取值不同。旧 TCP 发送还可能使用长度头，正式发送可直接写正文。对含这些节点的存量方案，沿用已有的 `UnknownTool` 诊断，保留节点、绑定、连线和原文件，让使用者明确选择如何修改。已有图像源、阈值和输出图像的确定性版本迁移继续使用。未知节点与未知清单字段沿用各自的保存规则，现有 `can_save()` 表示清单能否完整重编码。[加载与诊断](../../source/infrastructure/solution_file.cpp) · [节点校验](../../source/workflow/validation.cpp) · [旧采集迁移](../../source/infrastructure/solution_image_source.cpp) · [PLC 地址迁移](../../source/infrastructure/plc_migration.cpp)

## 样例处置

逐个读取 `samples/*/solution.json` 中的工具类型，20 个方案有 16 个引用实验节点。统计按方案中的节点配置计数，资源适配器、参数 Schema 和 Group/Loop 不计入。

| 方案 | 处理与验收依据 |
| --- | --- |
| `blob-analysis`、`condition-detection`、`image-binarization`、`s6-camera`（4 个） | 直接保留。四个方案保存的节点均为正式类型。部分测试脚本会在运行时另造旧节点，也要单独清理。 |
| `integer-branch`、`formatting`、`send-data`（3 个） | 分支样例用正式条件检测做数值判断，用选中出口和下游实际调用次数验证按位分流与汇合。格式化样例直接核对输出文本及 UTF-8 字节。发送样例保留实际入队，移除用于读回的实验节点，使用现有共享服务核对消息内容和入队次数。 |
| `s6-communication`（1 个） | 保留正在维护的设备定义。重写对外样例，分别展示正式发送、设备事件接收。现有迁移只将 PLC 地址归入设备，仍依赖旧节点同步读写的案例应撤下原有运行说明。 |
| `s4`、`f3-solution-graph` 和其余 10 个依赖实验节点的 `s6-*`（12 个） | 从当前产品可运行样例中退役。先替换仍由关键测试借用的图片、叠加端口和流程，再清理样例目录及复现命令。各阶段验收记录注明适用版本。Group、Loop、并发和跨流程编排的执行代码继续保留。 |

`app.image_output_*` 从 S4 构造旧 Blob 的 `bounds` 绑定，可改为正式 Blob 的 `items` 和图像输出的 `blob_aabbs`。`app.blob_analysis` 的 Python 脚本末段临时创建了两个旧范围判断节点，可直接断言 Blob 字段，或用正式条件检测验证下游绑定。设备迁移夹具也实际调用旧 PLC 节点，保留的设备用例应据其真实收发方式更新。[输出图像测试](../../tests/app/image_output_cli_tests.py) · [Blob 测试](../../tests/app/blob_analysis_tests.py) · [发送的队列断言](../../tests/tools/send_data_tests.cpp) · [设备迁移夹具](../../tests/app/fixtures/legacy-plc.json)

## 实施顺序

1. **先让产品入口摆脱旧节点。** 桌面无参数启动复用空方案构造，有参数时打开指定方案。改写上表仍随产品交付的样例、测试夹具和运行说明。设备管理正在修改的文件以当前工作树为基础，保留其中对设备定义、地址、触发和发送的改动。[旧启动画布](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/source/ui/canvas_example.cpp) · [新建方案](../../source/ui/editor_window.cpp)
2. **统一装配。** GUI 和 CLI 均使用 `make_production_tool_registry()` 并链接 `visionpro_product_catalog`。移除开发目录菜单、偏好读取、旧工具卡片和 CLI 帮助中的旧类型。核对启用 OpenCV 的桌面可新建 8 个正式节点及 Group/Loop，CLI 可运行正式样例。关闭 OpenCV 的构建应有 5 个正式节点。[应用构建](../../source/app/CMakeLists.txt) · [桌面构建](../../source/ui/CMakeLists.txt)
3. **按依赖删除实现。** 先让保留的节点测试直接链接正式工具，再删除完整注册表、实验库、专属界面分支及只服务于退役节点的测试目标。检查 ROI 预览、运行图像、属性面板和帮助中的旧 ID。保留正式发送使用的通信 worker、正式图像源使用的解码、ROI 几何，以及输出图像的 `bounds`、`centroids` 端口仍声明的旧 Blob 数据类型。子图导入沿用已有的缺失工具诊断。同步 README、开发文档和样例入口。[工具构建](../../source/tools/CMakeLists.txt) · [输出图像端口](../../source/tools/vision/image_output_model.cpp) · [子图导入](../../source/infrastructure/subgraph_package.cpp)
4. **合并重复检查。** 文件内容与版本在加载入口处理，工具和绑定在建立执行快照时校验。当轮输入缺失、取消、算法或设备 I/O 失败由实际执行位置报告。删除第二份节点分类表及“未分类即实验”的回退逻辑。对已在快照中验证的静态配置，节点执行时直接使用。对退役 ID，现有的注册表查询和诊断足以处理，无须逐项加黑名单或占位节点。

## 关键节点验证

本次分析在当前 Windows x64 Release、OpenCV 开启的 `out/build/s67-gui` 中核对构建。该目录登记了 235 项 CTest，本次只选取下表 3 项，全部通过。关闭 OpenCV 时 5 个节点的运行证据来自先前的 C1 验收。[独立装配验收](../acceptance/node-dependency-extraction.md)

| 现有 CTest | 证明的行为 |
| --- | --- |
| `app.production_catalog` | 正式注册表包含预期节点，每个描述符可由对应注册项校验。 |
| `app.production_dependency_smoke` | 8 个正式节点在同一流程实际运行。固定图有 63 个前景像素、3 个 Blob，PNG 落盘，命中分支并实际写入一次全局变量。下一轮缺值时不会重发上一轮结果。 |
| `app.image_binarization_save` | 真实 CLI 加载磁盘样例，通过图像源、二值化和输出图像保存 BMP，核对像素、ROI 与掩膜。 |

建议以这三项作为启用 OpenCV 时的默认项目测试，关闭 OpenCV 时用前两项覆盖五个正式节点。CMake 默认测试入口只登记关键节点用例，取消旧节点专属目标。既有框架、设备专项测试源码保留供对应模块维护。实际变更某个正式节点算法、规则或发送方式时，只追加该节点现有的针对性用例，例如 `tools.blob_analysis_algorithm` 或 `tools.send_data`。切换注册表时一次性复核桌面启动、工具箱、含旧节点方案的诊断及原文件完整性，并从 Ninja 的最终链接命令核对 GUI/CLI 的依赖。

在配置好 OpenCV 和 Python 的 MSVC 开发终端，可用以下命令复现本轮验证。

```powershell
cmake --build out/build/s67-gui --target visionpro_cli visionpro_production_dependency_tests --parallel 4
ctest --test-dir out/build/s67-gui -C Release -R '^app\.(production_catalog|production_dependency_smoke|image_binarization_save)$' --no-tests=error --output-on-failure
```

完成退役时，GUI/CLI 的最终链接应仅保留正式节点工厂，仍列为可运行的样例应只使用正式节点，关键测试应在产品使用的同一注册表上通过。
