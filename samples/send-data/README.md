# 发送本轮检验消息

使用启用 OpenCV 的构建。三个流程使用同一张工件图，经图像源、Blob 分析、条件检测和格式化，分别把本轮检验消息送到 TCP 设备、文本队列和全局变量。在桌面打开 `solution.json` 后，队列发送的回执 `items[0]` 显示目标队列、入队状态和消息 ID；正文位于上一节点的 `text`。变量写入结果可在共享数据窗口查看“最近检验消息”及其版本。

## 用本机接收端复现

从仓库根目录打开第一个 PowerShell 窗口，使用 Python 3 启动只监听回环地址的接收端。

```powershell
python -B samples/send-data/receive.py --port 19123
```

样例启用了 `127.0.0.1:19123` 的设备连接，断线后自动重连。只有“设备发送”流程写出 TCP 检验消息；另外两个流程可单独执行，分别更新本次会话的队列和变量。接收端按每次读取显示字节，单段输出可能只是一条消息的一部分。更换端口时，在方案副本与接收端同时设置新端口。第二个 PowerShell 窗口使用已配置 OpenCV 运行库的环境，从仓库根目录执行，构建目录按本机配置替换。[构建与运行环境](../../docs/development.md)

```powershell
$cli = 'out/build/desktop-release/source/app/visionpro_cli.exe'
$sample = 'samples/send-data'
$model = Get-Content "$sample/solution.json" -Raw -Encoding utf8 | ConvertFrom-Json
& $cli run --solution "$sample/solution.json" --workflow $model.workflows[0].id
```

三个流程的图像源分别从 123 开始计数。格式化订阅本轮图像源的 `sn`，使用 `%06d` 补足六位。每次启动新的 CLI 会话，首次输出的工件号为 `000123`。

接收端显示正文的十六进制字节。将这些字节按 UTF-8 读取，内容为 `SN=000123,RESULT=NG,COUNT=3,AREA=62.000`，末尾紧跟 `0D 0A`，共 **41 字节**。设备节点在 `receipt.payload` 中保存相同的正文。将命令中的流程下标换成 `1` 或 `2` 可单独运行队列或变量样例。

## 重放成功与缺值场景

```powershell
& $cli replay --solution "$sample/solution.json" --sequence "$sample/runs.json"
```

前四轮分别发送两个不同工件号、向队列投递一条消息和更新一次变量。最后一轮把最小目标面积提高到 99，图中没有符合条件的目标，条件检测的最大面积输入缺失。该轮返回 `InputUnavailable`，重放进程按预期以 `1` 退出。整个重放只向接收端发送工件 `000123` 和 `000124` 两条正文。

[发送数据契约](../../docs/design/send-data-node.md) · [测试入口](../../tests/README.md)
