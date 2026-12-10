# 通信设备发送与接收

方案包含两个手动流程。「TCP 发送二进制正文」通过发送定义将公开输入 `packet` 原样发送，默认正文为 `41 00 42`。「PLC 写入保持寄存器」使用地址表中的 FC06 写入项，将寄存器 16 设为 4660。两个设备均使用回环地址，TCP 和 Modbus TCP 的默认端口分别为 16111 和 16112。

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

在已配置运行环境的第二个窗口，从仓库根目录启动监听。

```powershell
& ./out/build/s67-gui/source/app/visionpro_cli.exe listen --solution samples/s6-communication/solution.json --duration-ms 3000
```

第一个窗口显示 `b'PONG\r\n'`。CLI 的 `received`、`matches` 和 `replies` 均为 1，`accepted` 为 0。监听期间未执行 PLC 写入流程。
