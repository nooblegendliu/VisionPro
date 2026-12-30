# 第三阶段右键交互验证记录

基线为 `codex/solution-orchestration` 的 `fe4bdf7`。复用[第二阶段](phase2.md)的流程菜单、草稿、撤销栈和运行详情。菜单仅在流程页签和「所有流程」中的卡片上增加三个命令。具体操作见[工作台](../../design/workbench.md#设置流程运行策略)。

## 依据与作用范围

[VisionMaster 4.4.3 Lite 手册](../../Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf)按印刷页计，阅读器页序加 14。核对了第 20、46 页的版本与连续运行说明，第 143 页 §6.2.2 的流程操作，第 149–151 页 §6.3 及图 6-8 和第 274 页的软件设置。手册区分起点间隔和结束后延时，允许按流程设置 NG 停止。流程时限为零时不限时，到期后让已执行的模块完成。

以下数值和并发行为是 VisionPro 的项目约定，详见[数据模型](../../data-model.md)和[执行模型](../../design/execution-model.md#整流程停止策略)。

- 两个时间接受 0 至 2,147,483,647 的整数毫秒。旧方案默认间隔为 0、NG 停止关闭、时限为 0。默认值不增加文件字段。
- 连续来源从第二轮起使用 `max(S + I, F + D)`。本项目轮后延时 D 为 0。本地默认 100 ms，正间隔替代默认值。定时来源取自身周期与配置间隔的较大者。整轮起点至少相隔 100 ms，参与流程按各自的上次实际启动时间等待。
- 间隔不限制单次、外部事件或调试。NG 和时限仅作用于本轮完整流程，包括其 Group 和循环。单独调试不套用这两项。排队和终态后的清理不计入时限。
- 只有成功且真实判为 NG 的模块会触发勾选的策略。已受理的并行调用自然收尾，未派发的节点、后继流程及映射停止。自主运行不再开新轮，外部订阅保持接收。用户取消、节点失败和流程超时保留各自的技术状态。

## 两条复现路径

1. **业务 NG**　复制整个 [condition-detection 示例目录](../../../samples/condition-detection/) 到可写的临时目录，用启用 OpenCV 的桌面程序打开副本。将「条件检测」设为全部条件满足，面积范围从 60–65 改成 63–65，保留数量 3–3。右击流程页签勾选「流程执行 NG 时停止」并单次运行。实测面积为 62，检测成功且判为 NG，详情显示「因 NG 停止」，下游输出图像无调用。取消勾选后再次执行，输出图像按原规则存入 NG 目录。
2. **整流程超时**　在临时流程添加循环，起始值 0、结束值 2、步长 1、不包含结束值，循环设置的「间隔（ms）」填 3000，「节点执行成功后退出」选「无」。循环体放一个快速的条件检测，循环后接另一个检测。取消勾选 NG 停止，右击流程页签将「设置流程超时时间」设为 200，单次执行。第一轮体内调用的真实结果保留，等待期间流程报超时，第二轮迭代和循环后继均未启动。

两张运行详情图取自 `visionpro_node_ui_tests workflow_policy_details` 的同一临时循环方案。数量输入为 2，允许范围为 3–3。第一轮打开 NG 停止且不限时，第二轮关闭 NG 停止并设 200 ms 时限。用相同配置运行 CLI 的 `run` 和 `run-solution`，分别核对 `Succeeded / BusinessNG`、退出码 0 和 `TimedOut / WorkflowTimeout`、退出码 1。详情图中的耗时为当次实测值。

## 实际窗口

Windows x64，Qt 6.11.1，离屏平台 1920 × 1080，96 DPI，缩放 100%。使用 Qt Test 发送鼠标事件，通过 [capture_context_menu](../../../tests/ui/context_menu_capture.hpp) 抓取窗口与弹出菜单。只读图隐藏了显示临时路径的状态栏。详情图取自浮动运行面板。

| 对象 | 证据 | 像素尺寸 |
| --- | --- | --- |
| 同名的非当前流程 | [页签勾选](phase3-tab.png) · [总览卡片](phase3-card.png) · [只读勾选](phase3-readonly.png) | 1440 × 800 |
| 时间设置 | [间隔与触发周期提示](phase3-interval.png) · [流程时限](phase3-timeout.png) | 360 × 187 和 360 × 153 |
| 停止原因 | [因 NG 停止](phase3-ng-details.png) · [流程超时](phase3-timeout-details.png) | 1024 × 510 |

## 回归覆盖

先在基线上跑了 24 次定向调用。随后 3A 模型读写的 8 次调用共 582 项检查通过，3B 连续调度的 7 次调用通过，3C 执行器的 21 次调用通过，修正并发收尾后复跑的 9 次专项也通过。3D 桌面专项覆盖 4 个 Qt 程序，Qt Test 合计报告 41 项通过，另有条件检测 CLI 验证。3E 完整分组的构建和复跑命令见[测试指南](../../../tests/README.md#第三阶段流程运行策略回归)。下表给出验收场景与主要检查入口。

| 编号 | 测试入口 | 核对内容 |
| --- | --- | --- |
| 01–03 | `workflow_policy_context`、`workflow_policy_guards`、`workflow_context_targets` | 同名页签、卡片与子按钮命中，菜单顺序、输入边界、取消、空操作、撤销重做、文档替换、删除、只读、文件忙及布局锁定 |
| 04 | `model_structure`、`copy_solution`、`copy_boundaries`、方案往返、`subgraph`、`branch-subgraph` | 新旧方案、无效字段、只读保护、流程副本及两类包的不同策略边界 |
| 05–06 | `trigger_clock_and_reopen`、`continuous_trigger_policy_stop` | 图 6-8 三种关系、溢出、50/100/200/350 ms、重复唤醒、慢调用、帧号和末张 |
| 07–08 | `solution-graph`、`solution_series_observes_independent_intervals`、`solution_interval_wait_can_cancel_restart_and_retire`、`continuous_trigger_rearm` | 300/50 ms 独立等待、未选分支、取消、停止新轮、批次重启与文档退役 |
| 09–10 | 条件检测、条件分支、图像源、`recovery_and_judgement` | 真 NG、零值、NG 路线、技术失败、软触发超时与错误出口。启用策略后后继无调用 |
| 11–12 | `fork_join`、`sibling_dependencies`、`async_completion` | 在途兄弟结果、汇合关闭、100 ms 时限下 60/130 ms 完成及末模块到期 |
| 13–15 | `async_completion`、`logical_timeout_and_cancel`、`timeout_retry`、`group_exports_and_debug`、结构化循环 | 队列、阻塞启动、资源与重试等待、清理、嵌套作用域和独立调试 |
| 16–17 | `solution-graph`、`guarded-admission`、触发并发、相机路由、通信自动化回环 | 并行子流程收尾、同轮映射、外部帧、目录、SDK 和通信事件的后续准入，同机优先级、忙时未检及重复帧 |
| 18–19 | `continuous_trigger_rearm`、`continuous_trigger_publication`、`continuous_republishes_only_at_round_boundary`、`continuous_stops_before_incompatible_publication`、`workflow_policy_details`、`current_flows_survive_history_eviction` | 运行中右击修改、撤销和重做，旧快照、兼容调参、策略变更、恢复最新、历史淘汰、CLI 与桌面状态及调用顺序 |
| 20 | `inspection_station_import_and_continuous`、工作台与画布右键测试 | 六件连续检测得到 2 件 OK、4 件 NG，分目录保存 2 和 4 张图，逐件结果与回环接收数据一致，末件停止 |

## 3E 分组结果

Windows x64 Release，MSVC、Ninja、PowerShell 7，`BUILD_TESTING=ON`。桌面构建启用 Qt 与 OpenCV，独立无 GUI 构建同时关闭 Qt 和 OpenCV。最终已构建 `visionpro_gui` 和 `visionpro_cli`。下表按每份 JSON 的 `ExecutedCalls` 统计，分组间有重叠，不按唯一测试用例计数。

| 构建 | 组 | 通过 / 调用 | 排除程序 | 失败 | Qt 跳过 |
| --- | --- | ---: | ---: | ---: | ---: |
| desktop-release | model | 26 / 26 | 0 | 0 | 0 |
| desktop-release | compatibility | 18 / 18 | 0 | 0 | 0 |
| desktop-release | runtime | 65 / 65 | 0 | 0 | 0 |
| desktop-release | ui | 15 / 15 | 0 | 0 | 0 |
| desktop-release | camera | 10 / 10 | 1 | 0 | 0 |
| desktop-release | communication | 27 / 27 | 0 | 0 | 0 |
| desktop-release | vision | 29 / 29 | 0 | 0 | 0 |
| cli-release | model | 26 / 26 | 0 | 0 | 0 |
| cli-release | runtime | 63 / 63 | 0 | 0 | 0 |
| desktop-mvs-release | camera | 11 / 11 | 0 | 0 | 0 |

默认桌面构建关闭 MVS，排除的是 `visionpro_mvs_frame_tests`。在已有的 `desktop-mvs-release` 中使用下列命令补验，离线帧转换及其余相机测试通过。三套构建合计 290 次调用，均已核对退出码和分组结果。

```powershell
pwsh -NoProfile -File ./tests/run_regression.ps1 -BuildDir out/build/desktop-mvs-release -Group camera -Parallel 3 -ReportPath out/phase3/mvs/camera.json
```

本地运行证据位于 `out/phase3/reports/` 和 `out/phase3/headless/`，按组保留同名 JSON 与日志。桌面七组共 190 次调用，无 GUI 两组共 89 次调用。UI 组中输出 Qt Test 汇总的 12 个程序合计报告 310 项通过，包含初始化和清理。日志中出现离屏平台窗口能力提示和图像编辑用例的鼠标释放警告。历史图像测试的临时目录监听曾报访问受限，单独在沙箱外离屏复跑该用例通过，未再出现监听警告。

## 验证边界

相机与 SDK 测试使用模拟输入和离线帧，通信使用本机回环，图像与方案写入临时目录。未接生产相机或 PLC，未实测物理触发抖动、实机多屏与高 DPI。流程时限不强杀执行中的工具，若工具一直不返回，界面会保留等待结束状态。
