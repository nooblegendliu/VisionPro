"""K5: verify the shipped inspection workflows against a real raw TCP receiver."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs


def exercise(cli, sample, folder):
    sys.path.insert(0, str(sample))
    from receive import chunks, listen

    root = folder / "sample"
    shutil.copytree(sample, root)
    manifest = root / "solution.json"
    model = json.loads(manifest.read_bytes())
    device = next(r for r in model["resources"] if r["kind"] == "device")
    port = next(f for f in device["location"]["configuration"]["value"] if f["id"] == "port")
    with listen(0) as server:
        port["value"]["value"] = str(server.getsockname()[1])
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        saved = subprocess.run([cli, "save", "--solution", manifest], capture_output=True, timeout=30)
        assert saved.returncode == 0 and json.loads(saved.stdout)["status"] == "Committed", saved.stderr
        model = json.loads(manifest.read_bytes())
        tcp, queue, variables = model["workflows"]
        run = subprocess.run([cli, "replay", "--solution", manifest, "--sequence", root / "runs.json"],
                             capture_output=True, timeout=30)
        # The last workpiece has no eligible Blob measurement. All five requests
        # share one CLI session, so this also checks against stale-run results.
        assert run.returncode == 1, (run.returncode, run.stderr.decode("utf-8", "replace"))
        reports = json.loads(run.stdout)["runs"]
        assert [r["status"] for r in reports] == ["Succeeded"] * 4 + ["Failed"], run.stderr
        assert len({r["session"] for r in reports}) == 1 and len({r["run"] for r in reports}) == 5
        wire = bytearray()
        server.setblocking(False)
        # With a small fixture, the local OS buffers the writes until CLI exit.
        # Drain every connection, including unexpected writes on a new socket.
        while True:
            try:
                connection, _ = server.accept()
            except BlockingIOError:
                break
            with connection:
                connection.settimeout(3)
                for chunk in chunks(connection, size=3):
                    wire.extend(chunk)

    expected = [f"SN={sn},RESULT=NG,COUNT=3,AREA=62.000\r\n" for sn in ("000123", "000124")]
    print(f"TCP expected={''.join(expected).encode().hex()} actual={wire.hex()}")
    assert bytes(wire) == "".join(expected).encode(), wire
    assert [int(outputs(r, tcp["nodes"][0])["sn"]) for r in (reports[0], reports[1], reports[4])] == [123, 124, 125]
    for report, message in zip(reports[:2], expected):
        data = outputs(report, tcp["nodes"][-1])
        assert outputs(report, tcp["nodes"][-2])["text"] == message
        assert data["sent_count"] == "1" and data["skipped_count"] == "0"
        receipt = data["receipt"]
        assert bytes.fromhex(receipt["payload"]["hex"]) == message.encode()
        assert int(receipt["bytes_sent"]) == len(message.encode())

    enqueued = outputs(reports[2], queue["nodes"][-1])
    assert outputs(reports[2], queue["nodes"][-2])["text"] == expected[0]
    item, = enqueued["receipt"]["items"]
    assert enqueued["sent_count"] == "1" and enqueued["receipt"]["destination"] == "queue"
    assert item["state"] == "enqueued" and item["row_id"] == model["queues"][0]["id"]
    updated = outputs(reports[3], variables["nodes"][-1])["receipt"]
    assert outputs(reports[3], variables["nodes"][-2])["text"] == expected[0]
    assert updated["items"][0]["state"] == "updated" and updated["items"][0]["summary"] == expected[0]
    for node in tcp["nodes"][-2:]:
        assert node["id"] not in reports[4]["call_order"] and not outputs(reports[4], node)
    assert "InputUnavailable" in {d["code"] for d in reports[4]["diagnostics"]}
    print("K5 passed: two exact TCP messages, queue delivery, variable update and no stale send.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder))
