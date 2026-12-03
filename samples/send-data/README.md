# 发送本轮检验消息

在桌面打开本目录的 `solution.json`。三个流程使用随附的同一张工件图，经图像源、Blob 分析、条件检测和格式化，分别把检验消息送到 TCP 设备、文本队列和全局变量。“队列发送与读回”在发送后从同一队列取出一条记录，可在最后一个节点的 `messages[0].payload.text` 查看正文。“变量写入”可在共享数据窗口查看“最近检验消息”及其版本。

## 用本机接收端复现

从仓库根目录打开第一个 PowerShell 窗口，启动只监听回环地址的接收端。

```powershell
python -B samples/send-data/receive.py --port 19123
```

样例通信资源“本机原始 TCP 接收端”使用 `127.0.0.1:19123`。如需更换端口，同时修改资源和接收端的 `--port` 参数。在第二个已配置 OpenCV 运行环境的 PowerShell 窗口执行下列命令。

```powershell
$cli = 'out/build/s67-gui/source/app/visionpro_cli.exe'
$sample = 'samples/send-data'
$model = Get-Content "$sample/solution.json" -Raw -Encoding utf8 | ConvertFrom-Json
& $cli run --solution "$sample/solution.json" --workflow $model.workflows[0].id --input sn=000123
```

接收端显示正文的十六进制字节。将这些字节按 UTF-8 读取，内容为 `SN=000123,RESULT=NG,COUNT=3,AREA=62.000`，末尾紧跟 `0D 0A`，共 **41 字节**。设备节点在 `receipt.payload` 中保存相同的正文。将命令中的流程下标换成 `1` 或 `2` 可单独运行队列或变量样例。

## 重放成功与缺值场景

```powershell
& $cli replay --solution "$sample/solution.json" --sequence "$sample/runs.json"
```

前四轮分别发送两个不同工件号、读回一条队列消息和更新一次变量。最后一轮把最小目标面积提高到 99，图中没有符合条件的目标，条件检测的最大面积输入缺失。该轮返回 `InputUnavailable`，重放进程按预期以 `1` 退出。整个重放只向接收端发送工件 `000123` 和 `000124` 两条正文。

运行使用带 OpenCV 的构建。可直接用 CTest 中的 `app.send_data` 自动核对上述结果，它会自行分配临时回环端口。[节点用法与验证命令](../../docs/design/send-data-node.md)
