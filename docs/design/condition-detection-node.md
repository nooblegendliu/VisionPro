# 条件检测

在标准工具箱打开「逻辑工具 → 条件检测」。双击节点，在「基本参数」选择 int 或 float，点击「添加条件」。选中一行后点击「订阅」，指定数据来源，填写最小值、最大值和注释。可以订阅前序模块的标量，也可以显式选择数组下标和记录字段，例如 Blob 的 `items[0].centroid.x`。

## 判断与结果

新节点使用“全部”，初始为空。新增行的上下限均为零。int 使用 Int64，float 使用有限 Float64，上下限均包含在范围内。相等的上下限可用于等值判断。所有行都会求值，“全部”要求每项通过，“任意”要求至少一项通过。

双击行的名称／类型可切换 int 和 float。切换后保留该行标识和注释，清除原订阅并将范围重置为 [0, 0]。撤销可一起恢复类型、范围和订阅。

至少需要一个条件，每行需要一个类型匹配的数值。缺少来源、空 Optional、越界下标和反向范围分别产生诊断。在“任意”模式中，即使前一行已通过，缺少另一行的输入也会使综合判定不可用。

| 输出 | 类型与含义 |
| --- | --- |
| `elapsed_ms` | Float64，本次调用的耗时（毫秒） |
| `module_status` | Int64，正常完成为 1 |
| `result_text`、`result_int` | 综合判定，OK 对应 1，NG 对应 0 |
| `condition_results`、`condition_statuses` | 按条件顺序发布的 String 和 Int64 列表，每项分别为 OK／NG 和 1／0 |
| `details` | 本轮的名称、注释、稳定 ID、序号、类型、实测值、范围及单项结论 |

正常 NG 后继续执行无条件连接的后继。需要选择分支时可由下游订阅判定结果。输出图像可以订阅 `result_int` 作为整数触发源，订阅 `result_text` 作为叠加文字。

## 工作台与调试

模块结果列出六项常用输出，展开数组可查看单项。运行详情表显示本次测量、上下限和来源。修改草稿后，回看旧轮仍显示当时使用的实测值和阈值。双击结果行或按回车可定位到对应条件。

「结果显示」页可设置文本前缀、显示开关、OK／NG 颜色、字号、不透明度和位置。在流程图像页选择底图来源，即可查看对应轮次的判定文字。只有数值来源时，也可直接查看结果表。单独调试会要求填入这次调用的数值。

工具 ID 为 `visionpro.logic.condition_detection`，配置和 Schema 版本均为 1。数值精度、编辑初值和逐项 OK／NG 字符串采用 VisionPro 的约定。

## 复现

打开[条件检测示例](../../samples/condition-detection/solution.json)，按 F5。固定图片中有 3 个合格目标，总面积为 62 px²。数量范围为 [3, 3]，面积范围为 [60, 65]，两项均通过，标注图写入示例的 `results/OK`。将面积下限改为 63，再运行，“全部”模式得到 NG，图像写入 `results/NG`。切换到“任意”后综合结果为 OK，面积一项仍为 NG。

在配置了 Qt 和 OpenCV 的 Release 构建中，可以运行以下检查。CLI 验证在临时目录内执行，包含方案保存重载、字段选择和实际图像归档。

```powershell
ctest --test-dir out/build/s67-gui -C Release -R 'condition_detection|visionpro_editor_run_tests|visionpro_inspector_tests|visionpro_workspace_tests' --output-on-failure
```
