# 条件分支

「逻辑工具 → 条件分支」按每行订阅的数值独立选择直连后继。工具 ID 为 `visionpro.logic.condition_branch`，配置版本为 1。基础构建支持命令行执行。

## 配置

1. 在画布上先连接前序模块，再从条件分支的同一个出口分别拖线到各个目标。双击条件分支打开参数窗。
2. 在表尾选择 int 或 float，点「＋」。在「条件」列点链形按钮，选择同类型的数值来源。名称按类型自动编号。
3. 填写有效值范围。上下限都包含在内。int 按有符号 64 位整数比较，float 按有限双精度数比较。选 OK 时值落在区间内才执行目标，选 NG 时值落在区间外才执行。
4. 「执行模块 ID」只列本节点直接连到的业务后继。每行选择一个目标。指向同一目标的任意一行命中，即可激活该目标一次。

编辑直接更新方案草稿，可撤销和重做。行末「×」会删除该行及其订阅，保留连线。断线后关联行显示未连接，需重新选定执行模块，或撤销断线。空表、缺少订阅、范围倒置及目标失联都会阻止运行。

## 运行与回看

[示例方案](../../samples/condition-branch/solution.json)用两个条件检测节点分别判断圆和直线数量。条件分支订阅两者的模块状态，范围均为 [1, 1000]，判断均为 OK。两个格式化节点只生成文本，示例无需相机或通信设备。

| 圆数量 | 直线数量 | 本轮执行的格式化节点 | 分支路线 |
| --- | --- | --- | --- |
| 1 | 1 | 4 和 5 | `4,5` |
| 0 | 0 | 均跳过 | `""` |
| 1 | 0 | 仅 4 | `4` |
| 0 | 1 | 仅 5 | `5` |

在仓库根目录用 [四轮输入](../../samples/condition-branch/runs.json)回放。

```powershell
out/build/cli-release/source/app/visionpro_cli.exe replay --solution samples/condition-branch/solution.json --sequence samples/condition-branch/runs.json
```

成功调用发布耗时 `elapsed_ms`、模块状态 `module_status` 和分支路线 `branch_route`。上表四轮状态都为 1。零命中时关闭所有业务出口，路线为空字符串。调用收到空数值时失败，状态为 0，不发布路线，也不触发 NG 分路。输入解析在调用前失败时按工作流诊断处理，不沿用旧值。

历史结果按当轮快照展示获选模块的编号，按首次命中顺序去重，以英文逗号分隔。后继是否执行成功应查看对应模块的调用记录。

## 持久化与执行

`rows` 保存条件输入标识、名称、数值范围、判断和出口引用。订阅使用节点的结构化绑定。`outlets` 声明命名出口，目标关系仅由 `ControlLink` 保存。执行前由工作流将命名出口、节点 ID 和当轮显示编号提供给工具，调度器按 `selected_control_outputs` 选路。共享后继沿用 [AllActivated](execution-model.md)。

界面和操作参考 [VM 4.4.3 Lite §13.14.1](../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf#page=1115) 图 13-494、13-495。闭区间、同目标去重、零命中状态及字符串分隔符采用项目约定。

[工具测试](../../tests/tools/condition_branch_tests.cpp) · [命令行测试](../../tests/app/condition_branch_tests.py) · [桌面验证](../../tests/README.md)
