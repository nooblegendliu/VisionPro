"""Replay v2 rows, paired Blob columns, image annotations and independent branch outputs."""

import copy
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from blob_analysis_tests import outputs, set_fields, real
from condition_detection_tests import field, value
from image_output_cli_tests import identifier, subscribe


def add_text_join(flow, source, output):
    """Attach a normal formatter to both arms. Its one input is always required."""
    _, left, right = flow["nodes"]
    join = copy.deepcopy(left)
    join.update(id=identifier(), name="订阅文本")
    row, = field(value(join, "settings"), "rows")["value"]
    part, = field(row, "parts")["value"]
    item, = field(part, "items")["value"]
    field(item, "text")["value"] = ""
    field(item, "input")["value"] = "message"
    field(item, "format")["value"] = "%s"
    join["bindings"].append(subscribe(flow["id"], source["id"], output, "message"))
    flow["nodes"].append(join)
    for node in (left, right):
        flow["control_links"].append({"id": identifier(), "source": node["id"], "output": None, "target": join["id"]})
    return join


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

    header = "SN=000123,RESULT=NG,COUNT=3,AREA=62.000\r\n"
    detail = "ITEMS=(30,1)(20,1)(12,1)\r\n"

    def replay():
        model = json.loads(manifest.read_bytes())
        a, b = model["workflows"]
        source, blob, condition, formatter, image = a["nodes"]
        branch, left, right = b["nodes"]
        inspection, *cases = command("replay", "--sequence", folder / "runs.json")["runs"]
        data = outputs(inspection, formatter)
        assert int(outputs(inspection, source)["sn"]) == 123
        assert outputs(inspection, blob)["areas"] == [30, 20, 12]
        assert data["text"].encode("utf-8") == (header + detail).encode("utf-8")
        assert set(data) == {"text", "module_status", "elapsed_ms"} and int(data["module_status"]) == 1
        assert data["elapsed_ms"] >= 0 and record(inspection, formatter)["judgement"] == "NotEvaluated"
        assert outputs(inspection, condition)["result_text"] == "NG" and value(image, "trigger")["node"] == condition["id"]
        assert value(image, "text")["node"] == formatter["id"]
        receipt = outputs(inspection, image)
        path = Path(receipt["rendered_path"]) / receipt["rendered_name"]
        assert path.parent.samefile(folder / "results/NG") and path.read_bytes().startswith(b"\x89PNG")

        expected = [["appearance"], ["dimension"], ["appearance", "dimension"], []]
        assert len(cases) == len(expected)
        for report, selected in zip(cases, expected):
            assert record(report, branch)["selected_outputs"] == selected
            for route, node, text in (("appearance", left, "A=外观复核"), ("dimension", right, "B=尺寸复核")):
                trace = record(report, node)
                if route in selected:
                    assert trace["status"] == "Succeeded" and report["call_order"].count(node["id"]) == 1
                    assert outputs(report, node)["text"] == text
                else:
                    assert trace["status"] == "Skipped" and trace["invocation"] is None and not outputs(report, node)
        return model, path.read_bytes()

    replay()
    assert command("save")["status"] == "Committed"
    model, first_png = replay()
    a, b = model["workflows"]
    source, blob, condition, formatter, image = a["nodes"]

    def write():
        manifest.write_text(json.dumps(model, ensure_ascii=False), encoding="utf-8")

    def run(flow, *args, error=None):
        write()
        return command("run", "--workflow", flow["id"], *args, error=error)

    # A save must not rewrite an unsupported formatter as an empty v2 configuration.
    formatter["configuration"]["config_version"] = 1
    write()
    previous = manifest.read_bytes()
    command("save", error="UnsupportedSolutionContent")
    assert manifest.read_bytes() == previous
    formatter["configuration"]["config_version"] = 2

    value(source, "sn_initial")["value"] = "789"
    alternate = run(a)
    assert outputs(alternate, formatter)["text"] == header.replace("000123", "000789") + detail
    changed_image = outputs(alternate, image)
    assert (Path(changed_image["rendered_path"]) / changed_image["rendered_name"]).read_bytes() != first_png
    value(source, "sn_initial")["value"] = "123"

    # The second line shares an index across both columns, including when it is subscribed.
    main, items = field(value(formatter, "settings"), "rows")["value"]
    pair = field(items, "parts")["value"][1]
    field(pair, "index")["value"] = "1"
    assert outputs(run(a), formatter)["text"] == header + "ITEMS=(20,1)\r\n"
    field(pair, "index")["value"] = ""
    field(pair, "index_source")["value"] = "which"
    selector = subscribe(a["id"], condition["id"], "result_int", "which")
    formatter["bindings"].append(selector)
    assert outputs(run(a), formatter)["text"] == header + "ITEMS=(30,1)\r\n"
    formatter["bindings"].remove(selector)
    field(pair, "index_source")["value"] = ""
    field(pair, "index")["value"] = "0"

    # Three areas but only two condition statuses. Even index zero must reject the entire message.
    statuses = value(formatter, "item_statuses")
    statuses["node"] = condition["id"]
    statuses["output"]["id"] = "condition_statuses"
    mismatch = run(a, error="InvalidValue")
    assert len(outputs(mismatch, condition)["condition_statuses"]) == 2
    assert record(mismatch, formatter)["status"] == "Failed" and "text" not in outputs(mismatch, formatter)
    assert any(d["code"] == "InvalidValue" and d["location"]["input"] == "item_statuses"
               for d in record(mismatch, formatter)["diagnostics"])
    assert record(mismatch, image)["status"] == "Skipped" and not outputs(mismatch, image)
    statuses["node"] = blob["id"]
    statuses["output"]["id"] = "item_statuses"
    field(pair, "index")["value"] = "*"

    measure = value(formatter, "area")
    measure["output"]["id"] = "items"
    measure["selector"] = [{"kind": "element", "index": "99"}, {"kind": "field", "field": "centroid"},
                           {"kind": "field", "field": "x"}]
    failed = run(a, error="IndexOutOfRange")
    assert not outputs(failed, formatter) and not outputs(failed, image)

    # A real Optional output is typed as such, with no absence wrapper on the binding.
    measure.update(output={"kind": "port", "id": "largest_area"}, selector=[])
    item, = field(field(main, "parts")["value"][-1], "items")["value"]
    assert field(item, "input")["value"] == "area"
    field(item, "optional")["value"] = True
    assert outputs(run(a), formatter)["text"] == header.replace("62.000", "30.000") + detail
    set_fields(blob, real("area_min", 99))
    empty = run(a, error="InputUnavailable")
    assert record(empty, blob)["status"] == "Succeeded" and outputs(empty, blob)["largest_area"] is None
    assert record(empty, condition)["status"] == "Succeeded" and record(empty, formatter)["status"] == "Failed"
    # The required binding fails before a formatting invocation is admitted.
    assert record(empty, formatter)["invocation"] is None and not outputs(empty, formatter) and not outputs(empty, image)
    assert any(d["code"] == "InputUnavailable" and d["location"]["node"] == formatter["id"]
               and d["location"]["input"] == "area" for d in empty["diagnostics"])

    # A join that requires the right arm cannot substitute or silently omit it.
    join = add_text_join(b, b["nodes"][2], "text")
    both = run(b, "--input", "flags=5")
    assert both["call_order"].count(join["id"]) == 1 and outputs(both, join)["text"] == "B=尺寸复核"
    missing = run(b, "--input", "flags=1", error="InputUnavailable")
    assert record(missing, join)["status"] == "Failed" and not outputs(missing, join)
    for reason in ("not_selected", "disabled"):
        join["bindings"][-1]["accepted_absence"] = [reason]
        run(b, "--input", "flags=5", error="InvalidBinding")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "formatting"
        shutil.copytree(sys.argv[2], root, ignore=shutil.ignore_patterns("results"))
        exercise(Path(sys.argv[1]).resolve(), root)
