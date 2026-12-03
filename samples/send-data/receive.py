"""Display the raw bytes received on a loopback TCP port."""

import argparse
import socket


def listen(port):
    return socket.create_server(("127.0.0.1", port))


def chunks(connection, size=4096):
    while data := connection.recv(size):
        yield data


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=19123)
    args = parser.parse_args()
    with listen(args.port) as server:
        print(f"Listening on 127.0.0.1:{server.getsockname()[1]}", flush=True)
        try:
            while True:
                connection, peer = server.accept()
                with connection:
                    print(f"Connected: {peer}", flush=True)
                    for block in chunks(connection):
                        print(block.hex(" ").upper(), flush=True)
        except KeyboardInterrupt:
            pass
