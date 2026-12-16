# C1 正式节点独立构建与旧方案兼容性

> 历史记录。原记录和证据按当时的范围保留；未注明精确被测版本的记录使用冻结资料查阅。[历史索引](README.md) · [当前入口](../README.md)

2026-12-07 在 Windows x64、MSVC 19.51、Ninja、Release 上验证。修改基线为 `bef3651213a929d1f8284f5da20f9fe99f41f50d`，结果来自该提交之上的工作区。正式节点有独立注册入口。原 GUI 和 CLI 使用完整注册表，旧样例和持久化格式均未改动。[执行方案](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/c1-node-dependency-extraction.md)

## 符号和构建归属

| 原归属 | 当前归属 | 使用方与保留的行为 |
|---|---|---|
| `communication_tools.cpp` 中的异步 worker | [communication_worker.cpp](../../source/tools/communication_worker.cpp)，`visionpro_communication_runtime` | 正式发送和旧 TCP／PLC 共用取消、完成和退出处理。正式 TCP 发原始正文，旧 TCP 仍使用长度帧。 |
| `read_file.cpp` 的解码与 `vision_tools.cpp` 的旧原点校验 | [image_file_decode.cpp](../../source/tools/vision/image_file_decode.cpp)、[image_origin_contract.cpp](../../source/tools/vision/image_origin_contract.cpp)，`visionpro_vision_support` | 正式图像源、旧读图与预览共用解码。对非零像素原点，正式图像源保留 `CoordinateMismatch`，旧读图与对应预览保留带 `frame_origin` 定位的 `ConstraintViolation`。 |
| 混合视觉注册中的 ROI 校验和旧 Blob 类型 | [region_support.cpp](../../source/tools/vision/region_support.cpp)、[blob_component_contract.cpp](../../source/tools/vision/blob_component_contract.cpp)，`visionpro_vision_support` | 旧 Blob 和输出图像的旧叠加端口继续使用原 v1 Schema。记录字段由 core 按 ID 排序。正式 Blob 的 [结果契约](../../source/tools/vision/blob_analysis_result_contract.hpp) 独立。 |
| 混合视觉注册中的二值化描述符 | [threshold_model.cpp](../../source/tools/vision/threshold_model.cpp)，`visionpro_product_tools` | 两个目录调用同一描述符和工厂，保持 v3 和 Legacy 模式。输出图像仍为 v2。 |
| 混合逻辑、采集、通信与视觉库中的正式实现 | [正式工具目标](../../source/tools/CMakeLists.txt) 及 [正式装配入口](../../source/app/production_tool_catalog.cpp) | 正式装配只收正式工厂。旧聚合继续复用正式函数，原应用目录仍保留实验与 Demo 节点。 |

基线按 OpenCV 开关分别记录每个 `(ToolTypeId, maturity)`。改后的[目录对照测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/tool_catalog_tests.cpp)逐项核对正式、实验和 Demo 集合，并交叉校验正式描述符、Schema 支持及代表性配置的实例创建。

| OpenCV | 正式 | 实验 | Demo | 完整目录 |
|---|---:|---:|---:|---:|
| 开 | 8 | 32 | 6 | 46 |
| 关 | 5 | 24 | 6 | 35 |

## 独立链接和运行

在全新的 `c1-production-on` 和 `c1-production-off` 目录中，第一次构建均只指定 `visionpro_production_dependency_tests`。用 Ninja 的可达输入、最终链接命令和编译数据库核对了源文件归属。两个目标都未链接实验、Demo 库或完整应用注册库，关闭 OpenCV 的链接行也没有 OpenCV。只对本轮移动的正式和公共实现核查重复编译。

| 验证入口 | 可达的工具实现文件数 | 实际运行结果 |
|---|---:|---|
| OpenCV OFF 正式目录 | 12 | 3×1 SDK 内存图像驱动图像源、条件检测、分支、格式化、发送。共享服务读回 `SN-42`，写入一次。 |
| OpenCV ON 正式目录 | 31 | 固定样图驱动全部 8 个正式节点。1200 个二值像素中有 63 个前景像素，得到 3 个 Blob，实际输出 PNG，并验证全局变量写入。两种配置的下一轮均故意缺值，未重复发送，上一轮结果仍可读取。 |
| 桌面独立预览 | 9 | 验证程序仅链接预览及其允许的依赖，未链接正式或旧节点库。调用 `read_preview_image()` 实际得到指定坐标系下的 40×30 Mono8 图像。 |

可在已初始化的 MSVC x64 开发终端复核。启用 OpenCV 时使用仓库要求的 OpenCV 4.14.0-pre 包，设置本机 `OpenCV_DIR`。下例中的 `$b` 指向已经按相应开关配置的构建目录。

```powershell
cmake --build $b --target visionpro_production_dependency_tests --verbose
ctest --test-dir $b -C Release -R '^app\.production_(catalog|dependency_smoke)$' --no-tests=error --output-on-failure
ninja -C $b -t inputs visionpro_production_dependency_tests
ninja -C $b -t commands visionpro_production_dependency_tests | Select-Object -Last 1
```

## 关键回归

| 配置 | 发现与执行 |
|---|---|
| 基线桌面和基础构建 | 既有目录分别发现 204、141 项，各运行原 `app.tool_catalog` 一次，均通过。 |
| 无 GUI，OpenCV OFF、MVS OFF | 发现 145 项，执行 3 项。正式目录、正式工作流、完整目录对照均通过。 |
| 无 GUI，OpenCV ON、MVS OFF | 发现 181 项，执行 2 项。正式目录与正式工作流均通过。 |
| 桌面，OpenCV ON、MVS ON | 构建原 GUI 和 CLI。发现 207 项，选取 12 项 CTest，最终均通过。另单独执行工作台的 `toolbox_category_grid_and_search`，通过。 |
| 无 GUI，OpenCV OFF、MVS OFF、BUILD_TESTING OFF | 在全新 `c1-release-no-tests` 配置构建 `visionpro_product_catalog` 和完整 `visionpro_cli`，核对实际依赖中没有测试夹具。该配置不运行 CTest。 |

桌面选取的测试为 `app.tool_catalog`、`app.preview_dependency`、`app.vision_roundtrip`、`app.send_data`、`app.cli_tcp_communication`、`tools.send_data`、`tools.image_read`、`tools.image_source`、`tools.image_output`、`tools.vision_contracts`、`tools.roi_runtime` 和 `tools.image_output_v2_migration`。其中覆盖旧读图 ID 迁移、旧 Blob 叠加、输出图像迁移和旧 TCP 协议。三个通信测试首次在沙箱内受到 Winsock 10013 限制，随后在允许本机回环的环境原样重跑，3/3 通过。

本地证据在 `out/c1-dependency/`。基线清单为 `baseline-{on,off}-catalog.tsv`，独立目标有 `{on,off,preview}-ninja-inputs.txt`、`*-link.txt`、`*-graph.dot` 和 `closure-summary.txt`。构建日志为 `independent-*.log`、`build-desktop.log`、`build-no-tests.log`；关键结果见 `run-off-final.log`、`run-on.log`、`full-catalog-off.log`、`desktop-key.log`、`desktop-loopback.log`、`roi-migration.log` 和 `desktop-toolbox.log`。不同构建目录的发现数仅用于说明测试环境，不作通过数。

本轮没有运行全套 CTest，也没有连接真实相机或 PLC。旧节点仍用于开发目录、默认 Demo 和部分已保存样例；若后续退役旧注册，还需分别迁移这些使用方。
