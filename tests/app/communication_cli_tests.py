"""Run the production CLI against independent loopback peers; inspect requests on the wire."""

import argparse
import copy
from contextlib import contextmanager
import json
from pathlib import Path
import subprocess
import tempfile
import threading

from communication_peer import Peer


@contextmanager
def serving(protocol, fault=None):
    with Peer(protocol, fault=fault) as peer:
        worker = threading.Thread(target=peer.serve_forever, kwargs={"poll_interval": 0.02})
        worker.start()
        try:
            yield peer
        finally:
            peer.shutdown()
            worker.join()


def node(report, uid):
    return next(item for item in report["nodes"] if item["id"] == uid)


def produced(call, port):
    slot = next(output for output in call["outputs"] if output["id"] == port)
    assert slot["status"] == "Produced", slot
    return slot["value"]


def sent(call, row):
    assert call["status"] == "Succeeded" and produced(call, "module_status") == "1", call
    # send_data publishes host time as an output and has no adapter-reported clock.
    assert "adapter_duration" not in call and "host_elapsed_ns" not in call, call
    assert produced(call, "elapsed_ms") >= 0
    assert produced(call, "sent_count") == "1" and produced(call, "skipped_count") == "0"
    receipt = produced(call, "receipt")
    item, = receipt["items"]
    assert receipt["destination"] == "device" and receipt["targets"] == [item["target"]], receipt
    assert item["row_id"] == row and item["state"] == "sent", item
    return receipt


class Fixture:
    def __init__(self, args, directory):
        self.cli = args.cli.resolve()
        self.template = json.loads(args.solution.read_bytes())
        self.manifest = Path(directory) / "solution.json"

    def setup(self, peer):
        self.solution = copy.deepcopy(self.template)
        adapter = {"tcp": "visionpro.tcp", "modbus": "visionpro.modbus.tcp"}[peer.protocol]
        resources = self.solution["resources"]
        target, = (r for r in resources if r["location"]["adapter"] == adapter)
        for resource in resources:
            fields = {f["id"]: f["value"] for f in resource["location"]["configuration"]["value"]}
            fields["enabled"]["value"] = resource is target
            if resource is target:
                fields["host"]["value"], fields["port"]["value"] = peer.server_address[0], str(peer.server_address[1])
        send, = (d for d in self.solution["send_definitions"] if d["device"] == target["id"])
        flow, = (w for w in self.solution["workflows"] if w["nodes"][0]["configuration"]["send_definition"] == send["id"])
        return flow

    def invoke(self, flow, *args, command="run", expected=0):
        self.manifest.write_text(json.dumps(self.solution, ensure_ascii=False), encoding="utf-8")
        result = subprocess.run([self.cli, command, "--solution", self.manifest, "--workflow", flow["id"], *args],
                                capture_output=True, timeout=12)
        assert result.returncode == expected, (result.returncode, result.stderr.decode(), result.stdout[-800:])
        return json.loads(result.stdout) if result.stdout else json.loads(result.stderr)


def tcp_checks(suite):
    with serving("tcp") as peer:
        flow = suite.setup(peer)
        packets = [b"A\x00B", b"\x00\xff", "工件=41".encode(), "工件=42".encode()]
        for i, packet in enumerate(packets):
            args = [] if i == 0 else ["--input", "packet=" + packet.hex()]
            result = suite.invoke(flow, *args)
            assert result["quiescent"] and result["status"] == "Succeeded"
            receipt = sent(node(result, flow["entries"][0]), "packet")
            assert receipt["bytes_sent"] == str(len(packet))
            assert receipt["payload"] == {"hex": packet.hex(), "size": len(packet)}
        with peer.lock:
            assert peer.lock.wait_for(lambda: len(peer.messages) >= len(packets), timeout=2)
            assert peer.messages == packets and peer.connections == len(packets)
        bad = suite.invoke(flow, "--input", "packet=0x12", expected=2)
        assert bad["stage"] == "arguments" and peer.connections == len(packets)


def plc_checks(suite):
    with serving("modbus") as peer:
        flow = suite.setup(peer)
        out = suite.invoke(flow)
        write = node(out, flow["entries"][0])
        receipt = sent(write, "setpoint")
        assert receipt["bytes_sent"] is None and receipt["payload"] is None
        assert peer.writes == [(1, 16, 4660)] and peer.connections == 1
        assert [request[2:].hex() for request in peer.requests] == ["00000006010600101234"]
        assert peer.responses == peer.requests

    with serving("modbus", "lost-ack") as peer:
        flow = suite.setup(peer)
        out = suite.invoke(flow, expected=1)
        write = node(out, flow["entries"][0])
        assert any(d["code"] == "ExternalEffectUnknown" for d in write["diagnostics"]), write
        assert write["status"] == "Failed" and produced(write, "module_status") == "0"
        assert len(write["attempts"]) == 1 and peer.writes == [(1, 16, 4660)]
        assert [request[2:].hex() for request in peer.requests] == ["00000006010600101234"]
        assert not peer.responses


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("protocol", choices=["tcp", "plc"])
    parser.add_argument("cli", type=Path)
    parser.add_argument("solution", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        fixture = Fixture(args, directory)
        (tcp_checks if args.protocol == "tcp" else plc_checks)(fixture)
    print(args.protocol, "loopback CLI acceptance passed")
