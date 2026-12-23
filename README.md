# VisionPro

VisionPro 是用 C++20、Qt Widgets 和 OpenCV 开发的 Windows 桌面视觉软件。可以在画布上编排检测流程，连接图像、相机和通信设备，查看每轮的图像、判定及执行追溯。独立 CLI 可加载、运行和验证同一方案。

## 运行一个样例

按[开发指南](docs/development.md)配置启用 Qt 和 OpenCV 的 Windows x64 Release 构建。在仓库根目录用桌面程序打开 Blob 样例，从流程页选择「灰度直接分析」并按 F5。

```powershell
& ./out/build/desktop-release/source/ui/visionpro_gui.exe ./samples/blob-analysis/solution.json
```

该流程应识别 3 个目标，总面积 62 px²，输出带标注的 PNG 到样例的 `results/` 目录。其他两条流程、CLI 回放及期望值见 [Blob 样例](samples/blob-analysis/README.md)。

## 当前范围

桌面和 CLI 共用正式节点目录。启用 OpenCV 时有 9 个正式节点，关闭 OpenCV 时有 6 个。工具组和循环属于流程结构。方案还可以管理相机、通信端点、状态通知、变量和队列。

旧实验节点已经退役。旧方案的迁移与执行边界、设备准入回归，以及实机和原厂格式待验项见[当前状态](docs/status.md)。

## 文档

- [文档导航](docs/README.md)提供按任务查找的入口。
- [开发指南](docs/development.md)说明依赖、配置和启动。
- [测试指南](tests/README.md)列出默认测试和按需专项。
- [历史索引](docs/history/README.md)定位阶段验收、冻结版本和原始证据。
