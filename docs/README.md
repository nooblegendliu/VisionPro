# VisionPro 文档

| 要做的事 | 阅读入口 |
| --- | --- |
| 了解产品范围、验证边界及已知问题 | [当前状态](status.md) |
| 配置、构建和启动桌面或 CLI | [开发指南](development.md) |
| 编辑方案、运行流程、查看图像和结果 | [工作台](design/workbench.md) |
| 对照 VM 第 10 章查看改造范围、剩余差距和验收项 | [方案调试与运行改造方案](plans/solution-debug-and-run.md)（分阶段实施中） |
| 查看首个完整检测工位的接线、判定、运行布局与验收 | [P1 工业视觉工位](plans/inspection-station.md) · [P1-5 综合验收](plans/inspection-station.md#13-p1-5-综合验收) |
| 判断功能范围及验收要求 | [需求](requirements.md) |
| 确认模块职责和依赖 | [架构](architecture.md) |
| 变更数据、绑定、资源或保存格式 | [数据模型](data-model.md) |
| 变更运行调度、取消、结果或设备副作用 | [执行模型](design/execution-model.md) |
| 维护相机、通信端点、事件、通知或迁移 | [设备管理](design/device-management.md) |
| 新增或维护节点 | [节点通用契约](design/node-common-contract.md)及下表 |
| 调整视觉组件和界面样式 | [UI 设计系统](ui-design-system.md) |
| 查找回归目标和可执行命令 | [测试指南](../tests/README.md) |
| 查询早期版本的验收和原始取证 | [历史索引](history/README.md) |
| 查询原厂资料的适用版本和证据边界 | [资料索引](Manual/README.md)、[设备证据](design/device-management-evidence.md)与[后续取证](plans/device-management-follow-up.md) |

## 正式节点和当前样例

[三件托盘检测工位](../samples/inspection-station/README.md)串联采图、二值化、Blob 判定、格式化、标注存图和 TCP 发送。可[导入工位操作屏](../samples/inspection-station/README.md#使用工位操作屏)运行六种工况，或通过[综合验收](../tests/README.md#工位综合验收)验证四类故障、模拟 PLC、历史回看和三档缩放下的连续批次。

| 节点 | 在用样例 |
| --- | --- |
| [图像源](design/image-origin-node.md) | [相机采集和硬触发](../samples/s6-camera/solution.json) |
| [图像二值化](design/image-binarization-node.md) | [二值化](../samples/image-binarization/solution.json) |
| [Blob 分析](design/blob-analysis-node.md) | [Blob 面积、质心和数量](../samples/blob-analysis/README.md) |
| [条件检测](design/condition-detection-node.md) | [区间判定及分流](../samples/condition-detection/solution.json) |
| [条件分支](design/condition-branch-node.md) | [圆和直线分别选路](../samples/condition-branch/solution.json) |
| [分支模块](design/integer-branch-node.md) | [按值和按位分派](../samples/integer-branch/solution.json) |
| [格式化](design/formatting-node.md) · [v2 验收](acceptance/formatting.md) | [检验消息、数组配对与分支独立输出](../samples/formatting/solution.json) |
| [发送数据](design/send-data-node.md) | [检验消息](../samples/send-data/README.md)、[TCP 和 PLC](../samples/s6-communication/README.md) |
| [输出图像](design/image-output-node.md) | [标注图与判定目录](../samples/condition-detection/solution.json) |

相机样例使用模拟设备。通信样例使用本机对端。[兼容性专项](../tests/README.md)使用[四套历史方案](../tests/fixtures/historical-samples)的临时副本，各阶段原样例可从[冻结索引](history/README.md)找回。
