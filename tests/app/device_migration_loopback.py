"""Check device identity migration on loopback and keep retired PLC nodes offline."""
from copy import deepcopy
from itertools import product
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from uuid import uuid4

from communication_cli_tests import serving
from solution_preflight_loopback import collect


def field(record, name):
    return next(item["value"] for item in record["value"] if item["id"] == name)


def assert_no_contact(*peers):
    for peer in peers:
        # The peer counts connections on its handler thread, which may still
        # be starting when the rejected CLI process exits.
        with peer.lock:
            peer.lock.wait_for(lambda: peer.connections or peer.requests, timeout=0.15)
            assert peer.connections == 0 and not peer.requests, (
                peer.server_address, peer.connections, len(peer.requests))


def tcp_identities(cli):
    sample = Path(__file__).resolve().parents[2] / "samples/s6-communication/solution.json"
    source = json.loads(sample.read_bytes())
    tcp, = (r for r in source["resources"] if r["location"]["adapter"] == "visionpro.tcp")
    send, = (s for s in source["send_definitions"] if s["device"] == tcp["id"])
    event, = (e for e in source["communication_events"] if e["device"] == tcp["id"])
    source.update(resources=[tcp], workflows=source["workflows"][:1], layouts=[],
                  communication_events=[event], send_definitions=[send])
    with tempfile.TemporaryDirectory() as scratch, socket.socket() as listener:
        manifest = Path(scratch, "solution.json")
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        settings = tcp["location"]["configuration"]
        field(settings, "host")["value"] = "127.0.0.1"
        field(settings, "port")["value"] = str(listener.getsockname()[1])
        field(settings, "auto_reconnect")["value"] = False

        def check(legacy, count, device_case, event_case, send_case, conflict=False):
            model = deepcopy(source)
            if legacy:
                del model["device_format_version"]
            for index in range(1, count):
                alias = str(uuid4())
                model["resources"].append(dict(deepcopy(tcp), id=device_case(alias), name=f"Alias {index}"))
            model["communication_events"][0]["device"] = event_case(alias)
            model["send_definitions"][0]["device"] = send_case(alias)
            if conflict:
                field(model["resources"][-1]["location"]["configuration"], "auto_reconnect")["value"] = True
            original = json.dumps(model).encode()
            manifest.write_bytes(original)
            save = subprocess.run([cli, "save", "--solution", manifest], capture_output=True, timeout=12)
            assert not collect(listener), "Saving the draft contacted a device"
            if conflict:
                assert save.returncode == 1 and manifest.read_bytes() == original, save.stdout
                assert any(d["code"] == "InvalidResource" for d in json.loads(save.stderr)["diagnostics"]), save.stderr
                return
            assert save.returncode == 0, save.stderr
            saved = json.loads(manifest.read_bytes())
            expected = [tcp["id"]] if legacy else [r["id"].lower() for r in model["resources"]]
            assert saved["device_format_version"] == 2 and [r["id"] for r in saved["resources"]] == expected
            assert saved["communication_events"][0]["device"] == saved["send_definitions"][0]["device"] == expected[-1]
            if not legacy:
                warnings = json.loads(save.stdout)["load_diagnostics"]
                assert {d["location"].get("resource") for d in warnings if d["severity"] == "Warning"
                        and d["code"] == "InvalidResource"} == set(expected[1:]), warnings
            run = subprocess.run([cli, "run", "--solution", manifest, "--workflow", model["workflows"][0]["id"]],
                                 capture_output=True, timeout=12)
            assert run.returncode == 0, run.stderr
            packets = collect(listener)
            assert len(packets) == len(expected) and list(filter(bool, packets)) == [b"A\0B"], packets

        for spelling in product((str.lower, str.upper), repeat=3):
            check(True, 2, *spelling)
        print("legacy TCP UUID combinations=8 connections=1/each packets=1/each")
        for count in (2, 6):
            check(False, count, str.upper, str.lower, str.upper)
            print(f"v2 TCP devices={count} warnings={count - 1} connections={count} packets=1")
        for legacy in (True, False):
            check(legacy, 2, str.upper, str.lower, str.upper, conflict=True)
        print("legacy and v2 conflicts=2 unchanged=2 connections=0")


def main():
    cli, migrator, legacy = (Path(arg).resolve() for arg in sys.argv[1:])
    tcp_identities(cli)
    with tempfile.TemporaryDirectory() as scratch, serving("modbus") as chosen, serving("modbus") as other:
        old = Path(scratch, "old")
        old.mkdir()
        source = json.loads(legacy.read_bytes())
        field(source["resources"][0]["location"]["configuration"], "port")["value"] = str(chosen.server_address[1])
        old_manifest = old / "solution.json"
        old_manifest.write_text(json.dumps(source, ensure_ascii=False), encoding="utf-8")
        original = old_manifest.read_bytes()
        flow = source["workflows"][0]
        blocked = subprocess.run([cli, "run", "--solution", old_manifest, "--workflow", flow["id"]],
                                 capture_output=True, timeout=12)
        assert blocked.returncode != 0 and json.loads(blocked.stderr)["stage"] == "device_migration", blocked.stderr
        targets = [Path(scratch, "migrated"), Path(scratch, "new")]
        for target, choice in zip(targets, ("bind-plc", "new-plc")):
            result = subprocess.run([migrator, old, target, choice, str(other.server_address[1])],
                                    capture_output=True, timeout=12)
            assert result.returncode == 0, result.stderr
        assert old_manifest.read_bytes() == original
        assert_no_contact(chosen, other)
        identities = []
        for target in targets:
            manifest = target / "solution.json"
            saved = json.loads(manifest.read_bytes())
            assert saved["device_format_version"] == 2
            device = saved["resources"][0]
            config = device["location"]["configuration"]
            assert field(config, "managed")["value"] is True
            rows = field(config, "addresses")["value"]
            assert len(rows) == 2
            identities.append({device["id"], *(field(row, "id")["value"] for row in rows)})
            if target == targets[0]:
                imported, = saved["send_definitions"]
                writer = saved["workflows"][0]["nodes"][0]
                assert imported["device"] == writer["resources"][0]["resource"]["id"] == device["id"]
                reference = next(b for b in writer["bindings"] if b["target"]["id"] == "plc_address_id")
                assert imported["address"] == reference["sources"][0]["value"]["value"]
            original_target = manifest.read_bytes()
            missing = subprocess.run([cli, "run", "--solution", manifest, "--workflow", "00000000-0000-4000-8000-000000000001"],
                                     capture_output=True, timeout=12)
            assert missing.returncode != 0 and json.loads(missing.stderr)["stage"] == "request", missing.stderr
            assert_no_contact(chosen, other)
            blocked = subprocess.run([cli, "run", "--solution", manifest, "--workflow", flow["id"]],
                                     capture_output=True, timeout=12)
            assert blocked.returncode != 0, blocked.stdout
            failure = json.loads(blocked.stderr)
            assert failure["stage"] == "admission", failure
            assert any(d["code"] == "UnknownTool" for d in failure["diagnostics"]), failure
            assert manifest.read_bytes() == original_target
            assert_no_contact(chosen, other)
        assert identities[0].isdisjoint(identities[1])


if __name__ == "__main__":
    main()
