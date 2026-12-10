# 测试入口

桌面与 CLI 使用同一个正式节点注册表。启用 `BUILD_TESTING` 后，默认 CTest 登记 `app.production_catalog` 和 `app.production_dependency_smoke`。启用 OpenCV 后再登记 `app.image_binarization_save`，由 Python 3 调用 CLI 加载样例、保存 BMP 并核对像素。

```powershell
cmake --build out/build/s67-gui --target visionpro_cli visionpro_production_dependency_tests
ctest --test-dir out/build/s67-gui -C Release --no-tests=error --output-on-failure
```

## 按需维护

修改具体节点时，可只构建对应的 `visionpro_<节点>_tests`，例如 `visionpro_blob_analysis_algorithm_tests` 或 `visionpro_send_data_tests`。可执行文件位于构建目录下的 `tests/tools`。在 Windows 上直接运行使用 OpenCV、Qt 的专项时，将对应的 Release DLL 目录加入 `PATH`。

设备专项同样按目标构建。相机路由及迁移在 `tests/app`，资源、协议和通信事件在 `tests/infrastructure`。例如 `visionpro_camera_stream_tests migration` 检查相机迁移，`visionpro_communication_automation_tests tcp` 检查 TCP 事件，`visionpro_workflow_signal_lifecycle_tests` 检查真实回环上的忙闲信号。两个通信专项共用测试夹具，由对端写入释放流程，以控制运行重叠和取消时机。

TCP 结束符专项从正式通信样例提取 TCP 端点，在临时方案中将 LF 改为 CRLF，保存重开后通过本机回环逐字节核对回复。

```powershell
cmake --build out/build/s67-gui --target visionpro_cli visionpro_device_migration_fixture
python -B tests/app/tcp_delimited_cli.py out/build/s67-gui/source/app/visionpro_cli.exe out/build/s67-gui/tests/app/visionpro_device_migration_fixture.exe
```

启用 OpenCV 和 QtTest 时，`visionpro_node_ui_tests` 使用正式样例检查节点编辑与结果显示。画布专项独立编译 `fixtures/simulation` 中的 Demo。设备编辑和设备运行分别有 `visionpro_device_editor_tests`、`visionpro_device_runtime_tests` 两个专项。

## 流程与兼容性

`core` 和 `workflow` 的专项按需构建。例如，`visionpro_tool_registry_tests` 检查通用注册表契约，`visionpro_concurrency_tests` 检查并发执行。默认 CTest 仍只登记上面的关键节点用例。

旧方案加载、迁移和保存使用的夹具位于 [fixtures/historical-samples](fixtures/historical-samples)。退役节点的完整阶段用例与样例可在[退役前的版本](https://github.com/nooblegendliu/VisionPro/tree/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89)一起复现。
