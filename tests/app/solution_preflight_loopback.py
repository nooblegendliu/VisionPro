"""Check run-solution rejection before any connection to the solution's devices."""
import argparse
from contextlib import ExitStack
from copy import deepcopy
import json
from pathlib import Path
import select
import socket
import subprocess
import tempfile
from uuid import uuid4


def fixture(source, listeners):
    # Only the simulated TCP targets are retained. Never contact the sample PLC or fixed ports.
    tcp = next(r for r in source["resources"] if r["location"].get("adapter") == "visionpro.tcp")
    flow = source["workflows"][0]
    definition = next(d for d in source["send_definitions"] if d["device"] == tcp["id"])
    model = dict(source, format_version=2, resources=[], workflows=[], send_definitions=[],
                 layouts=[], communication_events=[])
    for index, listener in enumerate(listeners):
        device, entry, send = deepcopy((tcp, flow, definition))
        device.update(id=str(uuid4()), name=f"TCP {index}")
        fields = {f["id"]: f["value"] for f in device["location"]["configuration"]["value"]}
        fields["host"]["value"], fields["port"]["value"] = "127.0.0.1", str(listener.getsockname()[1])
        fields["enabled"]["value"], fields["auto_reconnect"]["value"] = True, False
        send.update(id=str(uuid4()), name=f"Packet {index}", device=device["id"])
        entry.update(id=str(uuid4()), name=f"Entry {index}")
        entry["interface"]["id"] = f"test.entry{index}"
        node, = entry["nodes"]
        node["id"] = str(uuid4())
        node["configuration"]["send_definition"] = send["id"]
        node["bindings"][0]["sources"][0]["value"]["workflow"] = entry["id"]
        entry["entries"] = [node["id"]]
        model["resources"].append(device)
        model["workflows"].append(entry)
        model["send_definitions"].append(send)
    packet, = model["workflows"][-1]["interface"]["inputs"]
    packet.update(required=True, default_value=None)
    packet["constraints"]["max_length"] = "3"
    model["graph"] = {"entries": [f["id"] for f in model["workflows"]], "links": [], "bindings": []}
    return model


def rejected_cases(model):
    model = deepcopy(model)
    model["communication_signals"] = [{
        "id": str(uuid4()), "name": "Load notice", "enabled": True, "device": model["resources"][0]["id"],
        "source": {"kind": "solution_loaded", "delay_ms": 0}, "output": {"kind": "tcp_raw", "bytes": "4c"},
    }]
    entry = model["graph"]["entries"][-1]
    no_graph = deepcopy(model)
    no_graph["format_version"] = 1
    del no_graph["graph"]
    yield "no_graph", no_graph, [], 1, "solution", "InvalidRunRequest"
    invalid = deepcopy(model)
    invalid["graph"]["entries"].append(entry)
    yield "duplicate_entry", invalid, [], 1, "load", "DuplicateIdentity"
    yield "unknown_entry", model, ["--entry-input", f"{uuid4()}/packet=00"], 2, "arguments", "InvalidRunRequest"
    disabled = deepcopy(model)
    disabled["workflows"][-1]["enabled"] = False
    yield "disabled_entry", disabled, ["--entry-input", f"{entry}/packet=00"], 2, "arguments", "InvalidRunRequest"
    yield "unknown_input", model, ["--entry-input", f"{entry}/unknown=00"], 2, "arguments", "InvalidRunRequest"
    yield "bad_hex", model, ["--entry-input", f"{entry}/packet=zz"], 2, "arguments", "InvalidRunRequest"
    yield "missing_input", model, [], 1, "solution", "MissingRequiredValue"
    yield "oversize", model, ["--entry-input", f"{entry}/packet=01020304"], 1, "solution", "ConstraintViolation"


def collect(listener):
    # Even a connection closed without sending anything remains queued for accept.
    packets = []
    while select.select([listener], [], [], 0)[0]:
        try:
            peer, _ = listener.accept()
            with peer:
                peer.settimeout(2)
                with peer.makefile("rb") as stream:
                    packets.append(stream.read())
        except (ConnectionResetError, ConnectionAbortedError):
            packets.append(b"")
    return packets


def check(cli, source, manifest, count, rounds):
    with ExitStack() as stack:
        listeners = [stack.enter_context(socket.socket()) for _ in range(count)]
        for listener in listeners:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
        model = fixture(source, listeners)

        def run(draft, args):
            manifest.write_text(json.dumps(draft), encoding="utf-8")
            process = subprocess.run([cli, "run-solution", "--solution", manifest, *args],
                                     timeout=15, capture_output=True)
            return process, [collect(listener) for listener in listeners]

        failures = 0
        for name, draft, args, code, stage, diagnostic in rejected_cases(model):
            connections = sent = 0
            for _ in range(rounds):
                process, traffic = run(draft, args)
                error = json.loads(process.stderr)
                assert process.returncode == code and error["stage"] == stage, (name, code, stage, error)
                assert any(item["code"] == diagnostic for item in error["diagnostics"]), (name, error)
                connections += sum(map(len, traffic))
                sent += sum(len(payload) for peer in traffic for payload in peer)
            print(f"endpoints={count} case={name} rounds={rounds} connections={connections} bytes={sent}", flush=True)
            failures += bool(connections)

        entry = model["graph"]["entries"][-1]
        for _ in range(rounds):
            process, traffic = run(model, ["--entry-input", f"{entry}/packet=ff005a"])
            assert process.returncode == 0, process.stderr
            report = json.loads(process.stdout)
            assert report["status"] == "Succeeded" and len(report["runs"]) == count, report
            assert traffic == [[b"A\x00B"]] * (count - 1) + [[b"\xff\x00Z"]], traffic
        print(f"endpoints={count} case=accepted rounds={rounds} verified_packets={count * rounds}", flush=True)
        return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--rounds", type=int, default=1)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    sample = Path(__file__).resolve().parents[2] / "samples/s6-communication/solution.json"
    source = json.loads(sample.read_bytes())
    with tempfile.TemporaryDirectory() as directory:
        manifest = Path(directory, "solution.json")
        failures = sum(check(args.cli.resolve(), source, manifest, n, args.rounds) for n in (1, 2, 6))
    assert not failures, f"{failures} rejected case groups opened device connections"


if __name__ == "__main__":
    main()
