"""Exercise relative switches before and after capture replacement on loopback."""
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from uuid import uuid4


def rule(device, text, target):
    return {"id": str(uuid4()), "name": text, "enabled": True, "device": device,
            "source": {"kind": "tcp_frame", "equals": text.encode().hex()}, "targets": [],
            "reply": {"kind": "tcp_raw", "bytes": "4b"}, "switch_solution": target}


def exercise(cli, sample, fixture=None, same_id=False):
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(7)
        old, new, draft = Path(tmp, "old"), Path(tmp, "new"), Path(tmp, "draft")
        old.mkdir()
        new.mkdir()
        draft.mkdir()
        template = json.loads(sample.read_bytes())
        # Keep both schemes offline except for the old scheme's temporary loopback listener.
        for resource in template["resources"]:
            fields = resource["location"]["configuration"]["value"]
            next(f for f in fields if f["id"] == "enabled")["value"]["value"] = False
        target = dict(template, id=template["id"] if same_id else str(uuid4()), communication_events=[])
        (new / "solution.json").write_text(json.dumps(target), encoding="utf-8")
        # A readable legacy device draft cannot be activated until it is saved.
        legacy = dict(target)
        del legacy["device_format_version"]
        (draft / "solution.json").write_text(json.dumps(legacy), encoding="utf-8")
        device = next(d for d in template["resources"] if d["location"].get("adapter") == "visionpro.tcp")
        fields = {f["id"]: f["value"] for f in device["location"]["configuration"]["value"]}
        fields["enabled"]["value"] = True
        fields["host"]["value"] = "127.0.0.1"
        fields["port"]["value"] = str(listener.getsockname()[1])
        template["communication_events"] = [rule(device["id"], "bad", "../missing"),
                                             rule(device["id"], "draft", "../draft"),
                                             rule(device["id"], "good", "../new/solution.json")]
        manifest = old / "solution.json"
        manifest.write_text(json.dumps(template), encoding="utf-8")
        command = ([fixture, old, "listen-release-failure"] if fixture else
                   [cli, "listen", "--solution", manifest, "--duration-ms", "5000"])
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            try:
                peer, _ = listener.accept()
                with peer, peer.makefile("rb") as stream:
                    peer.settimeout(5)
                    peer.sendall(b"bad\r\ndraft\r\ngood\r\n")
                    assert stream.read(3) == b"KKK"
                    out, err = process.communicate(timeout=8)
                    assert stream.read(1) == b"", "Unexpected reply after switching"
                if fixture:
                    assert process.returncode == 1 and not out, (out, err)
                    report = json.loads(err)
                    assert report["stage"] == "listen_switch" and report["solution"] == target["id"], report
                    assert report["path"] == "../new/solution.json", report
                    error, = report["diagnostics"]
                    assert error["code"] == "ExecutionBoundaryFailure" and error["location"]["solution"] == target["id"], report
                    return
                assert process.returncode == 0, (out, err)
                report = json.loads(out)
                assert report["solution"] == target["id"], report
                assert report["received"] == 3 and report["replies"] == 3, report
                assert [r["installed"] for r in report["switches"]] == [False, False, True], report
                assert all(r["error"] for r in report["switches"][:2]), report
            finally:
                if process.poll() is None:
                    process.kill()


if __name__ == "__main__":
    executable, source, *fixtures = map(Path, sys.argv[1:])
    exercise(executable, source)
    if fixtures:
        fixture_path, = fixtures
        exercise(executable, source, fixture_path)
        exercise(executable, source, fixture_path, same_id=True)
