"""Loopback FC16 fixture for the inspection station's existing message binding."""

from concurrent.futures import ThreadPoolExecutor
import select
import struct
from uuid import uuid4

from communication_peer import receive_exact


def configure(model, port):
    device, = (r for r in model["resources"] if r["kind"] == "device")
    device["name"] = "FC16 loopback"
    endpoint = device["location"]
    endpoint["adapter"] = "visionpro.modbus.tcp"
    config = endpoint["configuration"]
    fields = {f["id"]: f["value"] for f in config["value"]}
    fields["host"]["value"], fields["port"]["value"] = "127.0.0.1", str(port)
    fields["unit"]["value"], fields["read_chunk"]["value"] = "1", False

    # Extend the existing empty address list to endpoint v6 / typed holding-register v4.
    config["type"]["version"] = 6
    addresses = fields["addresses"]
    items = addresses["type"]["element"]
    row = items["element"]
    row["version"] = 4
    for kind, names in (("int64", ("value_type", "order", "encoding", "serial_mode")),
                        ("bool", ("upload", "string_nul", "auto_group")), ("string", ("area",))):
        row["fields"].extend({"id": name, "type": {"kind": kind}} for name in names)
    for name, kind in (("station", "int64"), ("follows", "string")):
        row["fields"].append({"id": name, "type": {"kind": "optional", "element": {"kind": kind}}})
    values = {
        "id": str(uuid4()), "name": "Tray result", "address": "24", "function": "16", "quantity": "32",
        "value_type": "5", "order": "0", "encoding": "1",  # String, ABCD, ASCII
        "response_timeout_ms": None, "station": None, "follows": None, "serial_mode": "0", "area": "",
        "poll": False, "suppress_duplicates": False, "upload": False, "string_nul": False, "auto_group": False,
    }
    record = [{"id": f["id"], "value": {"type": f["type"], "value": values[f["id"]]}} for f in row["fields"]]
    addresses["value"] = {"type": items, "value": [{"type": row, "value": record}]}
    next(f for f in config["type"]["fields"] if f["id"] == "addresses")["type"] = addresses["type"]
    send, = model["send_definitions"]
    assert send["device"] == device["id"] and send["pattern"] == "{data.message:text}"
    send.pop("direct_separator")
    send.update(output_mode="plc", address=values["id"])


def exchange(listener, invoke, messages, fault):
    """Validate complete requests, then drain the original connection and every reconnect."""
    transactions = set()
    writes = []
    listener.settimeout(5)
    with ThreadPoolExecutor(max_workers=1) as pool:
        pending = pool.submit(invoke)
        with listener.accept()[0] as peer:
            peer.settimeout(5)
            for message in messages:
                request = receive_exact(peer, 77)
                tx, protocol, length, unit, function, address, quantity, size = struct.unpack(">HHHBBHHB", request[:13])
                assert (protocol, length, unit, function, address, quantity, size) == (0, 71, 1, 16, 24, 32, 64), request
                assert tx not in transactions, request
                transactions.add(tx)
                assert message.isascii() and request[13:] == message.ljust(64, b"\0"), request
                if fault == "reject":
                    peer.sendall(struct.pack(">HHHBBB", tx, 0, 3, unit, function | 0x80, 2))
                    continue
                writes.append(request[13:])
                if fault == "lost-ack":
                    continue  # Leave the connection open until the client times out.
                if fault == "wrong-address":
                    address += 1
                if fault == "wrong-count":
                    quantity -= 1
                peer.sendall(struct.pack(">HHHBBHH", tx, 0, 6, unit, function, address, quantity))
            report = pending.result()
            assert peer.recv(1) == b"", "Unexpected bytes after the last FC16 request"
        while select.select([listener], [], [], 0)[0]:
            with listener.accept()[0] as retry:
                retry.settimeout(2)
                assert retry.recv(1) == b"", "FC16 resent after reconnect"
    assert writes == ([] if fault == "reject" else [m.ljust(64, b"\0") for m in messages])
    print(f"PLC FC16 {fault} requests={len(transactions)} writes={len(writes)} duplicates=0")
    return report
