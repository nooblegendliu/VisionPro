# 通信设备发送与接收

两个手动流程可在桌面或 CLI 中单独执行。CLI 可使用基础构建，本机对端需要 Python 3。端点均为 `127.0.0.1`，TCP 使用 16111，Modbus TCP 使用 16112。两个设备配置为启用，方案启动后可能分别建立连接。手动发送才会执行对应节点的写入。

| 流程 | 本机对端收到的内容 |
| --- | --- |
| TCP 发送二进制正文 | 公开输入 `packet` 原样送出，默认字节 `41 00 42`。 |
| PLC 写入保持寄存器 | 选择地址表中的 FC06 写入项，将寄存器 16 设为 4660（`0x1234`）。 |

## 接收一条 TCP 心跳

「TCP 心跳应答」是方案级设备事件。它在收到以 CRLF 结束的 `PING` 消息时，向同一连接回复 `PONG` 和 CRLF。该事件没有绑定执行流程。

在第一个 PowerShell 窗口启动本机 TCP 对端。命令等待 VisionPro 连接，发送一条心跳并显示应答。

```powershell
@'
import socket
with socket.socket() as server:
    server.bind(("127.0.0.1", 16111))
    server.listen(1)
    connection, _ = server.accept()
    with connection, connection.makefile("rb") as stream:
        connection.settimeout(5)
        connection.sendall(b"PING\r\n")
        print(stream.readline())
'@ | python -B -
```

在已配置运行环境的第二个窗口，从仓库根目录启动监听。命令中的构建目录按本机配置替换。[构建与运行环境](../../docs/development.md)

```powershell
& ./out/build/desktop-release/source/app/visionpro_cli.exe listen --solution samples/s6-communication/solution.json --duration-ms 3000
```

第一个窗口显示 `b'PONG\r\n'`。CLI 的 `received`、`matches` 和 `replies` 均为 1，`accepted` 为 0。PLC 写入需要显式运行对应流程。

[发送数据契约](../../docs/design/send-data-node.md) · [本机回环测试入口](../../tests/README.md)
