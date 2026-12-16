# VisionPro 文档

| 要做的事 | 阅读入口 |
| --- | --- |
| 了解产品范围、验证边界及已知问题 | [当前状态](status.md) |
| 配置、构建和启动桌面或 CLI | [开发指南](development.md) |
| 编辑方案、运行流程、查看图像和结果 | [工作台](design/workbench.md) |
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

| 节点 | 在用样例 |
| --- | --- |
| [图像源](design/image-origin-node.md) | [相机采集和硬触发](../samples/s6-camera/solution.json) |
| [图像二值化](design/image-binarization-node.md) | [二值化](../samples/image-binarization/solution.json) |
| [Blob 分析](design/blob-analysis-node.md) | [Blob 面积、质心和数量](../samples/blob-analysis/README.md) |
| [条件检测](design/condition-detection-node.md) | [区间判定及分流](../samples/condition-detection/solution.json) |
| [分支模块](design/integer-branch-node.md) | [按值和按位分派](../samples/integer-branch/solution.json) |
| [格式化](design/formatting-node.md) | [分支结果合并及文字标注](../samples/formatting/solution.json) |
| [发送数据](design/send-data-node.md) | [检验消息](../samples/send-data/README.md)、[TCP 和 PLC](../samples/s6-communication/README.md) |
| [输出图像](design/image-output-node.md) | [标注图与判定目录](../samples/condition-detection/solution.json) |

相机样例使用模拟设备。通信样例使用本机对端。[兼容性专项](../tests/README.md)使用[四套历史方案](../tests/fixtures/historical-samples)的临时副本，各阶段原样例可从[冻结索引](history/README.md)找回。
