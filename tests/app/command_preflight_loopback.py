"""Check listen and trigger rejection before device activation, using only local peers."""
import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
from uuid import uuid4

from solution_preflight_loopback import collect, fixture


SAMPLES = Path(__file__).resolve().parents[2] / "samples"


def sample(name):
    return json.loads((SAMPLES / name / "solution.json").read_bytes())


def with_devices(model, devices):
    model["device_format_version"] = 2
    model["resources"].extend(devices["resources"])
    model["communication_signals"] = devices["communication_signals"]
    return model


def cases(devices, mode):
    if mode != "local":
        listen = ["listen", "--duration-ms", "250"]
        yield "empty_rules", devices, listen, "InvalidState"
        rule = {"id": str(uuid4()), "name": "Loopback", "device": devices["resources"][0]["id"],
                "source": {"kind": "tcp_frame", "equals": "474f"}, "enabled": False,
                "targets": [{"workflow": devices["workflows"][0]["id"], "input": "packet"}],
                "reply": {"kind": "tcp_raw", "bytes": "4b"}}
        yield "disabled_rules", dict(devices, communication_events=[rule]), listen, "InvalidState"
        missing = dict(rule, enabled=True, device=str(uuid4()))
        yield "missing_device", dict(devices, communication_events=[missing]), listen, "ResourceNotFound"
        yield "listen", dict(devices, communication_events=[dict(rule, enabled=True)]), listen, None

        camera = with_devices(sample("s6-camera"), devices)
        assert camera["resources"][0]["location"]["adapter"] == "visionpro.camera.simulated"
        direct, entry = camera["workflows"]
        # An automatically projected hardware source must be rejected by the
        # offline graph check, before TCP peers can observe any connection.
        graph = {"entries": [direct["id"]], "links": [], "bindings": []}
        yield "direct_camera_graph", dict(camera, format_version=2, graph=graph), ["run-solution"], "InvalidRunRequest"

        # Keep this fixture single-candidate until we explicitly append the backup.
        camera["workflows"] = [entry]
        camera["layouts"] = [layout for layout in camera["layouts"] if layout["workflow"] == entry["id"]]
        trigger = ["trigger", "--workflow", entry["id"]]
        # Reserve an immediate slot for every pulse. The sample's single slot
        # can legitimately queue later frames while the first is still running.
        pulses = 4
        entry["admission"].update(max_in_flight=pulses, queue_capacity=0)
        capture = trigger + ["--camera-frames", str(pulses)]
        yield "wrong_camera_input", camera, trigger + ["--frame", "1"], "InvalidRunRequest"
        fields = camera["resources"][0]["location"]["configuration"]["value"]
        enabled = next(f["value"] for f in fields if f["id"] == "enabled")
        enabled["value"] = False
        yield "disabled_device", camera, capture, "InputUnavailable"
        enabled["value"] = True
        yield "camera", camera, capture, None
        entry["enabled"] = False
        yield "disabled_camera", camera, capture, "InvalidRunRequest"

        # The requested workflow selects the shared camera, even if this candidate is disabled.
        second = json.loads(json.dumps(entry).replace(entry["id"], str(uuid4()))
                            .replace(entry["nodes"][0]["id"], str(uuid4())))
        second["name"] = "Backup"
        second["trigger"]["source"] = "loopback.backup"
        camera["workflows"].append(second)
        camera["camera_trigger_routes"] = [{"camera": entry["trigger"]["camera"]["device"],
                                            "workflows": [entry["id"], second["id"]]}]
        yield "disabled_route", camera, capture, "InputUnavailable"
        second["enabled"] = True
        yield "routed_camera", camera, capture, None

    if mode != "core":
        local = with_devices(sample("blob-analysis"), devices)
        flow = local["workflows"][0]
        trigger = ["trigger", "--workflow", flow["id"]]
        advance = trigger + ["--advance-ms", "100"] * 12
        yield "wrong_local_input", local, trigger + ["--frame", "1"], "InvalidRunRequest"
        yield "local", local, advance, None
        flow["enabled"] = False
        yield "disabled_local", local, advance, "InvalidRunRequest"


def invoke(cli, manifest, args, listeners, ping):
    traffic = [[] for _ in listeners]
    with subprocess.Popen([cli, args[0], "--solution", manifest, *args[1:]],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process, ExitStack() as stack:
        try:
            if ping:
                peer, _ = listeners[0].accept()
                stack.enter_context(peer)
                peer.settimeout(2)
                peer.sendall(b"GO\r\n")
            out, err = process.communicate(timeout=12)
            if ping:
                with peer.makefile("rb") as stream:
                    traffic[0].append(stream.read())
        finally:
            if process.poll() is None:
                process.kill()
    for packets, listener in zip(traffic, listeners):
        packets.extend(collect(listener))
    return process.returncode, out, err, traffic


def check(cli, manifest, listeners, enabled, mode, rounds):
    devices = fixture(sample("s6-communication"), listeners)
    devices["communication_signals"] = [
        {"id": str(uuid4()), "name": r["name"], "enabled": enabled, "device": r["id"],
         "source": {"kind": "solution_loaded", "delay_ms": 0}, "output": {"kind": "tcp_raw", "bytes": "4c"}}
        for r in devices["resources"]]
    failures = 0
    for name, draft, args, diagnostic in cases(devices, mode):
        manifest.write_text(json.dumps(draft), encoding="utf-8")
        connections = sent = notices = accepted = 0
        for _ in range(rounds):
            code, out, err, traffic = invoke(cli, manifest, args, listeners, name == "listen")
            packets = [payload for peer in traffic for payload in peer]
            connections += len(packets)
            sent += sum(map(len, packets))
            notices += sum(p.count(b"L") for p in packets)
            if diagnostic:
                error = json.loads(err)
                stage = {"missing_device": "load", "direct_camera_graph": "solution"}.get(name, args[0])
                assert code == 1 and not out and error["stage"] == stage, (name, code, out, err)
                issue = error["diagnostics"][0]
                assert issue["code"] == diagnostic, (name, issue)
                if diagnostic == "InvalidRunRequest":
                    target = draft["graph"]["entries"][0] if name == "direct_camera_graph" else args[2]
                    assert issue["location"]["workflow"] == target, issue
                if name in ("disabled_route", "disabled_device"):
                    assert issue["location"]["resource"] == draft["resources"][0]["id"], issue
                if name == "missing_device":
                    assert issue["location"]["resource"] == draft["communication_events"][0]["device"], issue
                continue
            assert code == 0 and not err, (name, code, out, err)
            report = json.loads(out)
            assert all(len(p) == 1 for p in traffic), (name, traffic)
            assert all(p.count(b"L") == int(enabled) for p in packets), (name, enabled, traffic)
            if name == "listen":
                assert all(report[key] == 1 for key in ("received", "matches", "replies", "accepted")), report
                assert packets[0].replace(b"L", b"") == b"KGO", traffic
                assert all(not p.replace(b"L", b"") for p in packets[1:]), traffic
                accepted += report["accepted"]
            else:
                events = report["events"]
                expected = int(args[-1]) if "--camera-frames" in args else args.count("--advance-ms")
                assert report["quiescent"] and len(events) == expected, report
                assert all(e["admission"] == "immediate" and e["result"]["status"] == "Succeeded" for e in events), (
                    name, [(e.get("admission"), e.get("result", {}).get("status")) for e in events])
                if "--camera-frames" in args:
                    camera = report["camera"]
                    assert camera["closed"] and camera["received"] == camera["accepted"] == expected, camera
                    assert camera["rejected"] == camera["duplicates"] == camera["missing"] == 0, camera
                assert all(not p.replace(b"L", b"") for p in packets), traffic
                if name == "routed_camera":
                    order = draft["camera_trigger_routes"][0]["workflows"]
                    assert report["camera"]["candidate_order"] == order
                    assert all(e["workflow"] == order[1] for e in events)
                accepted += len(events)
        print(f"case={name} endpoints={len(listeners)} signals={int(enabled)} rounds={rounds} "
              f"connections={connections} bytes={sent} notices={notices} accepted={accepted}", flush=True)
        failures += bool(diagnostic and (connections or sent or accepted))
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--mode", choices=("core", "local", "all"), default="core")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        if args.mode != "core":
            shutil.copyfile(SAMPLES / "blob-analysis/parts.png", Path(tmp, "parts.png"))
        for count in (1, 6):
            with ExitStack() as stack:
                listeners = [stack.enter_context(socket.socket()) for _ in range(count)]
                for listener in listeners:
                    listener.bind(("127.0.0.1", 0))
                    listener.listen()
                    listener.settimeout(5)
                for enabled in (False, True):
                    failures += check(args.cli.resolve(), Path(tmp, "solution.json"), listeners,
                                      enabled, args.mode, args.rounds)
    assert not failures, f"{failures} rejected groups opened device connections"


if __name__ == "__main__":
    main()
