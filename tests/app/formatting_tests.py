"""Run both shipped formatting workflows, including their image and UTF-8 consumers."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs, set_fields, real
from condition_detection_tests import field, value


def exercise(cli, folder):
    manifest = folder / "solution.json"

    def command(action, *args, error=None):
        proc = subprocess.run([cli, action, "--solution", manifest, *args], capture_output=True, timeout=30)
        assert proc.returncode == (1 if error else 0), (args, proc.stderr.decode("utf-8", "replace"), proc.stdout[-1200:])
        if error:
            assert error in [d["code"] for d in json.loads(proc.stderr)["diagnostics"]], proc.stderr
        return json.loads(proc.stdout) if proc.stdout.strip() else None

    def record(report, node):
        return next(n for n in report["nodes"] if n["id"] == node["id"])

    def replay():
        model = json.loads(manifest.read_bytes())
        a, b = model["workflows"]
        _, _, condition, formatter, image = a["nodes"]
        branch, left, right, merge, encoder = b["nodes"]
        inspection, *cases = command("replay", "--sequence", folder / "runs.json")["runs"]
        data = outputs(inspection, formatter)
        assert data["text"].encode("utf-8") == b"SN=000123,RESULT=NG,COUNT=3,AREA=62.000\r\n"
        assert set(data) == {"text", "module_status", "elapsed_ms"} and int(data["module_status"]) == 1
        assert data["elapsed_ms"] >= 0 and record(inspection, formatter)["judgement"] == "NotEvaluated"
        assert outputs(inspection, condition)["result_text"] == "NG" and value(image, "trigger")["node"] == condition["id"]
        assert value(image, "text")["node"] == formatter["id"]
        receipt = outputs(inspection, image)
        path = Path(receipt["rendered_path"]) / receipt["rendered_name"]
        assert path.parent.samefile(folder / "results/NG") and path.read_bytes().startswith(b"\x89PNG")

        expected = [(["appearance"], "A=外观复核"), (["dimension"], "B=尺寸复核"),
                    (["appearance", "dimension"], "A=外观复核;B=尺寸复核"), ([], None)]
        assert len(cases) == len(expected)
        for report, (selected, text) in zip(cases, expected):
            assert record(report, branch)["selected_outputs"] == selected
            for route, node in (("appearance", left), ("dimension", right)):
                assert record(report, node)["status"] == ("Succeeded" if route in selected else "Skipped")
            if text is None:
                assert record(report, merge)["status"] == "Skipped" and not outputs(report, merge)
                assert not outputs(report, encoder)
                continue
            assert report["call_order"].count(merge["id"]) == 1 and outputs(report, merge)["text"] == text
            encoded = outputs(report, encoder)["payload"]
            assert bytes.fromhex(encoded["hex"]) == text.encode("utf-8") and encoded["size"] == len(text.encode("utf-8"))
        return model, path.read_bytes()

    replay()
    command("save")
    model, first_png = replay()
    a, b = model["workflows"]
    _, blob, condition, formatter, image = a["nodes"]
    _, _, _, merge, encoder = b["nodes"]

    def run(flow, *args, error=None):
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")
        return command("run", "--workflow", flow["id"], *args, error=error)

    alternate = run(a, "--input", "sn=ABC789")
    assert outputs(alternate, formatter)["text"].startswith("SN=ABC789,RESULT=NG,")
    changed_image = outputs(alternate, image)
    assert (Path(changed_image["rendered_path"]) / changed_image["rendered_name"]).read_bytes() != first_png

    value(merge, "format_combine")["value"] = False
    strict = run(b, "--input", "flags=1", error="InputUnavailable")
    assert record(strict, merge)["status"] == "Failed" and not outputs(strict, merge) and not outputs(strict, encoder)
    strict_both = run(b, "--input", "flags=5")
    assert outputs(strict_both, merge)["text"] == "A=外观复核;B=尺寸复核"

    # Format selections may ignore an out-of-range index. Ordinary output paths still fail.
    value(formatter, "format_combine")["value"] = True
    measure = value(formatter, "area")
    measure["output"]["id"] = "items"
    measure["selector"] = [{"kind": "element", "index": "99"}, {"kind": "field", "field": "centroid"},
                           {"kind": "field", "field": "x"}]
    failed = run(a, error="IndexOutOfRange")
    assert not outputs(failed, formatter) and not outputs(failed, image)

    # An actual Optional measurement that is empty has an available producer.
    measure.update(output={"kind": "port", "id": "largest_area"}, selector=[])
    rows = field(value(formatter, "groups")["value"][0], "rules")["value"]
    field(next(r for r in rows if field(r, "rule_id")["value"] == "area"), "optional")["value"] = True
    set_fields(blob, real("area_min", 99))
    empty = run(a, error="InputUnavailable")
    assert record(empty, blob)["status"] == "Succeeded" and outputs(empty, blob)["largest_area"] is None
    assert record(empty, condition)["status"] == "Succeeded" and record(empty, formatter)["status"] == "Failed"
    assert "text" not in outputs(empty, formatter) and not outputs(empty, image)
    assert any(d["code"] == "InputUnavailable" and d["location"]["input"] == "area"
               for d in record(empty, formatter)["diagnostics"])

    # A hand-edited solution cannot silently treat another absence as an unselected branch.
    target = next(v for v in merge["bindings"] if v["target"]["id"] == "appearance")
    target["accepted_absence"] = ["disabled"]
    run(b, "--input", "flags=5", error="InvalidBinding")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "formatting"
        shutil.copytree(sys.argv[2], root, ignore=shutil.ignore_patterns("results"))
        exercise(Path(sys.argv[1]).resolve(), root)
