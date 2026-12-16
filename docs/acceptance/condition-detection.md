# 条件检测 v1 验收

2026-12-02 在 Windows x64 上复核了工具 `visionpro.logic.condition_detection`。固定样例测得 3 个合格目标、总面积 62 px²。两项同时通过时发布 OK/1。将面积下限从 60 提高到 63 后，“全部”发布 NG/0，“任意”发布 OK/1。两种模式均保留顺序为 [OK, NG] 的单项结果，模块状态为 1。下游输出图像按综合结果将标注图写入 `results/OK` 或 `results/NG`。[样例方案](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/samples/condition-detection/solution.json) · [使用与输出契约](../design/condition-detection-node.md)

## 固定提交与复测

产品基线为 `f46f1970092ccab2f69a7ae99dd4b6a464b7448a`。下表中“补充回归”使用新增的测试断言。两种构建均为 Release，桌面配置启用 Qt、OpenCV 和 MVS，无 GUI 配置关闭这三个选项。

| 阶段 | 构建与检查 | 实测 |
| --- | --- | --- |
| 固定提交 | `s67-gui` 条件检测工具、CLI、属性、隔离调试及工作台五个 CTest 目标 | 5/5，27.30 s |
| 固定提交 | `s67-gui` 全部 CTest 目标 | 196/197，140.88 s。唯一失败为 `app.condition_detection` 检查 OK 图像所在目录 |
| 固定提交 | `s67-headless` 的 `tools.condition_detection` | 1/1，0.44 s |
| 补充回归 | 在普通 Windows 用户环境重跑桌面 CLI、工具和工作台三个 CTest 目标 | 3/3，11.90 s |
| 补充回归 | `s67-headless` 重编并运行工具测试 | 1/1，0.26 s |
| 补充回归 | 修正路径断言后，普通 Windows 用户环境重跑 `s67-gui` 全套 | 197/197，124.72 s |

固定提交的全套测试使用 Windows 用户临时目录。Python 收到的 TEMP 包含 8.3 短目录名，CLI 回执使用长目录名。以短路径重新运行样例，两种路径打开的是同一张已写入的 PNG。旧断言按路径文本比较，将同一目录判为不同。修正后先检查回执文件存在，再用 `Path.samefile` 验证实际目录就是该次判定对应的 OK 或 NG 目录。[CLI 验收断言](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/condition_detection_tests.py)

## 已覆盖的行为

| 检查项 | 验证入口与观察值 |
| --- | --- |
| 全部、任意 | 补充工具回归覆盖两行四种真假组合。每种模式同时核对综合文字与整数、逐项文字与整数、运行详情、模块状态和耗时，无命名控制出口。 |
| 类型、精度、稳定标识 | 工具测试覆盖 Int64 最大值与相邻整数、Float64 原始端点及其相邻区间外值。配置行调整顺序或更改注释后，历史详情仍保留原 ID、阈值和实测值。 |
| 无法评价 | CLI 测试覆盖空配置、来源缺失、重复 ID、反向区间、错误类型、整数组、越界下标与空 Optional，并核对本轮没有 OK/NG。补充工具回归在成功轮之后执行输入缺失的“任意”，检查本轮无条件调用、无结果，跨轮查询返回 `ResultIdentityMismatch`，成功轮仍可准确读取。 |
| 编辑与调试 | 属性专项验证增删、切换类型、撤销恢复订阅、列表下标选择、精度往返与样式开关。隔离调试直接传入 3 和 65.00000000000001，结果为执行成功、NG，仅调用条件节点。 |
| 工作台与取消 | 新打开方案时详情为零行。补充用例在同一会话先得到 OK、NG，再在 Blob 之后、条件检测之前以空队列阻塞下一轮。等待期间已有本轮底图，详情和判定叠字都清空。取消后该轮状态为 Cancelled，条件节点未获派发，模块输出无综合判定或逐项数组。锁定先前成功轮仍可看到当时的 65 上限和 OK。 |
| 下游与存档 | CLI 验证方案保存重载、`items[0].centroid.x` 的值 27.5，以及 OK 与 NG 标注图文件的目录和内容差异。工作台专项验证排序后定位配置行、文字颜色与坐标、关闭文字以及双画面对照。 |

执行与绑定证据见[工具测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/tools/condition_detection_tests.cpp)和[CLI 测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/app/condition_detection_tests.py)。交互证据见[属性测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/inspector_tests.cpp)、[调试测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/editor_run_tests.cpp)和[工作台测试](https://github.com/nooblegendliu/VisionPro/blob/d3d1ab2153f59d96343a15327b01f2d4dc7d6f89/tests/ui/workspace_tests.cpp)。

```powershell
ctest --test-dir out/build/s67-gui -C Release -R '^(app\.condition_detection|tools\.condition_detection|visionpro_(inspector|editor_run|workspace)_tests)$' --output-on-failure --no-tests=error
ctest --test-dir out/build/s67-headless -C Release -R '^tools\.condition_detection$' --output-on-failure --no-tests=error
```

## 待原厂核对

本轮验证的是 VisionPro v1 的行为。指定版本的 2D VisionMaster 客户端仍需实测“任意”模式下的综合与逐项输出、字符串格式、名称编辑与初值、空条件和缺失来源处理、上下限端点与浮点精度、条件数量上限，以及错误或取消后的状态与显示。当前依据不支持宣称这些细节已达到原厂一致性。
