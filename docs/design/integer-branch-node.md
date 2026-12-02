# 分支模块 v1 · 按值分路

在标准工具箱的「逻辑工具」中添加「分支模块」，将「条件输入」订阅到条件检测的 `result_int`。为合格和复核分别配置匹配值 1、0，并将两个命名出口连接到各自的后处理节点。输入也支持整数常量、公开输入和全局变量。节点类型为 `visionpro.logic.branch`。已有 Bool 分支使用 `visionpro.logic.condition`，其输入仍为 Bool。

## 路线与运行结果

每行包括稳定的路线 ID、显示名、Int64 匹配值。匹配使用有符号 64 位整数精确比较。运行至少需要一条路线，每条路线要有有效且唯一的 ID、非空名称和唯一匹配值。每条路线可连多个后继，各条路线也可以连向同一后继。显示名和画布坐标可以修改，已连接的控制线按 ID 引用路线。

双击节点，在「整数分路」中添加或编辑路线。勾选「连接目标」会同时更新画布，拖动画布命名出口连线也会反映到表格。新路线可使用自动生成的标识，创建后可修改匹配值、显示名和连接目标。删除路线及其连线可一起撤销；已映射为公开出口的路线需先调整对应边界映射。

| 本轮情况 | 分支结果 | 后继 |
| --- | --- | --- |
| 有匹配值 | 成功，选中对应路线 | 该路线上的控制边到达，其余关闭 |
| 整数有效但没有匹配 | 成功，选中出口为空 | 业务路线全部以 `NotSelected` 关闭 |
| 输入绑定缺失或运行时取值失败 | 预检或执行报告具体输入诊断 | 本轮没有业务路线被选中 |

成功时 `transfer_flag` 保留本次输入，`branch_route` 给出命中路线的显示名，未命中时为空字符串。`module_status` 为 1，`elapsed_ms` 记录毫秒耗时。分支的业务判定为 `NotEvaluated`，检查产品合格与否可读取上游条件检测结果。

配置表的目标与画布控制线使用同一个 `ControlLink`。方案中的 `routes` 参数保存 `visionpro.logic.branch.Route` v1 记录列表，每项只含 `route_id`、`name`、`value`。从该节点引出的成功控制线以及流程或 Group 的公开控制映射均须指定有效的路线 ID。无名连线或引用已删除路线的连线会在执行前报告 `InvalidControlLink`。显式错误出口沿用节点执行策略。

互斥路线在汇合处沿用 `AllActivated`。有一路到达、其余路线已关闭时，汇合节点可以执行一次。若它还订阅了未执行一侧的必需输出，本轮会报告缺值诊断。

运行后选择分支节点，模块历史会显示本轮的传输标志和选中的路线名。画布会标出该出口，未匹配时所有业务出口均未选中。输入错误时可查看诊断，下游显示跳过原因。锁定历史轮次后，即使已经修改路线名称，也会显示该轮保存的名称和值。[工作台回看专项](../../tests/ui/editor_run_tests.cpp)

## 重放三轮检验

打开示例后，按 `F5` 以默认目标下标 0 运行。样例图像中三个目标的面积依次为 30、20、12 px²。条件检测要求数量合格且所选目标面积落在 [25, 35] px²。[方案](../../samples/integer-branch/solution.json) · [回放输入](../../samples/integer-branch/runs.json)

在仓库根目录运行以下命令。CLI 需使用启用 OpenCV 的构建，Windows 上应按本机构建环境设置 OpenCV DLL 搜索路径。

```powershell
$cli = '.\out\build\s67-gui\source\app\visionpro_cli.exe'
& $cli replay --solution samples/integer-branch/solution.json --sequence samples/integer-branch/runs.json
```

| 轮次 | 下标与判定 | 可核对的结果 |
| --- | --- | --- |
| 1 | 0，面积 30，OK/1 | `pass` 选中，复测最大目标的质心 X 坐标 27.5 px，位于 [25, 30] px |
| 2 | 1，面积 20，NG/0 | `review` 选中，图像输出将标注 PNG 写入样例的 `results/review` |
| 3 | 99，越界 | 条件检测报告 `IndexOutOfRange`，两个后处理均跳过 |

三轮共用一个执行会话。CLI 将三份运行记录写入标准输出，第三轮的预期错误使回放退出码为 1。以下命令仅运行下标 1 的正常复核流程。

```powershell
& $cli run --solution samples/integer-branch/solution.json --workflow 8b440f4a-8171-4909-ad77-000000000100 --input part_index=1
```

数值与并发专项 `tools.integer_branch` 可在无 Qt、无 OpenCV 配置运行。启用 OpenCV 后，`app.integer_branch` 会在临时目录重放示例并核对 PNG、保存重载、未命中、缺值、互斥汇合和 Group 映射。[工具专项](../../tests/tools/integer_branch_tests.cpp) · [CLI 专项](../../tests/app/integer_branch_tests.py)

子图文件导入专项检查新节点和新连线的身份、保留下来的路线 ID，以及非法普通连线的诊断。Qt 属性专项通过实际复制粘贴和撤销重做检查画布与表格同步，运行历史专项则连续执行两次命中、一次未匹配和一次缺值。[子图导入](../../tests/infrastructure/solution_save_tests.cpp) · [属性编辑](../../tests/ui/inspector_tests.cpp)

```powershell
ctest --test-dir out/build/s67-headless -C Release -R '^(tools\.integer_branch|infrastructure\.integer_branch_subgraph|app\.tool_catalog)$' --no-tests=error --output-on-failure
ctest --test-dir out/build/s67-gui -C Release --output-on-failure
```

2026-12-02 Windows x64 Release 实测，无 Qt、无 OpenCV 的三项专项全部通过（1.97 秒）。桌面版全套通过 200/200（124.34 秒），其中包括原有循环历史的跳过状态和整数分支跨轮回看。

## 验证边界

本版本只支持按值分路。按位分路的位宽、负数和一次激活多路规则尚待实现。厂商指定版本对重复匹配值、重复目标、未命中和异常输出的行为待客户端实测。上述示例基于磁盘图像，未连接工业相机或 PLC。
