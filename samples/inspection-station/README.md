# 三件托盘检测工位

[工位方案](solution.json)每轮读取一张托盘图，依次执行图像源、二值化、Blob 分析、格式化、输出图像和发送数据。工件号来自固定图像清单。流程无须手填输入，先同步保存标注图，再发送一行 TCP 消息。

## 自动核对六种工况和四种故障

使用[带 OpenCV 的桌面 Release 构建](../../docs/development.md)。在仓库根目录打开 PowerShell，运行以下命令。测试自行启动本机随机端口接收端，只在临时副本中保存方案和图片。

```powershell
$build = 'out/build/desktop-release'
$cli = "$build/source/app/visionpro_cli.exe"
$station = 'samples/inspection-station'
$env:PATH = ((Get-Content "$build/tests/app/runtime-Release.txt") -join ';') + ';' + $env:PATH
python -B tests/app/inspection_station_tests.py $cli $station
```

第一组用 `run-solution` 从六个起始位置分别执行整方案。第二组用 [runs.json](runs.json) 在同一会话内连续调用流程六次，验证自动换图。两组都按 [cases.json](cases.json) 核对公开结果、逐件判定、发送回执和对端收到的字节，并逐件比较同一构建生成的标注 PNG。

第三组在独立副本中对 P0002 注入故障。表中的存图和报文只统计故障轮。脚本要求各次故障命令退出码为 1，通过全部检查后脚本本身退出码为 0。

| 故障 | 注入方式 | 预期结果 |
| --- | --- | --- |
| 图像损坏 | 将图片内容替换为无效字节 | 图像源报 `InvalidImage`，后续节点跳过，无新图或报文 |
| 文件缺失 | 移除清单内的图片 | 加载报 `ResourceNotFound`，不启动流程，不连接 TCP |
| 存图失败 | 用普通文件占用 `results/NG` 路径 | 输出图像报 `SolutionIoFailure`，保留测量，发送跳过，占位文件不变 |
| 通信中断 | 本机端口已绑定但不监听 | 发送报 `SourceTimedOut`，保留本轮 NG 标注图，记录 `ExternalEffectUnknown` 和操作标识，无成功回执 |

故障轮不发布有效的整件判定。存图或发送失败时，工程师仍可从本轮 Blob 节点查到实测的 2 件、7200 px² 和 NG。发送超时需按操作标识核查对端，不能据此推断对端是否已处理。

[Qt 连续运行测试](../../tests/README.md#分组回归)在 P0001 成功后再注入相同四类故障。通信工况会在收到第一条完整报文后关闭监听并复位现有连接。四例均应停止在第二轮，不显示上一轮的 OK，不启动 P0003。

## 模拟 PLC 写入与停止

上面的脚本还会启动[模拟 PLC](../../tests/app/inspection_station_plc.py)，在临时副本中将唯一的发送出口改为 Modbus TCP。无需另开监听器。原方案仍使用 TCP 端口 19124。

六件托盘各写一次 FC16，站号 1，从地址 24 起写 32 个保持寄存器。原消息含工件号和 CRLF，按 ASCII、ABCD 顺序编码，尾部补零至 64 字节。正常确认时检查回执与实际请求。模拟端写入后丢弃应答、回显错误地址或数量时，程序保留标注图，报告 `ExternalEffectUnknown`，不自动补发。收到明确拒绝 `0x90/02` 时，模拟端没有写入。

在已构建 [Qt 运行视图测试](../../tests/README.md#分组回归)并设置好上面的 `$build`、`PATH` 后，可单独验证运行窗口的控制按钮。

```powershell
& "$build/tests/ui/visionpro_runtime_view_tests.exe" -platform offscreen inspection_station_plc -o "out/inspection-station-plc.log,txt"
Get-Content out/inspection-station-plc.log
```

模拟端收全请求后暂扣应答。选择「本轮后停止」会等待当前确认并停止换图。取消在途请求时，该次写入可能已经生效，应先按工件号核对 PLC 记录。恢复连接不会重发该次请求。

## 使用工位操作屏

另开一个终端，在仓库根目录启动本机接收端。它按接收块打印十六进制字节，按 `Ctrl+C` 停止。

```powershell
python -B samples/send-data/receive.py --port 19124
```

回到已设置上述变量的终端，打开工位方案。

```powershell
& "$build/source/ui/visionpro_gui.exe" "$station/solution.json"
```

1. 首次使用时，在主工具栏点击「运行界面设计」→「导入布局」，选择同目录下的 [runtime.json](runtime.json)。可先用「只读预览」核对布局。预览不会执行检测、存图或发送。
2. 点击「保存本机布局」，关闭设计器，进入「运行模式」。布局按方案 ID 保存在本机用户设置中。打开方案不会自动替换个人布局。
3. 从首张开始验证整批时，直接点击「连续运行方案」。第六轮完成后自动停止。「运行整方案」只检测一张，也会推进图像序列。需要提前结束连续检测时选择「本轮后停止」。

固定栏显示工件号和整件判定。左侧显示本轮输出图像节点的标注图，右侧显示数量、总面积、采集、存图、TCP 发送的执行状态和实际文件名。P0004 的三项执行状态均应为「成功」，整件判定为 NG。P0005 显示 0 个、0 px²。失败时先读底部诊断，再看失败或跳过的节点。

运行、快照和轮次在同源时汇总显示于底部。悬停结果可看来源和调用号。显示「上轮」时，当前检测尚未完成。回看历史请返回编辑窗口。

### 回看与连续批次

检测中点击「返回编辑」不会停止连续运行。选中「输出图像」节点，在历史表选择一轮即可锁定该轮的标注图。重新进入运行模式后，操作屏继续显示当前检测。返回工作台后按 Esc 或点「返回最新」恢复跟随。容量为 1 时，下一轮会淘汰已锁定的旧记录，工作台提示不可用。容量为 0 时只能看当前结果。

末张停止后，再点一次「连续运行方案」会从 P0001 开始新批次。样例会重复使用六个工件号，核对时应同时查看运行编号和存图回执。切换窗口和回看历史本身不会发送消息或保存图片。[综合验收命令](../../tests/README.md#工位综合验收)在每档缩放下各执行 20 批，逐件核对 120 条报文和 120 张标注图。

若只需要命令行回放，在接收端仍启动时执行以下命令。

```powershell
& $cli replay --solution "$station/solution.json" --sequence "$station/runs.json"
```

每完成一批，样例目录下的 `results/OK/` 新增两张 PNG，`results/NG/` 新增四张。按工件号和判定查找文件，如 `P0004-NG-*.png`。序号由归档目录分配。单独执行一次 `run-solution` 只处理首张图，重新启动 CLI 会从配置的起始位置读取。

## 检测规格和预期结果

六张图均为 640 × 480 的 Mono8 合成图。取灰度 0～50 的像素作前景，按 8 连通提取目标，过滤每张图上的单像素噪点。合格要求为恰好 3 件，每件面积 3200～4000 px²，总面积 10000～11600 px²，含边界。超差件仍计入有效数量和总面积。

| 工件号 | 工况 | 有效数量 | 总面积（px²） | 判定 |
| --- | --- | ---: | ---: | --- |
| [P0001](images/P0001.png) | 正常 | 3 | 10800 | OK |
| [P0002](images/P0002.png) | 缺件 | 2 | 7200 | NG |
| [P0003](images/P0003.png) | 多件 | 4 | 14400 | NG |
| [P0004](images/P0004.png) | 单件面积异常 | 3 | 10800 | NG |
| [P0005](images/P0005.png) | 空托盘 | 0 | 0 | NG |
| [P0006](images/P0006.png) | 恢复正常 | 3 | 10800 | OK |

P0004 与 P0001 的数量和总面积相同。P0004 左侧零件只有 3000 px²，应标红，另外两件各为 3900 px²，应标绿。P0005 仍有有效输入图，输出 0 件、0 面积和 NG。六轮的技术执行状态都应为 `Succeeded`。

流程公开输出为 `part_id`、`product`、`count`、`area`、`message`。每轮向 `127.0.0.1:19124` 发送一条 UTF-8 消息，行尾是实际的 CRLF 字节。例如第四轮的正文为 `SN=P0004,RESULT=NG,COUNT=3,AREA=10800.000`。TCP 写出成功仅表示本地发送完成。此样例使用本机回环，不需要相机或 PLC。

完整参数、几何基准与后续验收见 [P1 工业视觉工位](../../docs/plans/inspection-station.md)。
