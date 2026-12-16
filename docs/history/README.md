# 里程碑与原始证据

以下记录按实际验证范围解读。注明的工作区基线、复测日期和配置来自各原记录。原记录未提供实际被测提交时，索引保留这个缺口。现行产品范围见[项目状态](../status.md)，可直接执行的命令见[开发指南](../development.md)和[测试入口](../../tests/README.md)。

<a id="baselines"></a>
## 冻结来源

- 文档重构的恢复基线为 `codex/solution-orchestration` 的 [`70169d28cf8931ed18681eee48496bca120f9d59`](https://github.com/nooblegendliu/VisionPro/tree/70169d28cf8931ed18681eee48496bca120f9d59)。该版本保留下表的原路径、任务书和阶段日志。本地可用 `git show 70169d28cf8931ed18681eee48496bca120f9d59:docs/development.md` 复查。
- 退役前的历史样例与工具目录见 [`d3d1ab2153f59d96343a15327b01f2d4dc7d6f89`](https://github.com/nooblegendliu/VisionPro/tree/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89)。这是退役前的资料入口。各阶段的实际被测版本按原记录判定，测试矩阵不沿用该版本的数字。
- 早期构建、旧 CTest、案例操作、原 ANS1 采纳记录及 S1–S6 的详细验证可查冻结的[开发记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/development.md)和[架构评审](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/architecture.md)。仍用于兼容验证的输入留在[历史夹具目录](../../tests/fixtures/historical-samples)。

<a id="milestones"></a>
## 历史里程碑

| 日期与范围 | 原记录的结论与复查入口 |
| --- | --- |
| 2026-10-27 · S1 | 基于 `226776698007ce75d85a329a02a4d76da1d1e0e2` 做文档审查，A01–A33 场景定义通过。该阶段没有执行验证。[冻结开发记录 §8.1–8.2](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/development.md#81-s1-文档审查记录) |
| 2026-11-09 · S2.7 | 以 `12f5d1f` 为基线的工作区在 Windows x64 Release 通过 48/48 项，覆盖模型、绑定、调用接口与组合验证。[冻结开发记录 §8.10](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/development.md#810-s27-与-s2-整体验收记录) |
| 2026-11-12 · S3.9 | 以 `0c7fab5` 为基线的工作区在 Windows x64 Release 通过 82/82 项，S3 的 26 项必验子范围通过。覆盖无 GUI 运行、异步退出、分路和配置往返。[验收矩阵](s3-acceptance.md) |
| 2026-11-15 · S4.7 | Windows x64 Release，OpenCV 开启 97/97、关闭 81/81，固定方案三流程的 CLI 往返通过。该阶段适用回归未执行实际 SHA-256 校验。[验收记录](s4-acceptance.md) |
| 2026-11-16 · S5.6 | Windows x64 Release，桌面 116/116、无 GUI 92/92，9 对桌面/CLI 结果对照和本机桌面负载通过。[验收记录](s5-acceptance.md) |
| 2026-11-19 · S6.12 | Windows x64 Release，Qt/OpenCV/MVS 开启 175/175、三者关闭 131/131。两套软件负载分别测量。相机、PLC 及整线联动待实机证据。[综合验收](s6-acceptance.md) |
| 2026-11-23 · F1–F3 | Windows x64 Release，两套配置均关闭 MVS。桌面 176/176、无 GUI 133/133。A→B 核对两种映射值、失败关闭和来源。[冻结方案与记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/visionmaster-alignment-plan.md) |
| 2026-11-24 · UI0、UI1–UI4 | UI0 从 `c885c48976d49ba2125fed03bef5c54381f6bd5d` 采集，桌面基线 8/8，关闭 Qt/OpenCV/MVS 后的 133 项含 3 项回环的沙箱外复测。实施后 Release 桌面 176/176、无 GUI 133/133。保留五次 CLI 对照、T 系列场景、截图和负载。[UI0 基线](ui-workbench-baseline.md) · [场景](ui-workbench-scenarios.md) · [UI1–UI4 验收](ui-workbench-acceptance.md) |
| 2026-11-26 · 图像源与输出图像 | 图像源在 Qt/OpenCV/MVS 开启的 Windows x64 Release 记录 CTest 180/180 及 9 项专项复测通过。相机取图使用 SIM-001，SDK 输入使用宿主送帧。输出图像记录 Windows x64 Release 187/187，覆盖本地、FTP 回环及多节点归档。原厂 `.dat` 互读待样包核对。[相机与 SDK 走查](image-source-camera-sdk-audit.md) · [冻结采集模块记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/node/采集模块.md) |
| 2026-11-30 · 二值化与节点公共契约 | 二值化三节点联测核对 171 个像素及 Windows x64 Release 188/188。另一次公共契约验收以 `decba5d131bd99acb9ff6947454bb6126e1b8fc3` 为核对基线，三个配置在本机回环复测后分别为 190/190、165/165、138/138。[冻结二值化记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/node/图像处理模块.md) · [公共契约验收](node-design-foundation.md) |
| Blob 分析和 2026-12-02 条件检测 | Blob 验收文档的基线为 `921fc03d5c1ef9ef406956b59984bbe0d5d83a0b`，桌面最终 195/195。条件检测产品基线为 `f46f1970092ccab2f69a7ae99dd4b6a464b7448a`，桌面固定提交 196/197，修正 Windows 短路径断言后复测 197/197。[Blob 验收](../acceptance/blob-analysis.md) · [条件检测验收](../acceptance/condition-detection.md) |
| 2026-12-07 · C1 与设备软件回归 | C1 结果来自 `bef3651213a929d1f8284f5da20f9fe99f41f50d` 之上的 Windows x64 Release 工作区。两种无 GUI 配置执行 3、2 项，桌面选取 12 项，均通过；首跑回环受限项目按原记录单列。同期设备回归场景及原失败记录保存在旧管理计划。[C1 验收](node-dependency-extraction.md) · [冻结设备计划](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management.md) |
| 2026-12-09 和 12-10 · 设备离线验收、正式目录 | 12-09 的 Windows x64 Release 设备专项 44/44，覆盖模拟、本机对端和 Qt。12-10 的修改前桌面走查保留原差异和 7/7 专项，完善后的验收分别记录模拟、回环与退役前的实测范围。正式入口统一后删除 32 个实验节点，6 个 Demo 转入测试夹具；当时默认验证覆盖 GUI/OpenCV 3 项和基础配置 2 项。[冻结设备离线记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/device-management-offline-compatibility.md) · [修改前走查](device-management-desktop-review.md) · [离线验收](../acceptance/device-management-desktop-completion.md) · [冻结节点退役记录](https://github.com/nooblegendliu/VisionPro/blob/70169d28cf8931ed18681eee48496bca120f9d59/docs/plans/retire-experimental-nodes.md) |

<a id="migration-index"></a>
## 旧文档与现行内容对应关系

下列旧正文可以按原路径从恢复基线读回。现行要求归入对应的维护位置，已执行数据与当时限制留在验收记录。

| 原路径 | 本轮提炼去向 |
| --- | --- |
| `docs/s6-plan.md` | 运行范围及开放需求归[执行契约](../design/execution-model.md)、[需求](../requirements.md)和[状态](../status.md)，软件交接留 [S6.12](s6-acceptance.md)。 |
| `docs/visionmaster-alignment-plan.md` | F1–F6 的执行约束和候选范围归[执行契约](../design/execution-model.md)与[专题要求](../requirements.md#专题要求与待定方向)，F1–F3 原验收见上表。 |
| `docs/visionpro-ui-execution-plan.md` | 现行交互归[工作台](../design/workbench.md)，视觉规则与 UI0–UI4 原证据分别见[设计系统](../ui-design-system.md)和[工作台验收](ui-workbench-acceptance.md)。 |
| `docs/plans/c1-node-dependency-extraction.md` | 独立链接、正式装配、宿主依赖归[架构](../architecture.md#composition)，原目标分解与测试证据见 [C1 验收](node-dependency-extraction.md)。 |
| `docs/plans/retire-experimental-nodes.md` | 退役结果见上表，正式范围归[状态](../status.md)，未知节点加载及保存约束归[数据模型](../data-model.md#persistence)。 |
| `docs/plans/integer-branch-completion.md` | 按值/按位、激活与回看归[分支设计](../design/integer-branch-node.md)；共享调度约束归[执行契约](../design/execution-model.md#control)。 |
| `docs/plans/send-data-node.md` | 命名定义、地址、发送回执和效果边界归[发送数据](../design/send-data-node.md)，执行与回环命令归[测试入口](../../tests/README.md)和[通信样例](../../samples/s6-communication/README.md)。 |
| `docs/plans/device-management.md` | 原六项策略中的有效规则归[设备管理](../design/device-management.md)，三项实机验收映射到 [HW-001–003](../status.md)与[后续取证](../plans/device-management-follow-up.md)。 |
| `docs/plans/device-management-next.md` | 设备详情、调试、字段传递和命名发送归[设备管理](../design/device-management.md)与[工作台](../design/workbench.md)。 |
| `docs/plans/device-management-field-gaps.md` | 条件采集、批处理、用户集、块读和导入现状归[设备管理](../design/device-management.md)，待现场或原厂证据的边界归[后续取证](../plans/device-management-follow-up.md)。 |
| `docs/plans/device-management-offline-compatibility.md` | 兼容及单向迁移规则归[数据模型](../data-model.md#persistence)与[设备管理](../design/device-management.md)，原 44 项软件证据见上表。 |
| `docs/plans/device-management-desktop-completion.md` | 接收观察、直接输出、监视、硬触发管理与单向迁移归[设备管理](../design/device-management.md)和[工作台](../design/workbench.md)，实测保留在[离线验收](../acceptance/device-management-desktop-completion.md)。 |
| `docs/node/采集模块.md` | 正式入口归[图像源](../design/image-origin-node.md)和[输出图像](../design/image-output-node.md)，采集待办归[状态](../status.md)和[后续取证](../plans/device-management-follow-up.md)。历史计数见上表。 |
| `docs/node/图像处理模块.md` | 方法、掩膜和旧配置约束归[图像二值化](../design/image-binarization-node.md)，原厂对照边界归[状态](../status.md)。历史计数见上表。 |

<a id="assets"></a>
## 证据资产

- S6.12 的两套采样保留在 [`acceptance/s6-12`](../acceptance/s6-12/)。[S6.12 验收](s6-acceptance.md)说明桌面与并发负载的输入、指标与环境。
- UI0/UI4 的原生深浅色、不同尺寸和 Qt 缩放截图及两份负载 JSON 保留在 [`acceptance/ui-workbench`](../acceptance/ui-workbench/)。分别用于[改造前基线](ui-workbench-baseline.md)与[改造后回归](ui-workbench-acceptance.md)。节点标准目录截图属于[旧目录公共契约验收](node-design-foundation.md)。[节点目录截图](../acceptance/node-design-standard.png)
- 相机、SDK 与本地图像源的前后对照图保留在 [`design`](../design/)。操作和模拟结果的归属见[相机与 SDK 审核](image-source-camera-sdk-audit.md)及上表的冻结采集模块。早期的 UI 原型及两幅预览对应当时的布局讨论。[交互原型](../design/image-origin-prototype.html) · [参数预览](../design/image-origin-preview.png) · [结果预览](../design/image-origin-results.png)
- 厂商原始手册、SDK 帮助及提取材料保留在 [`Manual`](../Manual/README.md)。当前引用、来源版本和取证范围以该目录索引为准。
