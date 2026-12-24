# 格式化 v2 开发与验收记录

2026-12-23 在 `13a5e7d` 之上的 Windows x64 Release 工作区验证。T01 至 T08 已完成，A01 至 A12 按下表通过。2026-12-24 完成[离屏复核](#offscreen)，两种字体环境各通过 15/15 个工作台程序，桌面全量回归通过 198/198 次调用。

## 交付范围

| 任务 | 落地结果 |
| --- | --- |
| T01 配置和绑定 | 有序行由文本、订阅、数组组成。订阅和动态下标各有独立输入标识，以工作流、节点、端口和选择路径定位前序结果。 |
| T02 格式和行尾 | 试算与执行共用格式校验、数值转换和逐行拼接逻辑。支持整数、浮点、字符串与 CR、LF、CRLF。 |
| T03 数组成组 | 先核对所有数组列长度，再按全部、固定下标或整型订阅取组。失败时整条不发布。 |
| T04 注册和持久化 | 工具 `visionpro.logic.format` 使用配置 v2。旧配置拒绝加载，取消旧合并、下标范围和专用补零设置。发送模块的精度上限独立保持 4096。 |
| T05 主窗 | 独立配置窗使用「基本参数」「结果显示」两个页签，规则与显示设置合并为一次可撤销的编辑。 |
| T06 子窗 | 文本原样插入，订阅按前序模块搜索，数组支持调序、删除和预览。三个插入入口只有图标。 |
| T07 试算和回看 | F5 从选中调用取样，使用当前草稿生成结果。显示配置与业务字符串分开保存，历史按快照回看。 |
| T08 联合验收 | 重配五份测试方案，将两处旧合并示例改为按路径独立输出。更新自动化、工作台说明和节点文档。 |

## 逐项验收

| 编号 | 结论 | 输入与实际结果 | 复查入口 |
| --- | --- | --- | --- |
| A01 | 通过 | `%03d` 生成 `007`、`-07`，`%08.3f` 生成 `0012.500`。拒绝科学计数、13 位小数和类型错配，错误可定位到行与片段。 | [scalars](../../tests/tools/formatting_tests.cpp) |
| A02 | 通过 | 三行先得 `A,B\r\nC\r`，取消中间行结束符后得 `A,B,C\r`。空分隔符、中文和字面反斜杠保留。 | [scalars](../../tests/tools/formatting_tests.cpp) |
| A03 | 通过 | 两列 X、Y 取全部组得到 89 字节，固定文本与单值按组重复。真实 Blob 输出按面积和状态配成三组。 | [数组专项](../../tests/tools/formatting_tests.cpp) · [样例回放](../../tests/app/formatting_tests.py) |
| A04 | 通过 | 两列均为空时，`*` 产生零组并保留其他内容和行尾，`0` 越界。未配置数组项时「确定」禁用。 | [数组专项](../../tests/tools/formatting_tests.cpp) · [coordinates](../../tests/ui/formatting_editor_tests.cpp) |
| A05 | 通过 | 固定下标 0 对应 71 字节，订阅整型 1 对应 70 字节。禁用订阅时的手填框，拒绝负数、范围、列表、浮点和数组来源。运行下标 2 越界。 | [数组专项](../../tests/tools/formatting_tests.cpp) · [子窗交互](../../tests/ui/formatting_editor_tests.cpp) |
| A06 | 通过 | X 两项、Y 一项时三种下标均失败，定位到从 0 计数的第 2 行并列出两列长度。恢复后再得 89 字节。工作流未发布旧值，下游未执行，无有效结果时清除叠加。 | [成组及调用](../../tests/tools/formatting_tests.cpp) · [错误预览](formatting/format-mismatch.png) · [叠加](../../tests/ui/formatting_display_tests.cpp) |
| A07 | 通过 | 未选中分支无调用，所需来源缺失时失败。业务文本 `NG` 正常输出，模块状态为 1，耗时非负。 | [分支调用](../../tests/tools/formatting_tests.cpp) · [按位选择](../../tests/app/integer_branch_tests.py) · [条件选路](../../tests/app/condition_branch_tests.py) |
| A08 | 通过 | 两个格式化节点使用不同下标来源，改名、反转节点存放顺序、保存重开后仍分别得 `(1;1)` 和 `(0;1)`。旧版加载被拒，原文件与当前有效方案均保留。 | [paired_bindings](../../tests/tools/formatting_tests.cpp) · [桌面重开](../../tests/ui/inspector_tests.cpp) |
| A09 | 通过 | Windows 原生 Qt 窗口在 464、519、860 逻辑像素下通过鼠标事件测试。三个插入按钮无文字，悬停显示「插入文本」「插入订阅」「插入数组」，移开消失，工具栏不位移。 | [toolbar](../../tests/ui/formatting_editor_tests.cpp) |
| A10 | 通过 | 验证插入、双击、移动边界、清空、删除、撤销、重做和逐层取消。Ctrl+S 同时保存规则与显示设置，一次撤销可还原两者。 | [编辑操作](../../tests/ui/formatting_editor_tests.cpp) · [主窗事务](../../tests/ui/inspector_tests.cpp) |
| A11 | 通过 | 同一输入下 F5 与正式执行的文本相同，含 Unicode、CRLF 和 NUL。F5 不提交运行，调用顺序和归档文件不变。失败清空结果，切回历史恢复当时的内容和配置。 | [历史与调试](../../tests/ui/editor_run_tests.cpp) · [真实样例试算](../../tests/ui/inspector_tests.cpp) |
| A12 | 通过 | 可见性、模板插入、颜色、字号、透明度与手填或订阅位置通过。保存、重开、复制后引用正确，隐藏或修改叠加不改变原文和下游收到的字节。 | [显示专项](../../tests/ui/formatting_display_tests.cpp) |

下列对照报文使用原型的模拟匹配点。此处将实际的 CR、LF 写为转义字符，测试对 UTF-8 字节逐一比较。

```text
匹配结果：1;匹配分数：1.000\r\n匹配点：(1733.151;1007.865)(571.757;1001.634)\r
```

## Windows 原生 Qt 界面

[464 像素基本参数](formatting/main-464.png) · [860 像素原型数据](formatting/format-example-860.png) · [464 像素结果显示](formatting/display-464.png) · [860 像素结果显示](formatting/display-860.png)

以下为实际加载[格式化测试方案](../../samples/formatting/solution.json)后，使用 Blob 结果进行 F5 试算的窗口。末行保留 CRLF。

![格式化样例在 860 像素宽度下的实际试算](formatting/sample-860.png)

[文本子窗](formatting/format-text.png) · [订阅子窗](formatting/format-subscription.png) · [数组子窗](formatting/format-array.png) · [长度不等的错误提示](formatting/format-mismatch.png)

<a id="regression"></a>
## 回归范围

- 基础 CLI Release 关闭 GUI、OpenCV 和 MVS。格式化、生产目录、生产流程、整数分支、条件分支、发送数据共 6 项通过。
- 桌面 Release 使用 Qt 6.11.1，启用 OpenCV，关闭 MVS。默认 CTest 5/5，`vision` 组 29/29，另行执行条件分支样例、通信自动化 `tcp` 与 `rules` 均通过。
- 格式化、整数分支、条件分支、发送数据、检测工位五份样例均通过。TCP 回环收到序号 000123、000124 的两条 41 字节消息，入队一次、写变量一次，缺值时没有额外发送。工位对照 P0001 至 P0006 的命令行、桌面和本机回环，模拟 PLC 正常写入 6 次，无重复写入。未接入真实相机或生产 PLC。
- Windows 原生 Qt 自动化的格式化编辑、显示与集成专项分别为 8/8、5/5、7/7。计数包含每个 Qt 测试程序的初始化与清理。悬停使用 Qt 窗口鼠标事件及原生提示计时器。手填字号和坐标按整数保存，位置订阅支持浮点数。
- 指定系统字体的离屏运行中，模块配置 22/22、格式化编辑 8/8、格式化显示 5/5、节点界面 75/75、工位运行视图 59/59。无跳过。

<a id="offscreen"></a>
## 工作台离屏复核

2026-12-24 将 `13a5e7d` 导出到独立目录，使用相同的 MSVC、Qt 6.11.1 和 Release 构建选项运行原始测试。两次工作台回归最初各通过 14/15 个程序。下表列出两条用例的独立复现结果，两处失败在格式化 v2 开发前已存在。

| 离屏环境 | 基线相机路由 | 基线通信响应 | 修复后两条用例 |
| --- | --- | --- | --- |
| 未设置 `QT_QPA_FONTDIR` | 状态文字宽度不足 | 通过 | 均通过 |
| `QT_QPA_FONTDIR=C:/Windows/Fonts` | 通过 | 禁用文本框可读性不足 | 均通过 |

- `routes_one_camera_stream_across_busy_workflows` 在 1280 × 720 下的路由状态仅分到 84 像素，文字和缩进需要 149 像素。流程栏现在先为按钮留出空间，再按实际字体为状态预留宽度，流程页签可以滚动。测试把缩进计入所需宽度，并检查中栏缩窄 80 像素后仍能看到撤防、状态和流程列表，恢复宽度后状态完整。
- `configures_notifications_and_heartbeats_without_sending` 的「方案加载」禁用文本框误用了离屏默认字体 Agency FB 12 px。响应输入框使用窗口字体 Segoe UI 13 px 后，短文本 `T1` 的深色像素从 3 个增至 13 个。原可读性阈值保留为至少 8 个。
- 最终构建在默认离屏（`-Group all` 中的工作台组）和系统字体离屏（`-Group ui`）下分别通过 15/15 个程序。逐项核对两组测试名称相同，每组的 12 个 Qt Test 程序合计 253 项通过，含初始化和清理，零跳过。两条原失败用例在 Windows 原生窗口及系统字体 150% 缩放离屏窗口也均通过。

## 扩展回归

最终在 Windows 用户环境运行 `-Group all`，97 个程序全部执行，198/198 次调用通过，零失败、零 Qt 跳过。逐项比对首轮与最终报告，调用名单相同。当前构建关闭 MVS，排除 `visionpro_mvs_frame_tests`。需要单独选择真实硬件的 `visionpro_mvs_inventory_tests` 未运行。

首轮桌面 `all` 回归的 198 次调用中有 196 次通过。两种字体下的工作台组都已通过 15/15，另两项失败分别来自方案读写和本机 FTP 测试。

- `infrastructure.solution_roundtrip` 暴露了格式化 v2 引入的错误码变化。支持负坐标后，读取超出 Int32 范围的坐标会返回 `InvalidSolutionManifest`。现恢复 `ConstraintViolation`，小数仍按清单类型错误拒绝。新增下界溢出、最大无符号整数和小数测试，方案读写专项 166 项检查通过。
- `image_ftp` 在沙箱中无法写入 Windows 临时凭据。使用当前用户环境复测本机回环通过，测试使用随机临时凭据，结束时清理。未修改 FTP 实现或测试。
- 在 Windows 用户环境复跑时，`inspection_station_tests` 的临时目录使用 8.3 短路径，CLI 报告长路径。核实两者指向同一文件后，在创建测试夹具时先解析临时目录，保留文件名、路径和结果断言。沙箱和 Windows 用户环境的工位专项均通过，六件工件各写入模拟 PLC 一次，无重复写入。

[使用说明](../design/formatting-node.md) · [构建与启动](../development.md) · [分组回归命令](../../tests/README.md#分组回归) · [节点专项](../../tests/README.md#节点专项)
