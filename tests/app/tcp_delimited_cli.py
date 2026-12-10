"""Load a saved delimiter setting and check two device-event replies on the wire."""
import json
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

from uuid import uuid4


def respond(listener):
    conn, _ = listener.accept()
    with conn:
        conn.settimeout(5)
        with conn.makefile("rb") as stream:
            conn.sendall(b"part\x00\xff\r")
            conn.sendall(b"\nNEXT\r\n")
            assert stream.read(4) == b"A\x00B\xfe"


def main():
    cli, fixture = map(Path, sys.argv[1:])
    sample = Path(__file__).resolve().parents[2] / "samples/s6-communication/solution.json"
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5)
        template = json.loads(sample.read_bytes())
        old, new = Path(tmp, "old"), Path(tmp, "new")
        old.mkdir()
        tcp = next(r for r in template["resources"] if r["location"].get("adapter") == "visionpro.tcp")
        template.update(resources=[tcp], layouts=[], workflows=[], send_definitions=[])
        template["communication_events"] = [
            {"id": str(uuid4()), "name": name, "enabled": True, "device": tcp["id"],
             "source": {"kind": "tcp_frame", "equals": request.hex()}, "targets": [],
             "reply": {"kind": "tcp_raw", "bytes": reply.hex()}}
            for name, request, reply in [("part", b"part\x00\xff", b"A\x00B"), ("next", b"NEXT", b"\xfe")]
        ]
        fields = {f["id"]: f["value"] for f in tcp["location"]["configuration"]["value"]}
        fields["port"]["value"] = str(listener.getsockname()[1])
        fields["receive_delimiter"]["value"]["value"] = "0a"
        manifest = old / "solution.json"
        manifest.write_text(json.dumps(template, ensure_ascii=False), encoding="utf-8")
        original = manifest.read_bytes()
        subprocess.run([fixture, old, new, "tcp-crlf"], check=True, timeout=10)
        assert original == manifest.read_bytes()
        saved = json.loads((new / "solution.json").read_bytes())
        endpoint = next(r for r in saved["resources"] if r["id"] == tcp["id"])
        assert saved["device_format_version"] == 2
        fields = endpoint["location"]["configuration"]["value"]
        delimiter = next(f["value"] for f in fields if f["id"] == "receive_delimiter")
        assert delimiter["value"]["value"].lower() == "0d0a"
        with ThreadPoolExecutor(max_workers=1) as pool:
            peer = pool.submit(respond, listener)
            completed = subprocess.run([cli, "listen", "--solution", new / "solution.json", "--duration-ms", "2500"],
                                       capture_output=True, timeout=10)
            assert completed.returncode == 0, (completed.stdout, completed.stderr)
            peer.result()
        report = json.loads(completed.stdout)
        assert (report["received"], report["matches"], report["replies"], report["accepted"]) == (2, 2, 2, 0), report


if __name__ == "__main__":
    main()
