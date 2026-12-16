"""Exercise queued relative scheme switches on one real TCP connection."""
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


def main():
    cli, sample = map(Path, sys.argv[1:])
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(7)
        old, new = Path(tmp, "old"), Path(tmp, "new")
        old.mkdir()
        new.mkdir()
        template = json.loads(sample.read_bytes())
        # Keep both schemes offline except for the old scheme's temporary loopback listener.
        for resource in template["resources"]:
            fields = resource["location"]["configuration"]["value"]
            next(f for f in fields if f["id"] == "enabled")["value"]["value"] = False
        target = dict(template, id=str(uuid4()), communication_events=[])
        (new / "solution.json").write_text(json.dumps(target), encoding="utf-8")
        device = next(d for d in template["resources"] if d["location"].get("adapter") == "visionpro.tcp")
        fields = {f["id"]: f["value"] for f in device["location"]["configuration"]["value"]}
        fields["enabled"]["value"] = True
        fields["host"]["value"] = "127.0.0.1"
        fields["port"]["value"] = str(listener.getsockname()[1])
        template["communication_events"] = [rule(device["id"], "bad", "../missing"),
                                             rule(device["id"], "good", "../new/solution.json")]
        manifest = old / "solution.json"
        manifest.write_text(json.dumps(template), encoding="utf-8")
        with subprocess.Popen([cli, "listen", "--solution", manifest, "--duration-ms", "5000"],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            try:
                peer, _ = listener.accept()
                with peer, peer.makefile("rb") as stream:
                    peer.settimeout(5)
                    peer.sendall(b"bad\r\ngood\r\n")
                    assert stream.read(2) == b"KK"
                    out, err = process.communicate(timeout=8)
                assert process.returncode == 0, (out, err)
                report = json.loads(out)
                assert report["solution"] == target["id"], report
                assert report["received"] == 2 and report["replies"] == 2, report
                assert [r["installed"] for r in report["switches"]] == [False, True], report
            finally:
                if process.poll() is None:
                    process.kill()


if __name__ == "__main__":
    main()
